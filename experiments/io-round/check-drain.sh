set -euo pipefail
d=$(mktemp -d "$1/check.XXXXXX")
mkdir "$d/m" "$d/host"
mount -t tmpfs -o size=4M tmpfs "$d/host"
for lean in 0 1; do
  insmod ./tiny.ko many=1 arena=1 indexed=1 quiet=1 lean="$lean" tmpdskfs_stats_enable=1 time_only=1 skip_gone=1
  img=$d/host/img
  truncate -s 8M "$img"
  dd if=/dev/zero of="$d/host/fill" bs=4096 count=1022 status=none
  mount -t tmpdskfs "$img" "$d/m"
  python3 - "$d" "$lean" <<'PY'
import os,ctypes,errno,sys,json
d,lean=sys.argv[1:]
os.chdir(d+"/m")
fd=os.open(".",os.O_DIRECTORY)
lib=ctypes.CDLL(None,use_errno=True)
def sync():
    return ctypes.get_errno() if lib.syncfs(fd) else 0
blocks=lambda:os.stat(d+"/host/img").st_blocks
data=[bytes([i])*501 for i in range(100)]
for i,b in enumerate(data):
    with open(str(i),"wb") as f: assert f.write(b)==501
assert blocks()==0
err=sync()
assert err==errno.ENOSPC and blocks()==16,(err,blocks())
for i,b in enumerate(data): assert open(str(i),"rb").read()==b
os.unlink(d+"/host/fill")
retry=[sync(),sync()]
assert retry[-1]==0 and blocks()>=96,(retry,blocks())
for i,b in enumerate(data):
    with open(str(i),"rb") as f:
        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
        assert f.read()==b
with open("range","w+b",buffering=0) as f:
    assert f.write(data[3])==501
    before=open("/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats").read()
    rc=lib.sync_file_range(f.fileno(),ctypes.c_longlong(0),ctypes.c_longlong(501),7)
    calls=open("/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats").read()
    os.fsync(f.fileno())
    after=open("/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats").read()
    assert os.pread(f.fileno(),501,0)==data[3]
print(json.dumps(dict(lean=lean,err=err,retry=retry,range_rc=rc,before_range=before,before_fsync=calls,after_fsync=after)))
PY
  umount "$d/m"
  rm "$img"
  truncate -s 1G "$d/img"
  mount -t tmpdskfs "$d/img" "$d/m"
  ./phases "$d/m" 10000 501 100 "$d/img" churn
  test "$(stat -c %b "$d/img")" = 0
  ./phases "$d/m" 20000 501 0 "$d/img" 501
  umount "$d/m"
  rm "$d/img"
  test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
  rmmod tmpdskfs
done
umount "$d/host"
if dmesg | grep -E 'WARNING: CPU|Oops:|BUG:|general protection fault|Busy inodes'; then exit 1; fi
