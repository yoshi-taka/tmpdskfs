set -euo pipefail
d=$(mktemp -d "$1/range.XXXXXX")
mkdir "$d/m"
for variant in base "${2:-fresh}" candidate; do
  insmod "./$variant.ko" tmpdskfs_stats_enable=1
  for test in range mmap splice fsync; do
    truncate -s 1G "$d/img"
    mount -t tmpdskfs "$d/img" "$d/m"
    python3 - "$d/m" "$d/img" "$variant" "$test" "${2:-fresh}" <<'PY'
import ctypes,os,mmap,sys,json
root,img,mode,test,control=sys.argv[1:]
os.chdir(root)
payload=b"A"*501
out=dict(mode=mode,test=test)
with open("new","w+b",buffering=0) as f:
    fd=f.fileno()
    assert f.write(payload)==501
    assert os.stat(img).st_blocks==0
    try:
        if test=="range":
            lib=ctypes.CDLL(None,use_errno=True)
            if lib.sync_file_range(fd,ctypes.c_longlong(0),ctypes.c_longlong(501),7):
                raise OSError(ctypes.get_errno(),"sync_file_range")
            out["ok"]=os.stat(img).st_blocks>0
        elif test=="mmap":
            with mmap.mmap(fd,501,access=mmap.ACCESS_READ) as buf:
                out["ok"]=buf[:]==payload
        elif test=="splice":
            a,b=os.pipe()
            n=os.splice(fd,b,501,offset_src=0)
            os.close(b)
            got=os.read(a,501)
            os.close(a)
            out.update(ok=got==payload,count=n,zero=got==bytes(501))
        else:
            os.fsync(fd)
            out["ok"]=os.stat(img).st_blocks>0
    except OSError as ex:
        out.update(ok=False,errno=ex.errno)
    out["blocks"]=os.stat(img).st_blocks
    if mode!="candidate" or (test!="range" and control=="dirty"): assert out["ok"],out
print(json.dumps(out))
os.unlink("new")
PY
    umount "$d/m"
    rm "$d/img"
  done
  rmmod tmpdskfs
done
