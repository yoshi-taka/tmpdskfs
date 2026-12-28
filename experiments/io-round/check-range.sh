set -euo pipefail
d=$(mktemp -d "$1/range.XXXXXX")
mkdir "$d/m" "$d/h"
mount -t tmpfs -o size=4M tmpfs "$d/h"
for variant in base range; do
  insmod "./$variant.ko" tmpdskfs_stats_enable=1
  for test in single full; do
    truncate -s 16M "$d/h/img"
    if [[ $test == full ]]; then dd if=/dev/zero of="$d/h/fill" bs=4096 count=1022 status=none; fi
    mount -t tmpdskfs "$d/h/img" "$d/m"
    python3 - "$d" "$variant" "$test" <<'PY'
import os,ctypes,sys,errno,json,re,mmap
d,mode,test=sys.argv[1:]
os.chdir(d+"/m")
lib=ctypes.CDLL(None,use_errno=True)
fd=os.open(".",os.O_DIRECTORY)
def sync():return ctypes.get_errno() if lib.syncfs(fd) else 0
def sfr(f,pos,n,flags):
    return ctypes.get_errno() if lib.sync_file_range(f.fileno(),ctypes.c_longlong(pos),ctypes.c_longlong(n),flags) else 0
blocks=lambda:os.stat(d+"/h/img").st_blocks
params="/sys/module/tmpdskfs/parameters/"
calls=lambda:int(re.search(r"backing_calls=(\d+)",open(params+"tmpdskfs_data_stats").read())[1])
data=[bytes([i])*501 for i in range(100)]
for i,v in enumerate(data):
    with open(str(i),"wb") as f: assert f.write(v)==501
assert blocks()==0
out=dict(mode=mode,test=test)
if test=="single":
    start=calls()
    with open("0","r+b",buffering=0) as f:
        assert sfr(f,4096,501,7)==0 and calls()==start
        assert sfr(f,0,501,7)==0 and blocks()>0 and calls()==start+1
        assert os.pwrite(f.fileno(),b'K',32)==1
        assert sfr(f,0,501,2)==0 and calls()==start+2
        data[0]=data[0][:32]+b'K'+data[0][33:]
    with open("1","r+b",buffering=0) as f:
        os.fsync(f.fileno())
        assert calls()==start+3
    with open("2","r+b",buffering=0) as f:
        with mmap.mmap(f.fileno(),501) as mm:
            assert mm[:]==data[2]
            mm[12]=33
            mm.flush()
            data[2]=mm[:]
    with open("3","rb") as f:
        a,b=os.pipe()
        assert os.splice(f.fileno(),b,501)==501 and os.read(a,501)==data[3]
        os.close(a);os.close(b)
    out["sync"]=sync()
    assert not out["sync"]
else:
    out["error"]=sync()
    assert out["error"]==errno.ENOSPC and blocks()==16,(out,blocks())
    for i,v in enumerate(data): assert open(str(i),"rb").read()==v
    os.unlink(d+"/h/fill")
    out["retry"]=[sync(),sync()]
    assert out["retry"][-1]==0 and blocks()>=96
if mode=="range":
    for k in ["passes","groups","members"]:out[k]=int(open(params+k).read())
for i,v in enumerate(data):
    with open(str(i),"rb") as f:
        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
        assert f.read()==v,i
print(json.dumps(out))
PY
    umount "$d/m"
    rm "$d/h/img"
  done
  test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
  rmmod tmpdskfs
done
umount "$d/h"
