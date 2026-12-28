set -euo pipefail
d=$(mktemp -d "$1/peak.XXXXXX")
mkdir "$d/m"
export COUNT=100000
for rep in 1 2 3; do
  for mode in $(shuf -e base 4096 16384 65536 131072); do
    cg=/sys/fs/cgroup/ci-$$-$rep-$mode
    mkdir "$cg"
    echo 402653184 > "$cg/memory.max"
    echo 0 > "$cg/memory.swap.max"
    truncate -s 4G "$d/img"
    if [[ $mode == base ]]; then insmod ./base.ko; else insmod ./bounded.ko slots="$mode" hold="${HOLD:-0}"; fi
    mount -t tmpdskfs -o disposable "$d/img" "$d/m"
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec ./tiny "$d/m" c
    ) >/dev/null
    before=$(stat -c %b "$d/img")
    (
      echo "$BASHPID" > "$cg/cgroup.procs"
      exec ./phases "$d/m" 0
    )
    grep -qx 'oom_kill 0' "$cg/memory.events"
    echo "$mode $rep $(cat "$cg/memory.peak") $(cat "$cg/memory.current") $before $(stat -c %b "$d/img")"
    ./tiny "$d/m" d >/dev/null
    ./tiny "$d/m" r >/dev/null
    umount "$d/m"
    test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
    rmmod tmpdskfs
    rm "$d/img"
    rmdir "$cg"
  done
done
if dmesg | grep -E 'WARNING: CPU|Oops:|BUG:|general protection fault|Busy inodes'; then exit 1; fi
