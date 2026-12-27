import ctypes, mmap, os, random, sys
root = sys.argv[1]
p = mmap.PAGESIZE
r = random.Random(5472)
libc = ctypes.CDLL(None, use_errno=True)
fd = os.open(root+'/random', os.O_CREAT|os.O_RDWR,0o600)
model = bytearray(r.randbytes(2**20))
assert os.write(fd,model)==len(model)
def check():
    assert os.fstat(fd).st_size == len(model)
    assert os.pread(fd,len(model)+1,0) == model
def resize(n):
    os.ftruncate(fd,n)
    del model[n:]
    model.extend(bytes(n-len(model)))
for i in range(512):
    n=r.choice([1,501,p-1,p,p+1,p*16-1,p*16,p*16+1])
    at=r.randrange(64)*p+r.choice([0,1,p-1])
    if i%7==0:
        resize(at+n)
    elif i%7==1:
        resize(128*p)
        with mmap.mmap(fd,0) as mm:
            model[at:at+n]=mm[at:at+n]=r.randbytes(n)
            mm.flush()
    elif i%7==2:
        assert libc.fallocate(fd,3,ctypes.c_longlong(at),ctypes.c_longlong(n))==0
        if at<len(model):
            model[at:at+n]=bytes(min(len(model)-at,n))
    else:
        b=r.randbytes(n)
        assert os.pwrite(fd,b,at)==n
        if at>len(model): model.extend(bytes(at-len(model)))
        model[at:at+n]=b
    check()
    if i%4==0:
        os.fsync(fd)
        check()
        os.posix_fadvise(fd,0,0,os.POSIX_FADV_DONTNEED)
        check()
os.close(fd)
fd = os.open(root+'/sparse',os.O_CREAT|os.O_RDWR,0o600)
os.ftruncate(fd,64<<20)
def allocated():
    return os.stat(sys.argv[2]).st_blocks*512
start=allocated()
with mmap.mmap(fd,0) as mm:
    for offset in range(0,len(mm),1<<20):
        assert not mm[offset]
        mm[offset]=65
    mm.flush()
os.fsync(fd)
print('sparse allocated',allocated()-start)
os.posix_fadvise(fd,0,0,os.POSIX_FADV_DONTNEED)
for i in range(64):
    assert os.pread(fd,1<<20,i<<20)==b"A"+bytes((1<<20)-1)
os.close(fd)
fd = os.open(root+'/hot',os.O_CREAT|os.O_RDWR,0o600)
unit=bytes(1<<20)
for i in range(32):
    assert os.write(fd,unit)==len(unit)
os.fsync(fd)
def writes():
    with open('/sys/module/tmpdskfs/parameters/tmpdskfs_mmap_stats') as f:
        return list(map(int,f.read().strip().split(',')))[2:]
before=writes()
for i in range(256):
    assert os.pwrite(fd,b'A',i*(128<<10))==1
os.fsync(fd)
print('partial writeback folios, bytes',*[x-y for x,y in zip(writes(),before)])
os.close(fd)
