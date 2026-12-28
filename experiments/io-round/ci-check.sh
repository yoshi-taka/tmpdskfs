set -euo pipefail
d=$(mktemp -d "$1/check.XXXXXX")
mkdir "$d/m" "$d/h"
mount -t tmpfs -o size=4M tmpfs "$d/h"
insmod ./bounded.ko slots=128 hold=1 tmpdskfs_stats_enable=1
for test in normal full discard churn; do
  opts=disposable
  if [[ $test == normal ]]; then opts=defaults; fi
  truncate -s 8M "$d/h/img"
  if [[ $test == full ]]; then dd if=/dev/zero of="$d/h/fill" bs=4096 count=1022 status=none; fi
  mount -t tmpdskfs -o "$opts" "$d/h/img" "$d/m"
  python3 - "$d" "$test" <<'PY'
import os,ctypes,sys,errno,json,mmap
d,test=sys.argv[1:]
os.chdir(d+"/m")
lib=ctypes.CDLL(None,use_errno=True)
fd=os.open(".",os.O_DIRECTORY)
def sync():return ctypes.get_errno() if lib.syncfs(fd) else 0
blocks=lambda:os.stat(d+"/h/img").st_blocks
param=lambda k:int(open("/sys/module/tmpdskfs/parameters/"+k).read())
start=param("accepted")
data=[bytes([i])*501 for i in range(100)]
for i,v in enumerate(data):
    with open(str(i),"wb") as f: assert f.write(v)==501
assert blocks()==0
assert param("accepted")-start==(0 if test=="normal" else 100)
if test=="churn":
    for i in range(100): os.unlink(str(i))
    assert sync()==0 and blocks()==0
if test=="normal":
    with open("5","rb") as f:
        assert lib.sync_file_range(f.fileno(),ctypes.c_longlong(0),ctypes.c_longlong(501),7)==0
        assert blocks()>0
if test=="full":
    assert sync()==errno.ENOSPC and blocks()==16
    for i,v in enumerate(data): assert open(str(i),"rb").read()==v
    os.unlink(d+"/h/fill")
    retry=[sync(),sync()]
    assert retry[-1]==0 and blocks()>=96,retry
    for i,v in enumerate(data):
        with open(str(i),"rb") as f:
            os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
            assert f.read()==v
if test=="discard":
    with open("0","rb") as f:
        assert lib.sync_file_range(f.fileno(),ctypes.c_longlong(0),ctypes.c_longlong(501),7)==0
        assert blocks()==0
    with open("1","rb") as f:
        with mmap.mmap(f.fileno(),501,access=mmap.ACCESS_READ) as mm:
            assert mm[:]==data[1]
    with open("2","rb") as f:
        a,b=os.pipe()
        assert os.splice(f.fileno(),b,501)==501 and os.read(a,501)==data[2]
        os.close(a);os.close(b)
    with open("3","r+b",buffering=0) as f:
        f.truncate(63)
        assert f.read()==data[3][:63]
print(test,"OK")
PY
  umount "$d/m"
  if [[ $test == discard || $test == churn ]]; then test "$(stat -c %b "$d/h/img")" = 0; fi
  rm "$d/h/img"
done
umount "$d/h"
truncate -s 64M "$d/img"
mount -t tmpdskfs -o disposable "$d/img" "$d/m"
./phases "$d/m" 10000 501 0 "$d/img" edit
test "$(cat /sys/module/tmpdskfs/parameters/overflow)" = 9872
umount "$d/m"
test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
rmmod tmpdskfs
