set -euo pipefail
d=$(mktemp -d "$1/fio.XXXXXX")
m=$d/m
mkdir "$m"
for rep in 1 2 3; do
  for pair in $(printf '%s\n' {base,fix,rawbase,rawfix,skip,pipe,ext4,tmpfs}-{write,randwrite} | shuf); do
    mode=${pair%-*}
    job=${pair#*-}
    loop=''
    case "$mode" in
      ext4) test "$(findmnt -n -o FSTYPE -T "$m")" = ext4 ;;
      tmpfs) mount -t tmpfs tmpfs "$m" ;;
      *)
        truncate -s 2G "$d/img"
        img=$d/img
        opts=disposable
        if [[ $mode == raw* ]]; then
          loop=$(losetup --show -f "$img")
          img=$loop
          opts=defaults
        fi
        if [[ $mode == pipe ]]; then opts=disposable,pipeline; fi
        insmod "./${mode#raw}.ko"
        mount -t tmpdskfs -o "$opts" "$img" "$m"
        ;;
    esac
    for pass in fresh overwrite; do
      /usr/bin/fio --name=io --filename="$m/f" --rw="$job" --bs=4k --size=512M \
        --ioengine=psync --fallocate=none --randseed=42 --end_fsync=1 \
        --output-format=json --output="$d/res"
      jq -ce --arg mode "$mode" --arg job "$job" --arg pass "$pass" --argjson rep "$rep" \
        '.jobs[0]|select(.error==0 and .write.io_bytes==536870912)|{mode:$mode,job:$job,pass:$pass,rep:$rep,iops:.write.iops,sys:.sys_cpu,ms:.write.runtime}' "$d/res" >> measures/data.jsonl
    done
    rm "$m/f"
    if [[ $mode != ext4 ]]; then umount "$m"; fi
    if [[ $loop ]]; then losetup -d "$loop"; fi
    if [[ -e $d/img ]]; then rmmod tmpdskfs; rm "$d/img"; fi
  done
done
if dmesg | grep -E 'WARNING: CPU|Oops:|BUG:|general protection fault|Busy inodes'; then exit 1; fi
