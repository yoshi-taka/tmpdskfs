set -euo pipefail
d=$(mktemp -d "$1/peak.XXXXXX")
mkdir "$d/m"
export COUNT=100000
for rep in 1 2 3; do
  for mode in $(shuf -e base pack tiny arena); do
    cg=/sys/fs/cgroup/pack-$$-$rep-$mode
    mkdir "$cg"
    echo 402653184 > "$cg/memory.max"
    echo 0 > "$cg/memory.swap.max"
    truncate -s 4G "$d/img"
    if [[ $mode == arena ]]; then insmod ./tiny.ko arena=1; else insmod "./$mode.ko"; fi
    mount -t tmpdskfs "$d/img" "$d/m"
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec ./tiny "$d/m" c
    ) >/dev/null
    pass=1
    if [[ $mode == base ]]; then pass=0; fi
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec ./phases "$d/m" "$pass"
    )
    grep -qx 'oom_kill 0' "$cg/memory.events"
    echo "$mode $rep $(cat "$cg/memory.peak") $(cat "$cg/memory.current") $(stat -c %b "$d/img")"
    ./tiny "$d/m" d >/dev/null
    ./tiny "$d/m" r >/dev/null
    umount "$d/m"
    test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
    rmmod tmpdskfs
    rm "$d/img"
    rmdir "$cg"
  done
done
