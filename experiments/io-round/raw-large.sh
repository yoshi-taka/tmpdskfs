set -euo pipefail
d=$(mktemp -d "$1/large.XXXXXX")
mkdir "$d/m"
avail=$(df -B1 --output=avail "$d" | tail -1)
echo "available=$avail"
if (( avail < 24*1024**3 )); then
  echo "skip: need 24 GiB free for a real 20 GiB loop"
  exit 0
fi
truncate -s 20G "$d/loop"
loop=$(losetup --show -f "$d/loop")
insmod ./fix.ko
mount -t tmpdskfs "$loop" "$d/m"
df -B1 "$d/m"
rc=0
LC_ALL=C timeout -k 10 420 dd if=/dev/zero of="$d/m/big" bs=1M count=22528 2>"$d/status" || rc=$?
cat "$d/status"
test "$rc" = 1
grep -q 'No space left on device' "$d/status"
test "$(stat -c %s "$d/m/big")" = 21474836480
timeout 180 sync "$d/m/big"
df -B1 "$d/m"
umount "$d/m"
losetup -d "$loop"
rmmod tmpdskfs
rm "$d/loop"
