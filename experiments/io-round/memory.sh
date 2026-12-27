set -euo pipefail
dir=$(mktemp -d "$1/memory.XXXXXX")
mkdir "$dir/m"
for rep in {1..5}; do
  for mode in $(shuf -e candidate base); do
    cg=/sys/fs/cgroup/tmpdskfs-$$-$rep-$mode
    mkdir "$cg"
    truncate -s 4G "$dir/img"
    insmod "./$mode.ko"
    mount -t tmpdskfs "$dir/img" "$dir/m"
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec env COUNT=100000 ./tiny "$dir/m" c
    ) >/dev/null
    sync -f "$dir/m"
    echo "$mode $rep $(cat "$cg/memory.peak") $(cat "$cg/memory.current") $(awk '$1=="slab"{print $2}' "$cg/memory.stat") $(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)"
    umount "$dir/m"
    test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
    rmmod tmpdskfs
    rm "$dir/img"
    rmdir "$cg"
  done
done
