set -euo pipefail
d=$(mktemp -d "$1/full.XXXXXX")
mkdir "$d/m" "$d/host"
mount -t tmpfs -o size=4M tmpfs "$d/host"
for mode in pack tiny arena; do
  if [[ $mode == arena ]]; then insmod ./tiny.ko arena=1 many=1; else insmod "./$mode.ko" many=1; fi
  img=$d/host/img
  truncate -s 8M "$img"
  dd if=/dev/zero of="$d/host/fill" bs=4096 count=1022 status=none
  mount -t tmpdskfs "$img" "$d/m"
  python3 - "$d" "$mode" <<'PY'
import os,fcntl,errno,sys
d,mode=sys.argv[1:]
os.chdir(d+"/m")
fd=os.open(".",os.O_DIRECTORY)
blocks=lambda:os.stat(d+"/host/img").st_blocks
data=[bytes([i])*501 for i in range(100)]
for i,b in enumerate(data):
    with open(str(i),"wb") as f: assert f.write(b)==501
assert blocks()==0
try: fcntl.ioctl(fd,0xB701,0)
except OSError as e: assert e.errno==errno.ENOSPC,e
else: raise AssertionError("no ENOSPC")
assert blocks()==16,blocks()
for i,b in enumerate(data): assert open(str(i),"rb").read()==b
os.unlink(d+"/host/fill")
fcntl.ioctl(fd,0xB701,0)
assert blocks()>=96
for i,b in enumerate(data):
    with open(str(i),"rb") as f:
        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
        assert f.read()==b
print(mode,"short write -> ENOSPC, readback, retry, evict and reread OK")
PY
  umount "$d/m"
  rm "$img"
  rmmod tmpdskfs
done
umount "$d/host"
