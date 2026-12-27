set -euo pipefail
dir=$(mktemp -d "$1/check.XXXXXX")
mkdir "$dir/m" "$dir/host"
mount -t tmpfs -o size=4M tmpfs "$dir/host"
for mode in base candidate dirty finish; do
  insmod "./$mode.ko" tmpdskfs_stats_enable=1
  img=$dir/host/img
  truncate -s 8M "$img"
  mount -t tmpdskfs "$img" "$dir/m"
  python3 - "$dir/m" "$img" "$mode" <<'PY'
import os,errno,sys,ctypes
root,img,mode=sys.argv[1:]
os.chdir(root)
data=bytes(range(167))*3
blocks=lambda:os.stat(img).st_blocks
sync=lambda fd:ctypes.CDLL(None).syncfs(fd)
with open("discard","wb",buffering=0) as f:
    assert f.write(data)==501
assert blocks()==0
os.unlink("discard")
with open("survive","w+b",buffering=0) as f:
    assert sync(f.fileno())==0 and blocks()==0
    assert f.write(data)==501 and blocks()==0
    assert sync(f.fileno())==0 and blocks()>0
    assert os.pread(f.fileno(),501,0)==data
with open("edit","w+b",buffering=0) as f:
    before=blocks()
    assert f.write(data)==501
    assert os.pread(f.fileno(),501,0)==data and blocks()==before
    assert os.pwrite(f.fileno(),b"xyz",600)==3
    assert os.pread(f.fileno(),603,0)==data+b"\0"*99+b"xyz"
    f.truncate(95)
    os.fsync(f.fileno())
    assert os.pread(f.fileno(),501,0)==data[:95]
with open("fsync","w+b",buffering=0) as f:
    assert f.write(data)==501
    os.fsync(f.fileno())
    assert os.pread(f.fileno(),501,0)==data
print(mode,"delay, unlink, syncfs, read, sparse edit, truncate and fsync OK")
PY
  umount "$dir/m"
  rm "$img"
  truncate -s 8M "$img"
  dd if=/dev/zero of="$dir/host/other" bs=1M count=4 status=none
  mount -t tmpdskfs "$img" "$dir/m"
  python3 - "$dir/m" "$mode" <<'PY'
import os,sys,errno
os.chdir(sys.argv[1])
data=b'Z'*501
with open("full","w+b",buffering=0) as f:
    assert f.write(data)==501
    try: os.fsync(f.fileno())
    except OSError as e: assert e.errno==errno.ENOSPC,e
    else: raise AssertionError("lost ENOSPC")
    assert os.pread(f.fileno(),501,0)==data
os.unlink("full")
print(sys.argv[2],"ENOSPC OK")
PY
  umount "$dir/m"
  rm "$img" "$dir/host/other"
  test "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0
  rmmod tmpdskfs
done
umount "$dir/host"
if dmesg | grep -E 'WARNING: CPU|Oops:|BUG:|general protection fault'; then exit 1; fi
