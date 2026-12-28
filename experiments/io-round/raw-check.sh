set -euo pipefail
d=$(mktemp -d "$1/raw.XXXXXX")
mkdir "$d/m"
insmod "$2/tmpdskfs.ko" tmpdskfs_stats_enable=1
for size in 32 256; do
  truncate -s "${size}M" "$d/$size"
  loop=$(losetup -f --show "$d/$size")
  mount -t tmpdskfs "$loop" "$d/m"
  echo "device $size MiB"
  df -B1 "$d/m"
  # Lower dirty limits on this isolated VM to expose throttling with a
  # small device. Restore the previous policy before the next test.
  read -r ratio < /proc/sys/vm/dirty_ratio
  read -r bg < /proc/sys/vm/dirty_background_ratio
  read -r bytes < /proc/sys/vm/dirty_bytes
  read -r bgbytes < /proc/sys/vm/dirty_background_bytes
  restore(){
    if ((bytes)); then echo "$bytes" >/proc/sys/vm/dirty_bytes; else echo "$ratio" >/proc/sys/vm/dirty_ratio; fi
    if ((bgbytes)); then echo "$bgbytes" >/proc/sys/vm/dirty_background_bytes; else echo "$bg" >/proc/sys/vm/dirty_background_ratio; fi
  }
  trap restore EXIT
  echo 16777216 > /proc/sys/vm/dirty_bytes
  echo 4194304 > /proc/sys/vm/dirty_background_bytes
  python3 - "$d/m/f" "$size" <<'PY'
import subprocess,sys,os,time
p,size=sys.argv[1:]
t=time.monotonic()
proc=subprocess.Popen(['dd','if=/dev/zero','of='+p,'bs=1M','count='+str(int(size)+32)],stderr=subprocess.PIPE)
try:
    proc.wait(timeout=15)
except subprocess.TimeoutExpired:
    print('timeout',open('/proc/%d/stack'%proc.pid).read())
    proc.kill()
    proc.wait(timeout=10)
print('dd',proc.returncode,round(time.monotonic()-t,3),os.stat(p).st_size,proc.stderr.read())
if os.getenv('FIX'):
    assert proc.returncode==1 and os.stat(p).st_size==int(size)<<20
    assert os.statvfs(p).f_bavail==0
with open(p,'rb') as f:
    try: os.fsync(f.fileno()); print('fsync ok')
    except OSError as e:
        if os.getenv('FIX'): raise
        print('fsync',e)
os.unlink(p)
PY
  restore
  trap - EXIT
  umount "$d/m"
  losetup -d "$loop"
done
rmmod tmpdskfs
