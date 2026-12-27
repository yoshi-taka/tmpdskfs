set -euo pipefail
dir=$(mktemp -d "$1/memory.XXXXXX")
mkdir "$dir/m"
variants=(candidate base)
reps=5
if [[ ${2:-} == repeat ]]; then variants+=(sham); reps=10; fi
for rep in $(seq "$reps"); do
  for mode in $(shuf -e "${variants[@]}"); do
    cg=/sys/fs/cgroup/tmpdskfs-$$-$rep-$mode
    mkdir "$cg"
    if [[ ${2:-} == limited ]]; then
      echo 402653184 > "$cg/memory.max"
      echo 0 > "$cg/memory.swap.max"
    fi
    truncate -s 4G "$dir/img"
    insmod "./$mode.ko"
    mount -t tmpdskfs "$dir/img" "$dir/m"
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec env COUNT=100000 ./tiny "$dir/m" c
    ) >/dev/null
    sync -f "$dir/m"
    echo "$mode $rep $(cat "$cg/memory.peak") $(cat "$cg/memory.current") $(awk '$1=="slab"{print $2}' "$cg/memory.stat") $(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)"
    if [[ ${2:-} == limited ]]; then
      grep -qx 'oom_kill 0' "$cg/memory.events"
      COUNT=100000 ./tiny "$dir/m" r >/dev/null
    fi
    umount "$dir/m"
    test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
    rmmod tmpdskfs
    rm "$dir/img"
    rmdir "$cg"
  done
done
