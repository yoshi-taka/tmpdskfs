set -euo pipefail
d=$(mktemp -d "$1/mmap.XXXXXX")
mkdir "$d/m"
truncate -s 32M "$d/loop"
loop=$(losetup --show -f "$d/loop")
insmod ./fix.ko
mount -t tmpdskfs "$loop" "$d/m"
python3 - "$d/m" <<'PY'
import os,sys,mmap
os.chdir(sys.argv[1])
with open("cache","w+b",buffering=0) as f:
    f.truncate(4096)
    with mmap.mmap(f.fileno(),4096) as m:
        f.truncate(501)
        m[0]=1
        f.truncate(4096)
        m[1024]=2
        print("before",m[0],m[1024])
    os.fsync(f.fileno())
    os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
    x=f.read()
    print("after",x[0],x[1024])
PY
umount "$d/m"
losetup -d "$loop"
rmmod tmpdskfs
