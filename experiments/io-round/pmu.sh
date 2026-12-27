set -euo pipefail
dir=$(mktemp -d "$1/perf.XXXXXX")
mkdir "$dir/m"
events=cycles,instructions,cache-misses,branches,branch-misses
if ! perf stat -e "$events" true 2>measures/perf-test; then exit 0; fi
perf list >measures/events
for rep in {1..5}; do
  for mode in $(shuf -e base candidate); do
    truncate -s 4G "$dir/img"
    insmod "./$mode.ko"
    mount -t tmpdskfs "$dir/img" "$dir/m"
    perf stat -x, -o "measures/$mode-$rep.csv" -e "$events" ./tiny "$dir/m" c
    sync -f "$dir/m"
    ./tiny "$dir/m" r
    umount "$dir/m"
    rmmod tmpdskfs
    rm "$dir/img"
  done
done
