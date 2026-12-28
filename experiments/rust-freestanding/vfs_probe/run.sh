#!/usr/bin/env bash
# Minimal VFS filesystem: one direct dense data path.
# Must run as root (insmod/mount). Usage: sudo bash run.sh [outdir]
set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/vfs-probe-results}"
MNT="${MNT:-/tmp/tmpdskfs-mnt}"
RIMG=${RIMG:-/tmp/tmpdskfs-backing.img}

[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 2; }
dmesg -c > /dev/null 2>&1 || true
mkdir -p "$OUT" "$MNT"

{
	echo "date=$(date -u)"
	uname -a
	rustc --version
} > "$OUT/env.txt" 2>&1

fail() {
	echo "FAILED: $*"
	dmesg > "$OUT/dmesg.txt"
	dmesg | tail -80
	exit 1
}

# Always keep dmesg (a hung phase leaves the last marker as evidence).
trap 'dmesg > "$OUT/dmesg-last.txt" 2>/dev/null || true' EXIT
stamp() {
	echo "[$(date +%H:%M:%S)] $*"
	echo "[$(date +%H:%M:%S)] $*" >> "$OUT/progress.txt"
}

echo "== build =="
timeout 600 make -C "$HERE" > "$OUT/build.log" 2>&1 || {
	echo "BUILD FAILED"
	tail -40 "$OUT/build.log"
	exit 1
}

CSV="$OUT/modes.csv"
printf 'mode,write_ms,read_ms\n' > "$CSV"

run_mode() {
	local label=$1
	local pid t0 t1 w r
	shift
	stamp "== $label: insmod =="
	insmod "$HERE/tmpdskfs.ko" "$@" &
	pid=$!
	for _ in $(seq 1 90); do
		kill -0 "$pid" 2>/dev/null || break
		sleep 1
	done
	if kill -0 "$pid" 2>/dev/null; then
		echo "INSMOD HUNG ($label)"
		cat "/proc/$pid/stack" > "$OUT/stack.txt" 2>&1 || true
		dmesg | tee "$OUT/dmesg.txt"
		kill -9 "$pid" 2>/dev/null || true
		exit 1
	fi
	wait "$pid" 2>/dev/null || fail "insmod $label"
	stamp "== $label: mount =="
	rm -f "$RIMG"
	truncate -s 256M "$RIMG"
	timeout 60 mount -t tmpdskfs "$RIMG" "$MNT" || {
		rmmod tmpdskfs
		fail "mount $label"
	}

	stamp "== $label: create/write =="
	echo "keep-a" > "$MNT/a" || fail "$label write a"
	[ "$(stat -c %o "$MNT/a")" = 4096 ] || fail "$label st_blksize"
	mkdir "$MNT/sub" || fail "$label mkdir"
	echo nested > "$MNT/sub/f" || fail "$label write nested"
	mv "$MNT/sub/f" "$MNT/sub/g" || fail "$label rename"
	[ "$(cat "$MNT/sub/g")" = nested ] || fail "$label read renamed"
	ls "$MNT" > /dev/null || fail "$label readdir"
	# statfs must describe the backing filesystem, not zero blocks: df and
	# tools that check free space use it.
	python3 - "$MNT" <<-'PY' || fail "$label statfs"
		import os, sys
		st = os.statvfs(sys.argv[1])
		assert st.f_bsize == 4096, st.f_bsize
		assert st.f_blocks > 0, st
		assert st.f_bfree <= st.f_blocks and st.f_bavail <= st.f_bfree
		print("statfs blocks=%d bfree=%d bavail=%d used=%d" % (
		    st.f_blocks, st.f_bfree, st.f_bavail,
		    (st.f_blocks - st.f_bfree) * st.f_frsize))
	PY
	# Directory fsync is a valid operation (vfs_fsync_range returns EINVAL
	# when f_op->fsync is missing), including after rename/unlink.
	python3 - "$MNT" <<-'PY' || fail "$label directory fsync"
		import os, sys
		fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECTORY)
		os.fsync(fd)
		os.close(fd)
	PY
	# open-unlink: the fd keeps the data alive, the name is gone, and close
	# releases it.
	python3 - "$MNT" <<-'PY' || fail "$label open-unlink"
		import os, sys
		p = sys.argv[1] + "/ou"
		fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o644)
		os.write(fd, b"kept")
		os.unlink(p)
		os.lseek(fd, 0, 0)
		assert os.read(fd, 4) == b"kept"
		os.close(fd)
		assert not os.path.exists(p)
	PY
	# atomic_open: create, O_EXCL EEXIST, existing O_CREAT without truncation,
	# and O_CREAT|O_TRUNC must all keep their VFS-level semantics.
	python3 - "$MNT/atomic" <<-'PY' || fail "$label atomic_open"
		import os, sys
		p = sys.argv[1]
		fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o644)
		os.write(fd, b"keep")
		os.close(fd)
		try:
		    os.open(p, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o644)
		    raise AssertionError("O_EXCL succeeded for existing file")
		except FileExistsError:
		    pass
		assert open(p, "rb").read() == b"keep"
		fd = os.open(p, os.O_CREAT | os.O_WRONLY, 0o644)
		os.write(fd, b"xy")
		os.close(fd)
		assert open(p, "rb").read() == b"xyep"
		fd = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o644)
		os.write(fd, b"new")
		os.close(fd)
		assert open(p, "rb").read() == b"new"
	PY
	python3 - "$MNT/a" "$MNT/sub/g" <<-'PY' || fail "$label mmap"
		import mmap, sys
		def mapped(path):
		    with open(path, "rb") as f:
		        with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
		            return bytes(m[:])
		assert mapped(sys.argv[1]) == b"keep-a\n", mapped(sys.argv[1])
		assert mapped(sys.argv[2]) == b"nested\n", mapped(sys.argv[2])
	PY
	# mmap coherence: a page cached before a write must not survive it.
	printf 'coh\n' > "$MNT/coh" || fail "$label write coh"
	python3 - "$MNT/coh" <<-'PY' || fail "$label mmap coherence"
		import mmap, sys
		path = sys.argv[1]
		with open(path, "rb") as f:
		    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
		        before = bytes(m[:])
		assert before == b"coh\n", before
		with open(path, "ab") as f:
		    f.write(b"appended")
		with open(path, "rb") as f:
		    plain = f.read()
		assert plain == b"coh\nappended", plain
		with open(path, "rb") as f:
		    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
		        after = bytes(m[:])
		assert after == b"coh\nappended", after
	PY
	# Writable MAP_SHARED: page cache writes must reach read() and the data
	# path writes must reach mmap, in both directions, with and without an
	# explicit msync, across a ftruncate gap.
	stamp "== $label: writable mmap =="
	python3 - "$MNT/wm" <<-'PY' || fail "$label writable mmap"
		import mmap, os, sys
		path = sys.argv[1]
		with open(path, "wb") as f:
		    f.write(b"0123456789" * 100)          # 1000 bytes
		fd = os.open(path, os.O_RDWR)
		m = mmap.mmap(fd, 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
		m[100:110] = b"ABCDEFGHIJ"
		# A fresh read-only mapping must observe dirty fallback folios too,
		# before msync forces writeback to the backing extent.
		with open(path, "rb") as f:
		    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as r:
		        assert r[90:120] == b"0123456789ABCDEFGHIJ0123456789", \
		            r[90:120]
		# no msync: read() must see the dirty page directly
		with open(path, "rb") as f:
		    data = f.read()
		assert data[90:120] == b"0123456789ABCDEFGHIJ0123456789", \
		    data[90:120]
		# explicit msync must also reach the data path
		m[200:210] = b"klmnopqrst"
		m.flush()
		with open(path, "rb") as f:
		    msynced = f.read()
		assert msynced[190:220] == b"0123456789klmnopqrst0123456789", \
		    msynced[190:220]
		# reverse direction: write() then mmap read
		with open(path, "r+b") as f:
		    f.seek(500)
		    f.write(b"w" * 20)
		assert m[500:520] == b"w" * 20, m[500:520]
		# explicit msync
		m[0:5] = b"sync!"
		m.flush()
		with open(path, "rb") as f:
		    assert f.read(5) == b"sync!"
		m.close()
		os.close(fd)
		# ftruncate grows the file, mmap writes into the hole and the tail
		with open(path, "r+b") as f:
		    f.truncate(8192 + 3)
		    with mmap.mmap(f.fileno(), 0,
		           prot=mmap.PROT_READ | mmap.PROT_WRITE) as m2:
		        m2[8000:8010] = b"tail-page!"
		        m2[8192:8195] = b"end"
		got = open(path, "rb").read()
		assert len(got) == 8192 + 3, len(got)
		assert got[8000:8010] == b"tail-page!", got[8000:8010]
		assert got[1000:8000] == b"\0" * 7000, "hole not zero"
		assert got[8192:8195] == b"end"
		open("/tmp/wm-expected", "wb").write(got)
	PY
	# Executables: cargo runs build scripts it just compiled, so the create
	# mode must reach the inode, and chmod must update it.
	stamp "== $label: executable mode =="
	printf '#!/bin/sh\necho exec-ok\n' > "$MNT/x" || fail "$label write x"
	chmod 755 "$MNT/x" || fail "$label chmod x"
	[ "$("$MNT/x")" = exec-ok ] || fail "$label exec x"
	python3 - "$MNT/y" <<-'PY' || fail "$label create mode"
		import os, sys
		fd = os.open(sys.argv[1], os.O_CREAT | os.O_WRONLY, 0o755)
		os.write(fd, b"#!/bin/sh\necho create-ok\n")
		os.close(fd)
	PY
	[ "$("$MNT/y")" = create-ok ] || fail "$label exec y"
	# A write by a non-privileged user to a setuid file goes through
	# file_modified -> file_remove_privs -> notify_change, which requires
	# i_rwsem. Missing it triggers WARN_ON_ONCE(!inode_is_locked(inode)).
	stamp "== $label: write to setuid file =="
	printf 'suid\n' > "$MNT/suid" || fail "$label write suid"
	chown 65534:65534 "$MNT/suid" || fail "$label chown suid"
	chmod 4755 "$MNT/suid" || fail "$label chmod suid"
	setpriv --reuid=65534 --regid=65534 --clear-groups \
		sh -c "printf 'more\n' >> '$MNT/suid'" || fail "$label append suid"
	[ ! -u "$MNT/suid" ] || fail "$label setuid not cleared"
	rm -f "$MNT/suid"
	# POSIX timestamp updates. pjdfstest found the create/mkdir/symlink/link
	# parent-directory updates and the link/truncate inode ctime missing.
	stamp "== $label: timestamp updates =="
	python3 - "$MNT" <<-'PY' || fail "$label timestamp updates"
		import os, sys, time
		d = sys.argv[1]
		def snap(p):
		    s = os.stat(p)
		    return s.st_mtime_ns, s.st_ctime_ns
		def check(what, op, p=d):
		    before = snap(p)
		    time.sleep(0.05)
		    op()
		    after = snap(p)
		    assert after[0] > before[0] and after[1] > before[1], \
		        (what, before, after)
		f = os.path.join(d, "ts-file")
		check("create", lambda: os.close(
		    os.open(f, os.O_CREAT | os.O_WRONLY, 0o644)))
		check("mkdir", lambda: os.mkdir(os.path.join(d, "ts-dir")))
		check("symlink", lambda: os.symlink(
		    "target", os.path.join(d, "ts-link")))
		check("link", lambda: os.link(f, os.path.join(d, "ts-hard")))
		before = snap(f)[1]
		time.sleep(0.05)
		os.link(f, os.path.join(d, "ts-hard2"))
		assert snap(f)[1] > before, "link did not update inode ctime"
		check("unlink", lambda: os.unlink(os.path.join(d, "ts-hard")))
		check("rmdir", lambda: os.rmdir(os.path.join(d, "ts-dir")))
		check("truncate", lambda: os.truncate(f, 123), p=f)
		os.unlink(os.path.join(d, "ts-hard2"))
		os.unlink(os.path.join(d, "ts-link"))
		os.unlink(f)
	PY
	# Hard links: cargo hard-links build artifacts and falls back to
	# copying files when link() is unsupported.
	stamp "== $label: hard link =="
	printf 'linked\n' > "$MNT/l1" || fail "$label write l1"
	ln "$MNT/l1" "$MNT/l2" || fail "$label ln"
	[ "$(stat -c %h "$MNT/l1")" = 2 ] || fail "$label link count"
	[ "$(cat "$MNT/l2")" = linked ] || fail "$label link read"
	rm "$MNT/l1" || fail "$label unlink l1"
	# O_TMPFILE: an unnamed inode can be linked into the namespace, while an
	# O_EXCL one cannot. The fd must keep nlink 0 until linkat.
	stamp "== $label: O_TMPFILE =="
	python3 - "$MNT" <<-'PY' || fail "$label O_TMPFILE"
		import ctypes, errno, os, sys
		root = sys.argv[1]
		AT_FDCWD, AT_EMPTY_PATH = -100, 0x1000
		libc = ctypes.CDLL(None, use_errno=True)
		libc.linkat.argtypes = [ctypes.c_int, ctypes.c_char_p,
		                       ctypes.c_int, ctypes.c_char_p,
		                       ctypes.c_int]
		d = os.path.join(root, "tmpfile-dir")
		os.mkdir(d)
		fd = os.open(d, os.O_TMPFILE | os.O_RDWR, 0o644)
		assert os.fstat(fd).st_nlink == 0, os.fstat(fd).st_nlink
		os.write(fd, b"tmpfile-data")
		os.lseek(fd, 0, 0)
		assert os.read(fd, 12) == b"tmpfile-data"
		target = os.path.join(d, "linked")
		r = libc.linkat(fd, b"", AT_FDCWD, target.encode(), AT_EMPTY_PATH)
		assert r == 0, ctypes.get_errno()
		assert os.stat(target).st_nlink == 1
		assert os.fstat(fd).st_nlink == 1
		os.close(fd)
		assert open(target, "rb").read() == b"tmpfile-data"
		os.unlink(target)
		fd = os.open(d, os.O_TMPFILE | os.O_EXCL | os.O_RDWR, 0o644)
		r = libc.linkat(fd, b"", AT_FDCWD,
		                os.path.join(d, "excl").encode(), AT_EMPTY_PATH)
		assert r != 0, "O_EXCL tmpfile linked"
		assert ctypes.get_errno() == errno.ENOENT, ctypes.get_errno()
		os.close(fd)
		os.rmdir(d)
	PY
	# xattrs survive inode eviction (the cold Meta record) and overlayfs can
	# use this filesystem as its upper layer.
	stamp "== $label: xattr =="
	python3 - "$MNT" <<-'PY' || fail "$label xattr"
		import errno, os, sys
		root = sys.argv[1]
		p = os.path.join(root, "xa")
		with open(p, "wb") as f:
		    f.write(b"data")
		assert not os.listxattr(p)
		for op in (lambda: os.getxattr(p, "user.alpha"),
		           lambda: os.removexattr(p, "user.alpha"),
		           lambda: os.setxattr(p, "user.alpha", b"x", os.XATTR_REPLACE)):
		    try:
		        op()
		        raise AssertionError("missing attribute unexpectedly found")
		    except OSError as e:
		        assert e.errno == errno.ENODATA, e
		for payload in (b"", b"v" * 60000):
		    os.setxattr(p, "user.alpha", payload, os.XATTR_CREATE)
		    assert os.listxattr(p) == ["user.alpha"]
		    assert os.getxattr(p, "user.alpha") == payload
		    os.removexattr(p, "user.alpha")
		    assert not os.listxattr(p)
		os.setxattr(p, "user.alpha", b"one")
		os.setxattr(p, "user.beta", b"two" * 100)
		assert os.getxattr(p, "user.alpha") == b"one"
		got = sorted(os.listxattr(p))
		assert got == ["user.alpha", "user.beta"], got
		os.setxattr(p, "user.alpha", b"ONE")
		assert os.getxattr(p, "user.alpha") == b"ONE"
		try:
		    os.setxattr(p, "user.alpha", b"x", os.XATTR_CREATE)
		    raise AssertionError("XATTR_CREATE on existing")
		except OSError as e:
		    assert e.errno == errno.EEXIST, e
		try:
		    os.setxattr(p, "user.missing", b"x", os.XATTR_REPLACE)
		    raise AssertionError("XATTR_REPLACE on missing")
		except OSError as e:
		    assert e.errno == errno.ENODATA, e
		os.removexattr(p, "user.beta")
		assert os.listxattr(p) == ["user.alpha"]
		with open("/proc/sys/vm/drop_caches", "w") as f:
		    f.write("3\n")
		assert os.getxattr(p, "user.alpha") == b"ONE"
		os.unlink(p)
	PY
	# security.* namespace: the same per-inode store, and the namespace the
	# VFS capability hook uses for file capabilities.
	stamp "== $label: security xattr =="
	python3 - "$MNT/sec" <<-'PY' || fail "$label security xattr"
		import os, sys
		p = sys.argv[1]
		open(p, "wb").write(b"x")
		os.setxattr(p, "security.ci-test", b"yes")
		assert os.getxattr(p, "security.ci-test") == b"yes"
		assert "security.ci-test" in os.listxattr(p)
		os.removexattr(p, "security.ci-test")
		assert "security.ci-test" not in os.listxattr(p)
	PY
	if grep -qw overlay /proc/filesystems; then
		stamp "== $label: overlayfs upper =="
		mkdir -p "$MNT/ovl/lower" "$MNT/ovl/upper" "$MNT/ovl/work" \
			"$MNT/ovl/merged"
		printf 'lower\n' > "$MNT/ovl/lower/base" || fail "$label ovl lower"
		mount -t overlay overlay \
			-o "lowerdir=$MNT/ovl/lower,upperdir=$MNT/ovl/upper,workdir=$MNT/ovl/work" \
			"$MNT/ovl/merged" || fail "$label overlay mount"
		[ "$(cat "$MNT/ovl/merged/base")" = lower ] || fail "$label ovl read lower"
		printf 'upper\n' > "$MNT/ovl/merged/new" || fail "$label ovl write"
		[ -f "$MNT/ovl/upper/new" ] || fail "$label ovl upper entry"
		# Writing a lower file forces a copy-up into the upper layer.
		printf 'more\n' >> "$MNT/ovl/merged/base" || fail "$label ovl copy-up"
		[ "$(cat "$MNT/ovl/merged/base")" = "$(printf 'lower\nmore')" ] || \
			fail "$label ovl copy-up read"
		[ -f "$MNT/ovl/upper/base" ] || fail "$label ovl copy-up entry"
		mkdir "$MNT/ovl/merged/dir" || fail "$label ovl mkdir"
		mv "$MNT/ovl/merged/new" "$MNT/ovl/merged/renamed" || fail "$label ovl rename"
		[ -f "$MNT/ovl/upper/renamed" ] || fail "$label ovl rename entry"
		umount "$MNT/ovl/merged" || fail "$label overlay umount"
	else
		echo "overlayfs not available; skip overlay upper test"
	fi
	# Raw block device backing: a loop device is the disk, not a file on a
	# host filesystem. A non-empty device needs the explicit overwrite
	# option; clone is refused because it has no private device.
	stamp "== $label: block device backing =="
	LOOPIMG=/tmp/tmpdskfs-loop.img
	LOOPMNT=/tmp/tmpdskfs-loop-mnt
	rm -f "$LOOPIMG"
	truncate -s 256M "$LOOPIMG" || fail "$label loop image"
	LOOP=$(losetup -f --show "$LOOPIMG") || fail "$label losetup"
	mkdir -p "$LOOPMNT"
	printf 'not-a-fs\n' | dd of="$LOOP" bs=1 count=10 conv=notrunc status=none || \
		fail "$label loop mark"
	if mount -t tmpdskfs "$LOOP" "$LOOPMNT" 2>/dev/null; then
		umount "$LOOPMNT"
		losetup -d "$LOOP"
		fail "$label blockdev mounted without overwrite"
	fi
	mount -t tmpdskfs -o overwrite,fsync_noop "$LOOP" "$LOOPMNT" || {
		losetup -d "$LOOP"
		fail "$label blockdev mount"
	}
	printf 'blockdev\n' > "$LOOPMNT/f" || fail "$label blockdev write"
	[ "$(cat "$LOOPMNT/f")" = blockdev ] || fail "$label blockdev read"
	python3 - "$LOOPMNT/f" <<-'PY' || fail "$label blockdev fsync_noop"
		import os, sys
		fd = os.open(sys.argv[1], os.O_RDWR)
		os.fsync(fd)
		os.fdatasync(fd)
		os.close(fd)
	PY
	dd if=/dev/zero of="$LOOPMNT/big" bs=1M count=16 status=none || \
		fail "$label blockdev big"
	[ "$(stat -c %s "$LOOPMNT/big")" = $((16 * 1024 * 1024)) ] || \
		fail "$label blockdev big size"
	umount "$LOOPMNT" || fail "$label blockdev umount"
	# Regression: read-only direct mmap after the backing page cache is gone.
	# For a block device file, file_inode(f)->i_mapping is the /dev node's
	# empty mapping, not the block device mapping in f->f_mapping; reading
	# through the former called a NULL read_folio (Oops + D state).
	mount -t tmpdskfs -o overwrite "$LOOP" "$LOOPMNT" || \
		fail "$label blockdev mmap mount"
	python3 - "$LOOPMNT/mmap" <<-'PY' || fail "$label blockdev mmap after drop"
		import mmap, os, sys
		p = sys.argv[1]
		expect = bytes(range(256)) * 32768  # 8 MiB
		with open(p, "wb") as f:
		    f.write(expect)
		    f.flush()
		    os.fsync(f.fileno())
		os.sync()
		with open("/proc/sys/vm/drop_caches", "w") as f:
		    f.write("3\n")
		with open(p, "rb") as f:
		    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
		        assert bytes(m[:]) == expect, "mmap read mismatch after drop"
		with open(p, "rb") as f:
		    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
		        assert m[4096:8192] == expect[4096:8192]
	PY
	[ "$(dmesg | grep -ciE 'BUG:|Oops|WARNING:' || true)" = 0 ] || {
		dmesg | tail -40
		fail "$label blockdev mmap dmesg"
	}
	umount "$LOOPMNT" || fail "$label blockdev mmap umount"
	for opts in overwrite overwrite,fsync_noop overwrite,large_folios; do
		mount -t tmpdskfs -o "$opts" "$LOOP" "$LOOPMNT" || fail "$label raw capacity mount"
		timeout 60 python3 - "$LOOPMNT" "$opts" <<-'PY' || fail "$label raw capacity $opts"
		import os, sys, errno, mmap
		os.chdir(sys.argv[1])
		cap = 256 << 20
		def free():
		    st = os.statvfs(".")
		    assert st.f_blocks * st.f_frsize == cap
		    return st.f_bavail * st.f_frsize
		assert free() == cap
		with open("partial","w+b",buffering=0) as f:
		    f.write(b"A"*65536)
		    f.truncate(501)
		    assert os.pread(f.fileno(),502,0)==b"A"*501
		    f.truncate(0)
		assert free() == cap
		with open("cancel","w+b",buffering=0) as f:
		    f.write(b"D"*501)
		    assert free() == cap-4096
		    f.truncate(0)
		    assert free() == cap
		    f.truncate(2*cap)
		    f.seek(cap+4096)
		    f.write(b"Y"*4096)
		    assert free() == cap-4096
		os.unlink("cancel")
		assert free() == cap
		with open("keep","w+b",buffering=0) as f:
		    f.truncate(4096)
		    with mmap.mmap(f.fileno(),4096) as mm:
		        f.truncate(501)
		        mm[:501] = b"K"*501
		        f.truncate(4096)
		        mm[501:] = b"K"*(4096-501)
		    assert free() == cap-4096
		    os.fsync(f.fileno())
		    if "noop" not in sys.argv[2]:
		        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
		    assert os.pread(f.fileno(),4096,0)==b"K"*4096
		with open("fill","w+b",buffering=0) as f:
		    block = b"A"*(1<<20)
		    total = 0
		    for _ in range(260):
		        try:
		            n = f.write(block)
		        except OSError as e:
		            assert e.errno == errno.ENOSPC, e
		            break
		        assert n > 0
		        total += n
		    assert total == cap-4096 and free()==0, (total,free())
		    os.fsync(f.fileno())
		    assert os.pwrite(f.fileno(), b"B"*4096, 0)==4096
		    os.fsync(f.fileno())
		    if "noop" not in sys.argv[2]:
		        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
		    assert os.pread(f.fileno(),4096,0)==b"B"*4096
		    assert os.pread(f.fileno(),4096,total-4096)==b"A"*4096
		assert open("keep","rb").read()==b"K"*4096
		PY
		umount "$LOOPMNT" || fail "$label raw capacity umount"
	done
	losetup -d "$LOOP" || fail "$label losetup detach"
	rm -f "$LOOPIMG"
	# O_DIRECT: aligned I/O succeeds, misaligned offset/length is rejected
	# rather than silently served from the page cache.
	stamp "== $label: O_DIRECT =="
	python3 - "$MNT/od" <<-'PY' || fail "$label O_DIRECT"
		import errno, mmap, os, sys
		p = sys.argv[1]
		data = bytes(range(256)) * 16  # 4096
		fd = os.open(p, os.O_CREAT | os.O_RDWR | os.O_DIRECT, 0o644)
		buf = mmap.mmap(-1, 4096)
		buf[:] = data
		assert os.write(fd, buf) == 4096
		os.lseek(fd, 0, 0)
		out = mmap.mmap(-1, 4096)
		assert os.readv(fd, [out]) == 4096
		assert bytes(out[:]) == data
		os.close(fd)
		fd = os.open(p, os.O_RDWR | os.O_DIRECT)
		try:
		    os.pread(fd, 4096, 1)
		    raise AssertionError("unaligned O_DIRECT read succeeded")
		except OSError as e:
		    assert e.errno == errno.EINVAL, e
		try:
		    os.pwrite(fd, b"x" * 512, 0)
		    raise AssertionError("unaligned O_DIRECT write succeeded")
		except OSError as e:
		    assert e.errno == errno.EINVAL, e
		os.close(fd)
	PY
	# Symlinks: pnpm links node_modules entries to its virtual store.
	stamp "== $label: symlink =="
	printf 'target\n' > "$MNT/t1" || fail "$label write t1"
	ln -s t1 "$MNT/s1" || fail "$label symlink"
	[ "$(readlink "$MNT/s1")" = t1 ] || fail "$label readlink"
	[ "$(cat "$MNT/s1")" = target ] || fail "$label follow symlink"
	long=$(printf 'd%.0s' $(seq 1 200))
	ln -s "$long" "$MNT/s2" || fail "$label long symlink"
	[ "$(readlink "$MNT/s2")" = "$long" ] || fail "$label long readlink"
	# Drop dentries and inodes: names and inode metadata must come back from
	# the Rust namespace, not from the VFS cache.
	stamp "== $label: drop caches =="
	echo 3 > /proc/sys/vm/drop_caches || fail "$label drop caches"
	[ "$(cat "$MNT/a")" = "keep-a" ] || fail "$label a after drop"
	[ "$(cat "$MNT/sub/g")" = nested ] || fail "$label nested after drop"
	[ "$("$MNT/x")" = exec-ok ] || fail "$label exec mode after drop"
	[ "$(stat -c %h "$MNT/l2")" = 1 ] || fail "$label link count after drop"
	[ "$(cat "$MNT/l2")" = linked ] || fail "$label link after drop"
	rm "$MNT/l2" || fail "$label unlink l2"
	[ "$(readlink "$MNT/s1")" = t1 ] || fail "$label symlink after drop"
	cmp /tmp/wm-expected "$MNT/wm" || fail "$label mmap file after drop"
	rm -f /tmp/wm-expected
	stamp "== $label: big file =="
	dd if=/dev/urandom of=/tmp/tmpdskfs-big bs=4096 count=256 status=none
	t0=$(date +%s%N)
	cp /tmp/tmpdskfs-big "$MNT/huge" || fail "$label write huge"
	t1=$(date +%s%N)
	w=$(((t1 - t0) / 1000000))
	stamp "== $label: cp huge done (${w}ms) =="
	t0=$(date +%s%N)
	cmp /tmp/tmpdskfs-big "$MNT/huge" || fail "$label cmp huge"
	t1=$(date +%s%N)
	r=$(((t1 - t0) / 1000000))
	stamp "== $label: cmp huge done (${r}ms) =="
	[ "$(cat "$MNT/a")" = "keep-a" ] || fail "$label cross-file isolation"
	# Many discontiguous extents: a single write/read spanning more segments
	# than the range batching buffer must still cover every hole and extent.
	stamp "== $label: range extents =="
	python3 - "$MNT/ext" <<-'PY' || fail "$label range extents"
		import os, sys
		path = sys.argv[1]
		fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		blocks = []
		for i in range(80):
		    b = bytes((i * 7 + j) % 251 for j in range(4096))
		    assert os.pwrite(fd, b, i * 8192) == len(b)
		    blocks.append(b)
		for i, b in enumerate(blocks):
		    assert os.pread(fd, 4096, i * 8192) == b, i
		    if i:
		        assert os.pread(fd, 4096, i * 8192 - 4096) == b"\0" * 4096, i
		span = 80 * 8192
		big = bytes((i * 13 + 5) % 251 for i in range(span))
		assert os.pwrite(fd, big, 0) == len(big)
		assert os.pread(fd, len(big), 0) == big
		assert os.pwrite(fd, b"MIDDLE", 1000) == 6
		assert os.pread(fd, 6, 1000) == b"MIDDLE"
		os.fsync(fd)
		assert os.pread(fd, 6, 1000) == b"MIDDLE"
		assert os.pread(fd, 4096, 10 * 8192) == big[10 * 8192:10 * 8192 + 4096]
		os.ftruncate(fd, 100000)
		os.ftruncate(fd, 200000)
		assert os.fstat(fd).st_size == 200000
		assert os.pread(fd, 100, 100000) == b"\0" * 100
		assert os.pwrite(fd, b"TAIL", 199996) == 4
		assert os.pread(fd, 4, 199996) == b"TAIL"
		assert os.pread(fd, 100, 150000) == b"\0" * 100
		os.close(fd)
	PY
	# Many out-of-order sparse writes grow one file's sorted extent array past
	# several 4 KiB arena chunks; overwriting a span removes extents and shifts
	# later ones left across chunks.
	stamp "== $label: many extents =="
	python3 - "$MNT/many" <<-'PY' || fail "$label many extents"
		import os, sys
		path = sys.argv[1]
		n = 800
		fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		for k in range(n):
		    i = (k * 271) % n
		    assert os.pwrite(fd, bytes([i & 0xff]) * 8, i * 8192) == 8
		for i in range(n):
		    assert os.pread(fd, 8, i * 8192) == bytes([i & 0xff]) * 8, i
		    if i + 1 < n:
		        assert os.pread(fd, 16, i * 8192 + 8) == b"\0" * 16, i
		assert os.fstat(fd).st_size == (n - 1) * 8192 + 8
		span = b"".join(bytes([(i * 5 + 1) & 0xff]) * 8192 for i in range(200))
		assert os.pwrite(fd, span, 0) == len(span)
		assert os.pread(fd, len(span), 0) == span
		for i in range(n):
		    if i < 200:
		        want = bytes([(i * 5 + 1) & 0xff]) * 8
		    else:
		        want = bytes([i & 0xff]) * 8
		    assert os.pread(fd, 8, i * 8192) == want, i
		os.close(fd)
	PY
	# fallocate punch hole: the range becomes a hole, size is kept, a
	# straddling extent is split, and unsupported modes are rejected rather
	# than faked.
		stamp "== $label: fallocate punch =="
		python3 - "$MNT/fp" "$RIMG" <<-'PY' || fail "$label fallocate punch"
		import ctypes, errno, os, sys
		path, img = sys.argv[1:]
		libc = ctypes.CDLL(None, use_errno=True)
		def fallocate(fd, mode, off, length):
		    r = libc.fallocate(fd, mode, ctypes.c_longlong(off),
		                       ctypes.c_longlong(length))
		    if r != 0:
		        e = ctypes.get_errno()
		        raise OSError(e, os.strerror(e))
		data = bytes(range(256)) * (1024 * 1024 // 256)  # 1 MiB
		with open(path, "wb") as f:
		    f.write(data)
		fd = os.open(path, os.O_RDWR)
		size = os.fstat(fd).st_size
		PH = 0x02 | 0x01  # PUNCH_HOLE | KEEP_SIZE
		fallocate(fd, PH, 1000, 3000)
		assert os.fstat(fd).st_size == size
		got = os.pread(fd, size, 0)
		assert got[:1000] == data[:1000]
		assert got[1000:4000] == b"\0" * 3000, got[1000:1010]
		assert got[4000:] == data[4000:]
		fallocate(fd, PH, 0, 2500)
		got = os.pread(fd, size, 0)
		assert got[:4000] == b"\0" * 4000
		assert got[4000:] == data[4000:]
		fallocate(fd, PH, size + 4096, 8192)
		assert os.fstat(fd).st_size == size
		try:
		    fallocate(fd, 0, 0, 4096)
		    raise AssertionError("mode 0 succeeded")
		except OSError as e:
		    assert e.errno == errno.EOPNOTSUPP, e
		assert os.pwrite(fd, b"rewrite", 1500) == 7
		assert os.pread(fd, 7, 1500) == b"rewrite"
		os.close(fd)
		# A fully covered, page-aligned range is returned to the backing
		# file while its neighbours stay intact. Punch 256 KiB so the
		# freed data dominates host extent-tree metadata.
		p2 = path + "-aligned"
		with open(p2, "wb") as f:
		    f.write(data)
		    f.flush()
		    os.fsync(f.fileno())
		# Both snapshots count the entire backing. Settle prior files too:
		# buffered reads may have left unrelated dirty folios in memory.
		os.sync()
		b0 = os.stat(img).st_blocks
		fd = os.open(p2, os.O_RDWR)
		plen = 256 * 1024
		fallocate(fd, PH, 4096, plen)
		os.fsync(fd)
		assert os.pread(fd, 4096, 0) == data[:4096]
		assert os.pread(fd, plen, 4096) == b"\0" * plen
		assert os.pread(fd, 4096, 4096 + plen) == data[4096 + plen:8192 + plen]
		os.close(fd)
		os.sync()
		b1 = os.stat(img).st_blocks
		assert b1 + 400 <= b0, (b0, b1)
	PY
	# Delayed allocation: a buffered write stays in the page cache until
	# writeback, and a file deleted while dirty never reaches the backing.
	stamp "== $label: delayed allocation =="
	python3 - "$MNT/delayed" "$RIMG" <<-'PY' || fail "$label delayed allocation"
		import os, sys
		p, img = sys.argv[1:]
		fd = os.open(p, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		b0 = os.stat(img).st_blocks
		os.write(fd, b"D" * (1 << 20))
		b1 = os.stat(img).st_blocks
		assert b1 == b0, ("allocated before writeback", b0, b1)
		os.fsync(fd)
		b2 = os.stat(img).st_blocks
		assert b2 > b0, (b0, b2)
		os.lseek(fd, 0, 0)
		assert os.read(fd, 4) == b"DDDD"
		os.close(fd)
		os.unlink(p)
		# Deleted while dirty: allow a little background noise, but not
		# the ~2048 blocks a 1 MiB eager write would add.
		fd = os.open(p, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		b0 = os.stat(img).st_blocks
		os.write(fd, b"E" * (1 << 20))
		# Reading the entire dirty file must not allocate its backing.
		assert os.pread(fd, 1 << 20, 0) == b"E" * (1 << 20)
		os.close(fd)
		os.unlink(p)
		b1 = os.stat(img).st_blocks
		assert b1 - b0 < 256, ("deleted file reached backing", b0, b1)
	PY
	# Explicit no-op fsync mode: off by default; enabled it must still
	# report success and leave the data readable.
	stamp "== $label: fsync no-op =="
	FSN=/sys/module/tmpdskfs/parameters/tmpdskfs_fsync_noop
	[ "$(cat "$FSN")" = 0 ] || fail "$label fsync noop on unexpectedly"
	echo 1 > "$FSN" || fail "$label fsync noop param"
	python3 - "$MNT/fsn" "$RIMG" <<-'PY' || fail "$label fsync noop"
		import ctypes, os, sys
		p, img = sys.argv[1:]
		with open(p, "wb") as f:
		    f.write(b"n" * 65536)
		    f.flush()
		    os.fsync(f.fileno())
		assert open(p, "rb").read() == b"n" * 65536
		# sync_file_range(WRITE) is what dpkg uses. fsync_noop must make it
		# a no-op too instead of starting writeback in the caller's task.
		libc = ctypes.CDLL(None, use_errno=True)
		try:
		    sfr = libc.sync_file_range
		    sfr.argtypes = [ctypes.c_int, ctypes.c_longlong,
		                    ctypes.c_longlong, ctypes.c_uint]
		    sfr.restype = ctypes.c_int
		    def sync_range(fd, flags):
		        return sfr(fd, 0, 0, flags)
		except AttributeError:
		    sc = libc.syscall
		    sc.restype = ctypes.c_long
		    sc.argtypes = [ctypes.c_long, ctypes.c_int,
		                   ctypes.c_longlong, ctypes.c_longlong,
		                   ctypes.c_uint]
		    def sync_range(fd, flags):
		        return sc(277, fd, 0, 0, flags)
		q = p + "-sfr"
		fd = os.open(q, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		b0 = os.stat(img).st_blocks
		data = b"S" * (4 << 20)
		assert os.write(fd, data) == len(data)
		r = sync_range(fd, 2)  # SYNC_FILE_RANGE_WRITE
		assert r == 0, (r, ctypes.get_errno())
		b1 = os.stat(img).st_blocks
		assert b1 - b0 < 128, ("sync_file_range wrote back", b0, b1)
		os.sync()
		b2 = os.stat(img).st_blocks
		assert b2 - b0 < 128, ("sync wrote back", b0, b2)
		os.close(fd)
		os.unlink(q)
	PY
	echo 0 > "$FSN"
	# Compaction migrates page-cache folios. Without migrate_folio kcompactd
	# WARNs once; exercise both a dirty tmpdskfs folio and compaction.
	stamp "== $label: migrate_folio compaction =="
	python3 - "$MNT/mig" <<-'PY' || fail "$label migrate_folio populate"
		import mmap, os, sys
		p = sys.argv[1]
		with open(p, "wb") as f:
		    f.write(b"M" * (4 << 20))
		    f.flush()
		with open(p, "r+b") as f:
		    m = mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
		    m[0] = 77
		    m[1 << 20] = 78
		    m.close()
	PY
	echo 1 > /proc/sys/vm/compact_memory 2>/dev/null || true
	rm -f "$MNT/mig"
	# Last-unlink reclaim (module param, default off): page-aligned extents
	# return backing blocks, while hardlinks and open fds keep their data.
	stamp "== $label: punch on unlink =="
	PUNCH=/sys/module/tmpdskfs/parameters/tmpdskfs_punch_hole
	[ "$(cat "$PUNCH")" = 0 ] || fail "$label punch on unexpectedly"
	echo 1 > "$PUNCH" || fail "$label punch param"
	python3 - "$MNT" "$RIMG" <<-'PY' || fail "$label punch"
		import os, sys
		mnt, img = sys.argv[1:]
		def blocks():
		    return os.stat(img).st_blocks
		paths = []
		for i in range(8):
		    p = f"{mnt}/punch-{i}"
		    with open(p, "wb") as f:
		        f.write(bytes([65 + i]) * (1 << 20))
		        f.flush()
		        os.fsync(f.fileno())
		    paths.append(p)
		b0 = blocks()
		for p in paths:
		    os.unlink(p)
		b1 = blocks()
		assert b1 < b0, (b0, b1)
		p, q = f"{mnt}/hl-a", f"{mnt}/hl-b"
		with open(p, "wb") as f:
		    f.write(b"H" * (1 << 20))
		os.link(p, q)
		os.unlink(p)
		with open(q, "rb") as f:
		    assert f.read() == b"H" * (1 << 20)
		os.unlink(q)
		p = f"{mnt}/ou-punch"
		with open(p, "wb") as f:
		    f.write(b"O" * (1 << 20))
		    f.flush()
		    os.fsync(f.fileno())
		fd = os.open(p, os.O_RDWR)
		os.unlink(p)
		os.lseek(fd, 0, 0)
		assert os.read(fd, 1 << 20) == b"O" * (1 << 20)
		os.close(fd)
	PY
	echo 0 > "$PUNCH" || fail "$label punch param off"

	# Adjacent files share backing folios under readahead. With half of them
	# mmap'ed, deleting the other half must not truncate a mapped folio
	# (mm/truncate.c WARNING/BUG).
	stamp "== $label: punch vs mmap =="
	echo 1 > "$PUNCH" || fail "$label punch mmap param"
	python3 - "$MNT" <<-'PY' || fail "$label punch mmap"
		import mmap, os, sys
		root = sys.argv[1]
		n, sz = 128, 16 * 1024
		paths = []
		for i in range(n):
		    p = f"{root}/adj-{i:03d}"
		    with open(p, "wb") as f:
		        f.write(bytes([i & 255]) * sz)
		    paths.append(p)
		for p in paths:                     # populate page cache
		    with open(p, "rb") as f:
		        f.read()
		maps = []
		for i in range(0, n, 2):
		    f = open(paths[i], "rb")
		    maps.append((f, mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ), i))
		for i in range(1, n, 2):             # delete neighbours
		    os.unlink(paths[i])
		for f, m, i in maps:
		    assert bytes(m[:]) == bytes([i & 255]) * sz, i
		    m.close()
		    f.close()
		for i in range(0, n, 2):
		    os.unlink(paths[i])
	PY
	echo 0 > "$PUNCH" || fail "$label punch mmap param off"
	if dmesg | grep -qE 'WARNING:|BUG:|Oops'; then
		fail "$label punch mmap dmesg"
	fi

	# Owner and timestamps survive inode eviction/reload, including through
	# a hardlink. They come from the cold side table, never from "now" or
	# the accessing process.
	stamp "== $label: metadata across eviction =="
	python3 - "$MNT" <<-'PY' || fail "$label metadata eviction"
		import os, sys
		root = sys.argv[1]
		p, q = f"{root}/meta-keep", f"{root}/meta-hard"
		with open(p, "wb") as f:
		    f.write(b"meta\n")
		os.chown(p, 1234, 5678)
		os.chmod(p, 0o640)
		os.utime(p, ns=(946684800123456789, 946684800987654321))
		os.link(p, q)
		want = os.stat(p)
		with open("/proc/sys/vm/drop_caches", "w") as f:
		    f.write("3\n")
		for path in (p, q):
		    got = os.stat(path)
		    assert (got.st_uid, got.st_gid) == (1234, 5678), (
		        path, got.st_uid, got.st_gid)
		    assert got.st_atime_ns == want.st_atime_ns, (
		        path, got.st_atime_ns, want.st_atime_ns)
		    assert got.st_mtime_ns == want.st_mtime_ns, (
		        path, got.st_mtime_ns, want.st_mtime_ns)
		    assert got.st_ctime_ns == want.st_ctime_ns, (
		        path, got.st_ctime_ns, want.st_ctime_ns)
		os.unlink(q)
		os.unlink(p)
	PY

	# Pre-sized output: ftruncate before writes reserves a linear sparse
	# mapping, preserving holes/zero fill, truncate-invalidate semantics and
	# real backing disk sparsity (only written pages consume blocks).
	stamp "== $label: pre-sized sparse =="
	python3 - "$MNT/pre" "$RIMG" <<-'PY' || fail "$label pre-sized sparse"
		import os, sys
		path, img = sys.argv[1:]
		fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		size = 64 * 1024 * 1024
		os.ftruncate(fd, size)
		assert os.fstat(fd).st_size == size
		blk0 = os.stat(img).st_blocks
		off = 32 * 1024 * 1024
		assert os.pwrite(fd, b"X" * 4096, off) == 4096
		assert os.pread(fd, 4096, off) == b"X" * 4096
		assert os.pread(fd, 4096, 0) == b"\0" * 4096
		assert os.pread(fd, 100, size - 100) == b"\0" * 100
		grow = os.stat(img).st_blocks - blk0
		assert grow <= 4096, f"sparse ftruncate allocated {grow * 512} bytes"
		# Shrink drops the written tail; regrow must not resurrect it.
		os.ftruncate(fd, 16 * 1024 * 1024)
		os.ftruncate(fd, size)
		assert os.pread(fd, 4096, off) == b"\0" * 4096
		# Out-of-order writes within the pre-sized range stay linear.
		blocks = [bytes([65 + i]) * 4096 for i in range(16)]
		pos_of = lambda i: (i * 257 + 17) * 4096
		for i in range(15, -1, -1):
		    assert os.pwrite(fd, blocks[i], pos_of(i)) == 4096
		for i in range(16):
		    pos = pos_of(i)
		    assert os.pread(fd, 4096, pos) == blocks[i], i
		    if i + 1 < 16:
		        assert os.pread(fd, 4096, pos + 4096) == b"\0" * 4096, i
		os.ftruncate(fd, 8 * 1024 * 1024)
		os.ftruncate(fd, size)
		assert os.pread(fd, 4096, pos_of(0)) == blocks[0]
		assert os.pread(fd, 4096, pos_of(8)) == b"\0" * 4096
		assert os.pread(fd, 4096, 0) == b"\0" * 4096
		os.close(fd)
	PY
	# Large sparse logical files and offset handling: no huge reservation,
	# holes read zero, truncate/grow does not resurrect the removed tail.
	stamp "== $label: large sparse and offset =="
	python3 - "$MNT/large" <<-'PY' || fail "$label large sparse"
		import errno, os, sys
		path = sys.argv[1]
		size = 1 << 30
		fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
		os.ftruncate(fd, size + 8192)
		assert os.fstat(fd).st_size == size + 8192
		assert os.pwrite(fd, b"A" * 4096, 0) == 4096
		assert os.pwrite(fd, b"B" * 4096, size) == 4096
		assert os.pread(fd, 4096, 4096) == b"\0" * 4096
		assert os.pread(fd, 4096, size // 2) == b"\0" * 4096
		assert os.pread(fd, 4096, 0) == b"A" * 4096
		assert os.pread(fd, 4096, size) == b"B" * 4096
		os.ftruncate(fd, size // 2)
		assert os.fstat(fd).st_size == size // 2
		os.ftruncate(fd, size + 8192)
		assert os.pread(fd, 4096, size) == b"\0" * 4096
		assert os.pread(fd, 4096, size // 2) == b"\0" * 4096
		os.ftruncate(fd, 1 << 40)
		assert os.fstat(fd).st_size == 1 << 40
		assert os.pread(fd, 4096, (1 << 40) - 4096) == b"\0" * 4096
		os.ftruncate(fd, size + 8192)
		assert os.pread(fd, 4096, size) == b"\0" * 4096
		try:
		    os.pwrite(fd, b"x", (1 << 63) - 1)
		    raise AssertionError("overflowing write succeeded")
		except OSError as e:
		    assert e.errno in (errno.EFBIG, errno.EINVAL), e
		os.close(fd)
	PY
	# Two files interleave direct reservations: verify no cross-file alias.
	stamp "== $label: interleaved direct spans =="
	python3 - "$MNT/int-a" "$MNT/int-b" <<-'PY' || fail "$label interleaved direct spans"
		import os, sys, random
		paths = sys.argv[1:3]
		fds = [os.open(p, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644) for p in paths]
		n = 512
		order = list(range(n))
		random.Random(7).shuffle(order)
		values = {}
		for k in order:
		    for idx, fd in enumerate(fds):
		        off = k * 16384
		        block = bytes([(k + idx * 31) & 0xff]) * 4096
		        assert os.pwrite(fd, block, off) == 4096
		        values[(idx, k)] = block
		for fd in fds:
		    os.ftruncate(fd, n * 16384)
		for k in range(n):
		    for idx, fd in enumerate(fds):
		        off = k * 16384
		        assert os.pread(fd, 4096, off) == values[(idx, k)], (idx, k)
		        assert os.pread(fd, 4096, off + 4096) == b"\0" * 4096, (idx, k)
		for fd in fds:
		    os.close(fd)
	PY
	# sendfile/splice: pnpm copies package files with sendfile when
	# copy_file_range is unavailable across filesystems.
	stamp "== $label: sendfile =="
	python3 - "$MNT/sf-dst" <<-'PY' || fail "$label sendfile"
		import os, sys
		src = "/tmp/tmpdskfs-send-src"
		back = "/tmp/tmpdskfs-send-back"
		with open(src, "wb") as f:
		    f.write(bytes((i * 17 + 3) % 251 for i in range(65536)))
		with open(src, "rb") as s, open(sys.argv[1], "wb") as d:
		    n = os.sendfile(d.fileno(), s.fileno(), 0, 65536)
		    assert n == 65536, n
		with open(src, "rb") as f:
		    expect = f.read()
		with open(sys.argv[1], "rb") as f:
		    got = f.read()
		assert got == expect, "sendfile into tmpdskfs"
		with open(sys.argv[1], "rb") as s, open(back, "wb") as d:
		    n = os.sendfile(d.fileno(), s.fileno(), 4096, 32768)
		    assert n == 32768, n
		with open(back, "rb") as f:
		    got = f.read()
		assert got == expect[4096:4096 + 32768], "sendfile out of tmpdskfs"
		os.unlink(src)
		os.unlink(back)
	PY
	printf '%s,%d,%d\n' "$label" "$w" "$r" >> "$CSV"
	rm -f /tmp/tmpdskfs-big
	stamp "== $label: unlink =="
	# Concurrent creates/writes/unlinks in a shared directory.
	for c in 1 2 3 4 5 6 7 8; do
		(
			for i in $(seq 1 50); do
				printf 'c%s-%s\n' "$c" "$i" > "$MNT/par-$c-$i" || exit 1
				[ "$(cat "$MNT/par-$c-$i")" = "c$c-$i" ] || exit 1
				rm "$MNT/par-$c-$i" || exit 1
			done
		) &
	done
	wait || fail "$label concurrent"
	rm "$MNT/a" "$MNT/coh" "$MNT/huge" "$MNT/sub/g" "$MNT/x" "$MNT/y" "$MNT/t1" "$MNT/s1" "$MNT/s2" || fail "$label unlink"
	rmdir "$MNT/sub" || fail "$label rmdir"
	stamp "== $label: umount =="
	timeout 120 umount "$MNT" || fail "$label umount"
	stamp "== $label: rmmod =="
	timeout 120 rmmod tmpdskfs || fail "$label rmmod"
	rm -f "$RIMG"
}

run_mode direct
stamp "== buffered overwrite: full coverage, EOF and faulted prefix =="
insmod "$HERE/tmpdskfs.ko" tmpdskfs_stats_enable=1 || fail "overwrite insmod"
truncate -s 64M "$RIMG" || fail "overwrite backing"
for option in defaults large_folios; do
mount -t tmpdskfs -o "$option" "$RIMG" "$MNT" || fail "overwrite mount $option"
python3 - "$MNT/replace" <<'PY' || fail "overwrite integrity"
import ctypes as c, mmap, os, sys
def fills():
    with open("/sys/module/tmpdskfs/parameters/tmpdskfs_mmap_stats") as f:
        return int(f.read().split(",")[0])
def evict(fd):
    os.fsync(fd)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
p = mmap.PAGESIZE
fd = os.open(sys.argv[1], os.O_CREAT | os.O_RDWR, 0o600)
initial = b"A" * p + b"B" * 313
assert os.write(fd, initial) == len(initial)
evict(fd)
n = fills()
data = b"C" * p + b"D" * 313
assert os.pwrite(fd, data, 0) == len(data)
# First page is aligned; the packed final 313 bytes keep their read.
assert fills() == n + 1, (n, fills())
assert os.pread(fd, len(data), 0) == data
evict(fd)
assert os.pwrite(fd, b"E" * 13, p) == 13
assert os.pread(fd, 313, p) == b"E" * 13 + b"D" * 300
evict(fd)
# An invalid second iovec forces the copy to stop part-way through
# what appeared to be a complete page overwrite.
class Iov(c.Structure):
    _fields_ = [("base", c.c_void_p), ("size", c.c_size_t)]
src = c.create_string_buffer(b"F" * 37)
vec = (Iov * 2)(Iov(c.addressof(src), 37), Iov(None, p - 37))
os.lseek(fd, 0, os.SEEK_SET)
libc = c.CDLL(None, use_errno=True)
assert libc.writev(fd, vec, 2) == 37, c.get_errno()
evict(fd)
assert os.pread(fd, p, 0) == b"F"*37 + b"C"*(p-37)
assert os.pwrite(fd, b"G" * 313, p) == 313
os.ftruncate(fd, 2*p)
assert os.pread(fd, p, p) == b"G" * 313 + bytes(p - 313)
os.ftruncate(fd, 0)
os.lseek(fd, 0, os.SEEK_SET)
prefix = b"Z" * (17*p+53)
buf = c.create_string_buffer(prefix)
vec = (Iov * 2)(Iov(c.addressof(buf), len(prefix)), Iov(None, p))
assert libc.writev(fd, vec, 2) == len(prefix)
assert os.fstat(fd).st_size == len(prefix)
evict(fd)
assert os.pread(fd, len(prefix)+1, 0) == prefix
os.close(fd)
def calls():
    with open("/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats") as f:
        return int(f.read().split("backing_calls=")[1].split()[0])
with open(sys.argv[1], "wb", buffering=0) as f:
    assert f.write(b"A"*501) == 501
    os.fsync(f.fileno())
before = calls()
with open(sys.argv[1], "r+b", buffering=0) as f:
    assert f.read() == b"A"*501
    assert calls() == before
    with mmap.mmap(f.fileno(), 0) as mm:
        mm[17] = 66
        mm.flush()
    expected = b"A"*17+b"B"+b"A"*483
    assert os.pread(f.fileno(), 501, 0) == expected
    evict(f.fileno())
    before = calls()
    assert os.pread(f.fileno(), 501, 0) == expected
    assert calls() > before
    f.truncate(18)
    f.truncate(501)
    assert os.pread(f.fileno(), 501, 0) == expected[:18]+bytes(483)
PY
umount "$MNT" || fail "overwrite umount"
done
rmmod tmpdskfs || fail "overwrite rmmod"
rm -f "$RIMG"
stamp "== partial-page packing: disk allocation and neighbor isolation =="
insmod "$HERE/tmpdskfs.ko" || fail "packed insmod"
truncate -s 64M "$RIMG" || fail "packed backing"
mount -t tmpdskfs "$RIMG" "$MNT" || fail "packed mount"
python3 - "$MNT" "$RIMG" <<'PY' || fail "packed files"
import mmap, os, subprocess, sys
root, img = sys.argv[1:]
n, size = 128, 5001
paths = [os.path.join(root, str(i)) for i in range(n)]
for i, p in enumerate(paths):
    with open(p, "wb") as f:
        f.write(bytes([i]) * size)
subprocess.run(["sync", "-f", root], check=True)
with open(img, "r+b") as f:
    os.fsync(f.fileno())
    allocated = os.fstat(f.fileno()).st_blocks * 512
    assert n * size <= allocated <= n * 5008 + 32768, allocated
for i, p in enumerate(paths):
    with open(p, "r+b") as f:
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        with mmap.mmap(f.fileno(), 0) as mm:
            assert mm[:] == bytes([i]) * size, i
            if i % 2:
                mm[4094:4098] = b"test"
                mm.flush()
for i, p in enumerate(paths):
    expected = bytearray([i]) * size
    if i % 2:
        expected[4094:4098] = b"test"
    with open(p, "rb") as f:
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        assert f.read() == expected, i
# Force a non-page-aligned run between live neighbours, then punch only
# the interior. At least two entire backing pages must be returned.
import ctypes
for name, length in [("left", 123), ("middle", 16513), ("right", 117)]:
    with open(os.path.join(root, name), "wb") as f:
        f.write(b"A" * length)
        f.flush()
        os.fsync(f.fileno())
with open(os.path.join(root, "middle"), "r+b") as f:
    before = os.stat(img).st_blocks
    libc = ctypes.CDLL(None, use_errno=True)
    assert libc.fallocate(f.fileno(), 3, ctypes.c_longlong(17), ctypes.c_longlong(16384)) == 0, ctypes.get_errno()
    assert os.stat(img).st_blocks <= before - 16
    os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    assert f.read() == b"A"*17 + bytes(16384) + b"A"*112
for name, length in [("left", 123), ("right", 117)]:
    with open(os.path.join(root, name), "rb") as f:
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        assert f.read() == b"A" * length
PY
umount "$MNT" || fail "packed umount"
rmmod tmpdskfs || fail "packed rmmod"
rm -f "$RIMG"
stamp "== disposable: sync while active, discard only at final detach =="
insmod "$HERE/tmpdskfs.ko" tmpdskfs_stats_enable=1 || fail "disposable insmod"
for opt in disposable defaults; do
	truncate -s 256M "$RIMG" || fail "create $opt backing"
	mount -t tmpdskfs -o "$opt" "$RIMG" "$MNT" || fail "mount $opt"
	dd if=/dev/zero of="$MNT/synced" bs=1M count=1 conv=fsync status=none || fail "$opt fsync"
	[ "$(stat -c %b "$RIMG")" -gt 0 ] || fail "$opt skipped active fsync"
	dd if=/dev/zero of="$MNT/tail" bs=1M count=1 status=none || fail "$opt write"
	before=$(cut -d, -f4 /sys/module/tmpdskfs/parameters/tmpdskfs_mmap_stats)
	timeout 30 umount "$MNT" || fail "$opt umount"
	after=$(cut -d, -f4 /sys/module/tmpdskfs/parameters/tmpdskfs_mmap_stats)
	if [ "$opt" = disposable ]; then
		[ "$after" = "$before" ] || fail "unexpected disposable writeback"
	else
		[ "$after" -gt "$before" ] || fail "missing ordinary writeback"
	fi
	[ "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_ctx)" = 0 ] || fail "$opt context leak"
	rm -f "$RIMG"
done
truncate -s 256M "$RIMG" || fail "lazy backing"
mount -t tmpdskfs -o disposable "$RIMG" "$MNT" || fail "lazy disposable mount"
python3 - "$MNT" "$RIMG" <<'PY' || fail "lazy disposable last reference"
import os, mmap, subprocess, sys
root, image = sys.argv[1:]
for i in range(1024):
    with open(f"{root}/{i}", "wb") as f:
        f.write(bytes([i % 251]) * 501)
os.link(root+"/1", root+"/link")
with open(root+"/0","r+b",buffering=0) as f:
    with mmap.mmap(f.fileno(),501) as mm:
        subprocess.run(["umount","-l",root],check=True)
        mm[0:3] = b"abc"
        assert os.pread(f.fileno(),3,0)==b"abc"
        os.fsync(f.fileno())
        assert os.stat(image).st_blocks == 8
        mm[0:3] = b"xyz"
        assert os.pread(f.fileno(),3,0)==b"xyz"
PY
timeout 30 bash -c 'until [ "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_ctx)" = 0 ]; do sleep .05; done' || fail "lazy disposable context leak"
[ "$(stat -c %b "$RIMG")" = 8 ] || fail "lazy detach wrote other dirty files"
rm -f "$RIMG"
for opt in disposable,pipeline disposable,pipeline,large_folios; do
	truncate -s 128M "$RIMG" || fail "pipeline backing"
	mount -t tmpdskfs -o "$opt" "$RIMG" "$MNT" || fail "mount $opt"
	python3 - "$MNT" "$RIMG" <<'PY' || fail "$opt concurrent sync"
import concurrent.futures, ctypes, os, sys
root, img = sys.argv[1:]
os.chdir(root)
fd = os.open(".",os.O_DIRECTORY)
syncfs = ctypes.CDLL(None).syncfs
with open("remove","wb") as f:
    f.write(bytes(5<<20))
os.unlink("remove")
assert syncfs(fd)==0 and os.stat(img).st_blocks==0
def write(i):
    with open(str(i),"wb",buffering=0) as f:
        for j in range(16):
            assert f.write(bytes([i*16+j])*262144)==262144
            if j%5==4: assert syncfs(fd)==0
with concurrent.futures.ThreadPoolExecutor(4) as pool:
    list(pool.map(write,range(4)))
assert syncfs(fd)==0
with open(img,"rb") as f:
    os.fsync(f.fileno())
    os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
for i in range(4):
    with open(str(i),"rb") as f:
        os.posix_fadvise(f.fileno(),0,0,os.POSIX_FADV_DONTNEED)
        for j in range(16):
            assert f.read(262144)==bytes([i*16+j])*262144
os.close(fd)
PY
	dd if=/dev/zero of="$MNT/final" bs=1M count=9 status=none || fail "pipeline tail"
	sync -f "$MNT" || fail "pipeline sync"
	timeout 30 umount "$MNT" || fail "pipeline teardown"
	rm -f "$RIMG"
done
rmmod tmpdskfs || fail "disposable rmmod"
# Capture now: later lifecycle churn can rotate the dmesg ring.

stamp "== tar batch: truncation, ENOSPC, alignment, long names and links =="
TROOT=$(mktemp -d) || fail "tar scratch"
mkdir "$TROOT/limited"
python3 - "$TROOT" <<'PY' || fail "build tar fixtures"
import io, sys, tarfile
root = sys.argv[1]
with tarfile.open(root + "/data.tar", "w", format=tarfile.GNU_FORMAT) as t:
    for i, n in enumerate([3, 0, 11, 55, 5001, 123, 65535, 65536, 65537, 17]):
        info = tarfile.TarInfo("x"*120 if i == 3 else str(i))
        info.size = n
        t.addfile(info, io.BytesIO(bytes([i+1])*n))
        if i == 4:
            link = tarfile.TarInfo("link")
            link.type = tarfile.SYMTYPE
            link.linkname = "x"*120
            t.addfile(link)
with open(root+"/data.tar","rb") as f, open(root+"/short.tar","wb") as out:
    out.write(f.read(2048+5))  # only 5 of 11 bytes in the third member
with tarfile.open(root+"/full.tar","w") as t:
    for i in range(16):
        info = tarfile.TarInfo(str(i))
        info.size = 1024
        t.addfile(info, io.BytesIO(b"Z"*1024))
PY
insmod "$HERE/tmpdskfs.ko" || fail "tar insmod"
mount -t tmpfs -o size=4k tmpfs "$TROOT/limited" || fail "tar limited mount"
if mount -t tmpdskfs -o build="$TROOT/full.tar" "$TROOT/limited/img" "$MNT"; then
	fail "tar final flush ENOSPC ignored"
fi
umount "$TROOT/limited" || fail "tar limited umount"
if mount -t tmpdskfs -o build="$TROOT/short.tar" "$TROOT/bad" "$MNT"; then
	fail "tar short payload accepted"
fi
[ "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_ctx)" = 0 ] || fail "tar failed mount leaked"
[ "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0 ] || fail "tar failed mount leaked chunks"
mount -t tmpdskfs -o build="$TROOT/data.tar" "$TROOT/good" "$MNT" || fail "tar retry"
python3 - "$TROOT/data.tar" "$MNT" <<'PY' || fail "tar batch contents"
import os, sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    for info in t:
        path = os.path.join(sys.argv[2],info.name)
        if info.issym():
            assert os.readlink(path)==info.linkname
        else:
            with open(path,"rb") as f:
                assert f.read()==t.extractfile(info).read(), info.name
PY
umount "$MNT" || fail "tar umount"
rmmod tmpdskfs || fail "tar rmmod"
rm -rf "$TROOT"

# Checkpoint: mount 1 creates and saves. Later mounts are clones: they see the
# saved state, may change it privately, and never write the base back.
stamp "== checkpoint: mount 1 (create) =="
CIMG=/tmp/tmpdskfs-ckpt.img
CKBACK=/tmp/tmpdskfs-ckpt-backing.img
rm -f "$CIMG" "$CKBACK"
truncate -s 256M "$CKBACK"
# Punch on: the clone checks below verify the shared base is never released.
insmod "$HERE/tmpdskfs.ko" tmpdskfs_checkpoint="$CIMG" tmpdskfs_punch_hole=1 || fail "checkpoint insmod"
# Build the image directly from a directory through a tar stream: no VFS
# inode/dentry is created per source entry.
BSRC=/tmp/tmpdskfs-build-src
BTAR=/tmp/tmpdskfs-build.tar
rm -rf "$BSRC" "$BTAR"
mkdir -p "$BSRC/d/e" || fail "checkpoint mkdir"
printf 'hello checkpoint\n' > "$BSRC/d/e/f" || fail "checkpoint write f"
printf 'second\n' > "$BSRC/g" || fail "checkpoint write g"
ln -s d/e/f "$BSRC/s" || fail "checkpoint symlink"
ln "$BSRC/g" "$BSRC/g2" || fail "checkpoint link"
chmod 640 "$BSRC/g" || fail "checkpoint chmod"
python3 - "$BSRC/big" "$BSRC/mm" <<'PY' || fail "checkpoint big"
import sys
with open(sys.argv[1], "wb") as f:
    f.write(bytes(range(256)) * 4096)          # 1 MiB
with open(sys.argv[2], "wb") as f:
    f.write(b"mm-base\n" + b"m" * (65536 - 8))
PY
tar -cf "$BTAR" -C "$BSRC" . || fail "checkpoint tar"
# A checkpoint writer must preserve data even if disposable was requested.
mount -t tmpdskfs -o disposable,build="$BTAR" "$CKBACK" "$MNT" || fail "checkpoint mount1"
BIGSUM=$(sha256sum "$MNT/big" | cut -d' ' -f1)
MMSUM=$(sha256sum "$MNT/mm" | cut -d' ' -f1)
[ "$(cat "$MNT/s")" = "hello checkpoint" ] || fail "checkpoint pre-read"
# Fixed owner/timestamps: the checkpoint must carry the cold metadata table.
python3 - "$MNT/meta" <<'PY' || fail "checkpoint meta create"
import os, sys
p = sys.argv[1]
with open(p, "wb") as f:
    f.write(b"meta\n")
os.chown(p, 1234, 5678)
os.chmod(p, 0o640)
os.utime(p, ns=(946684800123456789, 946684800987654321))
PY
umount "$MNT" || fail "checkpoint umount1"
rm -rf "$BSRC" "$BTAR"
[ -s "$CIMG" ] || fail "checkpoint file not written"
stamp "== checkpoint: mount 2 (clone, private changes) =="
CKHASH=$(sha256sum "$CIMG" | cut -d' ' -f1)
mount -t tmpdskfs "$CKBACK" "$MNT" || fail "checkpoint mount2"
[ "$(cat "$MNT/d/e/f")" = "hello checkpoint" ] || fail "checkpoint restored content"
python3 - "$MNT/meta" <<'PY' || fail "checkpoint restored metadata"
import os, sys
st = os.stat(sys.argv[1])
assert (st.st_uid, st.st_gid) == (1234, 5678), (st.st_uid, st.st_gid)
assert st.st_mtime_ns == 946684800987654321, st.st_mtime_ns
PY
[ "$(cat "$MNT/s")" = "hello checkpoint" ] || fail "checkpoint restored symlink"
[ "$(stat -c %a "$MNT/g")" = 640 ] || fail "checkpoint restored mode"
[ "$(stat -c %h "$MNT/g")" = 2 ] || fail "checkpoint restored nlink"
printf 'updated\n' >> "$MNT/d/e/f" || fail "checkpoint update"
rm "$MNT/g2" || fail "checkpoint unlink"
printf 'new\n' > "$MNT/new" || fail "checkpoint create"
[ "$(cat "$MNT/d/e/f")" = "$(printf 'hello checkpoint\nupdated')" ] || fail "checkpoint private update visible"
[ ! -e "$MNT/g2" ] || fail "checkpoint private unlink visible"
umount "$MNT" || fail "checkpoint umount2"
[ "$(sha256sum "$CIMG" | cut -d' ' -f1)" = "$CKHASH" ] || fail "checkpoint image changed by clone"
stamp "== checkpoint: mount 3 (verify isolation) =="
mount -t tmpdskfs "$CKBACK" "$MNT" || fail "checkpoint mount3"
[ "$(cat "$MNT/d/e/f")" = "hello checkpoint" ] || fail "checkpoint base content changed"
[ -e "$MNT/g2" ] || fail "checkpoint base entry deleted"
[ ! -e "$MNT/new" ] || fail "checkpoint clone entry leaked"
[ "$(stat -c %h "$MNT/g")" = 2 ] || fail "checkpoint nlink changed"
umount "$MNT" || fail "checkpoint umount3"

# ---- simultaneous clone mounts on one base image ----
CLONES=${CLONES:-4}
[ "$CLONES" -ge 4 ] || fail "CLONES must be >= 4"
CKBACKSUM=$(sha256sum "$CKBACK" | cut -d' ' -f1)
stamp "== clone: $CLONES simultaneous mounts =="
CMNT=/tmp/tmpdskfs-clones
rm -rf "$CMNT"
mkdir -p "$CMNT"
for i in $(seq 0 $((CLONES - 1))); do
	mkdir -p "$CMNT/$i"
	mount -t tmpdskfs "$CKBACK" "$CMNT/$i" || fail "clone mount $i"
done
# The context table is fixed: one past it must fail the mount, not crash.
if [ "$CLONES" -ge 64 ]; then
	mkdir -p "$CMNT/overflow"
	if mount -t tmpdskfs "$CKBACK" "$CMNT/overflow" 2> /dev/null; then
		umount "$CMNT/overflow"
		fail "ctx overflow mount succeeded"
	fi
fi
priv_bytes() { stat -c %s "$CKBACK".priv.* 2>/dev/null | awk '{s += $1} END {print s + 0}'; }
[ "$(priv_bytes)" = 0 ] || fail "clone mount wrote private data"

for i in $(seq 0 $((CLONES - 1))); do
	[ "$(sha256sum "$CMNT/$i/big" | cut -d' ' -f1)" = "$BIGSUM" ] || fail "clone $i big read"
	[ "$(sha256sum "$CMNT/$i/mm" | cut -d' ' -f1)" = "$MMSUM" ] || fail "clone $i mm read"
	[ "$(cat "$CMNT/$i/d/e/f")" = "hello checkpoint" ] || fail "clone $i name read"
done

# A 4 KiB overwrite in one clone copies 4 KiB, not the 1 MiB file.
# fsync is required now that buffered writes allocate at writeback.
before=$(priv_bytes)
python3 - "$CMNT/0/big" <<'PY' || fail "clone partial overwrite"
import os, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(512 * 1024)
    f.write(b"Z" * 4096)
    f.flush()
    os.fsync(f.fileno())
PY
after=$(priv_bytes)
grow=$((after - before))
[ "$grow" -gt 0 ] || fail "partial overwrite wrote nothing"
[ "$grow" -le 8192 ] || fail "partial overwrite copied $grow bytes (file is 1 MiB)"
for i in $(seq 1 $((CLONES - 1))); do
	[ "$(sha256sum "$CMNT/$i/big" | cut -d' ' -f1)" = "$BIGSUM" ] || fail "clone $i saw clone 0 write"
done
python3 - "$CMNT/0/big" <<'PY' || fail "clone partial overwrite fsync"
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
data = os.pread(fd, 4096, 512 * 1024)
assert len(data) == 4096, len(data)
assert data == b"Z" * 4096
os.fsync(fd)
assert os.pread(fd, 4096, 512 * 1024) == b"Z" * 4096
os.close(fd)
PY
python3 - "$CMNT/0/big" <<'PY' || fail "clone partial read"
import sys
with open(sys.argv[1], "rb") as f:
    data = f.read()
expect = bytes(range(256)) * 4096
expect = expect[:512 * 1024] + b"Z" * 4096 + expect[512 * 1024 + 4096:]
assert data == expect, "partial overwrite corrupted neighbours"
PY

# Per-clone namespace and data isolation.
for i in $(seq 0 $((CLONES - 1))); do
	printf 'own-%d\n' "$i" > "$CMNT/$i/own-$i" || fail "clone $i own file"
done
for i in $(seq 0 $((CLONES - 1))); do
	[ "$(cat "$CMNT/$i/own-$i")" = "own-$i" ] || fail "clone $i own read"
	for j in $(seq 0 $((CLONES - 1))); do
		[ "$i" = "$j" ] && continue
		[ ! -e "$CMNT/$j/own-$i" ] || fail "clone $i file leaked into $j"
	done
done

# clone 0: unlink, rename, writable mmap.
rm "$CMNT/0/g2" || fail "clone 0 unlink"
mv "$CMNT/0/d/e/f" "$CMNT/0/d/e/renamed" || fail "clone 0 rename"
python3 - "$CMNT/0/mm" <<'PY' || fail "clone 0 mmap write"
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
m = mmap.mmap(fd, 0)
m[100:110] = b"MMAP0XXXXX"
m.flush()
m.close()
os.close(fd)
PY
[ ! -e "$CMNT/0/g2" ] || fail "clone 0 unlink not visible"
[ -e "$CMNT/0/d/e/renamed" ] || fail "clone 0 rename not visible"
[ ! -e "$CMNT/0/d/e/f" ] || fail "clone 0 old name still there"

# clone 1: hardlink and append.
ln "$CMNT/1/g" "$CMNT/1/g3" || fail "clone 1 hardlink"
printf 'appended-1\n' >> "$CMNT/1/d/e/f" || fail "clone 1 append"

# clone 2: truncate.
truncate -s 8 "$CMNT/2/mm" || fail "clone 2 truncate"

# Cross-checks: nothing above is visible in the other clones.
[ -e "$CMNT/1/g2" ] || fail "clone 0 unlink leaked"
[ -e "$CMNT/2/d/e/f" ] || fail "clone 0 rename leaked"
[ "$(cat "$CMNT/1/d/e/f")" = "$(printf 'hello checkpoint\nappended-1')" ] || fail "clone 1 append read"
[ "$(cat "$CMNT/2/d/e/f")" = "hello checkpoint" ] || fail "clone 1 append leaked"
[ "$(stat -c %h "$CMNT/1/g")" = 3 ] || fail "clone 1 nlink"
[ "$(stat -c %h "$CMNT/2/g")" = 2 ] || fail "clone 1 hardlink leaked"
[ "$(stat -c %s "$CMNT/2/mm")" = 8 ] || fail "clone 2 truncate read"
[ "$(stat -c %s "$CMNT/3/mm")" = 65536 ] || fail "clone 2 truncate leaked"
[ "$(sha256sum "$CMNT/3/mm" | cut -d' ' -f1)" = "$MMSUM" ] || fail "clone 3 mm changed"
[ "$(cat "$CMNT/2/d/e/f")" = "hello checkpoint" ] || fail "clone 2 base changed"

# Unmount in a mixed order; the survivors keep working.
stamp "== clone: unmount half =="
for i in $(seq 0 2 $((CLONES - 1))); do
	umount "$CMNT/$i" || fail "clone umount $i"
done
for i in $(seq 1 2 $((CLONES - 1))); do
	printf 'after-%d\n' "$i" >> "$CMNT/$i/d/e/f" || fail "clone $i after sibling unmount"
	[ "$(tail -1 "$CMNT/$i/d/e/f")" = "after-$i" ] || fail "clone $i after read"
done
for i in $(seq 1 2 $((CLONES - 1))); do
	umount "$CMNT/$i" || fail "clone umount $i (second)"
done
if compgen -G "$CKBACK.priv.*" > /dev/null; then
	fail "private backing left after unmount"
fi
[ "$(sha256sum "$CIMG" | cut -d' ' -f1)" = "$CKHASH" ] || fail "base image changed"
[ "$(sha256sum "$CKBACK" | cut -d' ' -f1)" = "$CKBACKSUM" ] || fail "base backing changed"
rm -rf "$CMNT"
stamp "== lifecycle: deferred clear/release =="
LP=/sys/module/tmpdskfs/parameters
echo 1 > "$LP/tmpdskfs_defer_release" || fail "lifecycle defer"
echo 1000 > "$LP/tmpdskfs_release_delay_ms" || fail "lifecycle delay"
mkdir -p "$CMNT/l0" "$CMNT/l1"
t0=$(date +%s%N)
mount -t tmpdskfs "$CKBACK" "$CMNT/l0" || fail "lifecycle mount0"
t1=$(date +%s%N)
echo "from-a" > "$CMNT/l0/secret" || fail "lifecycle write a"
umount "$CMNT/l0" || fail "lifecycle clear0"
t2=$(date +%s%N)
[ "$(cat "$LP/tmpdskfs_release_pending")" -ge 1 ] || fail "lifecycle not pending"
# A new workspace is usable while the old one is only logically cleared, and
# the cleared workspace's private data is not visible in it.
mount -t tmpdskfs "$CKBACK" "$CMNT/l1" || fail "lifecycle mount1"
[ ! -e "$CMNT/l1/secret" ] || fail "lifecycle data leaked"
echo "from-b" > "$CMNT/l1/secret" || fail "lifecycle write b"
[ "$(cat "$CMNT/l1/secret")" = from-b ] || fail "lifecycle data aliased"
umount "$CMNT/l1" || fail "lifecycle clear1"
# The exact backlog depth is timing dependent (a slow instrumented kernel can
# release the first workspace before the second clear). The first clear proved
# deferral; now require that the thread drains both and leaves nothing behind.
for _ in $(seq 1 60); do
	[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] && break
	sleep 1
done
[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] || fail "lifecycle release stuck"
total=$(cat "$LP/tmpdskfs_release_total_ns")
echo "lifecycle allocate_ms=$(( (t1 - t0) / 1000000 )) clear_ms=$(( (t2 - t1) / 1000000 )) release_total_ns=$total"
if compgen -G "$CKBACK.priv.*" > /dev/null; then
	fail "lifecycle private backing left after release"
fi
echo 0 > "$LP/tmpdskfs_defer_release"
echo 0 > "$LP/tmpdskfs_release_delay_ms"

stamp "== lifecycle: repeated allocate/clear =="
CYCLES=${LIFE_CYCLES:-100}
CSV=/tmp/tmpdskfs-life.csv
: > "$CSV"
echo 1 > "$LP/tmpdskfs_defer_release"
maxpending=0
maxpriv=0
fails=0
for i in $(seq 1 "$CYCLES"); do
	d=$CMNT/r$((i % 8))
	mkdir -p "$d"
	t0=$(date +%s%N)
	if ! mount -t tmpdskfs "$CKBACK" "$d" 2> /dev/null; then
		fails=$((fails + 1))
		continue
	fi
	t1=$(date +%s%N)
	umount "$d" || fail "lifecycle repeat clear"
	t2=$(date +%s%N)
	echo "$(( (t1 - t0) / 1000 )),$(( (t2 - t1) / 1000 ))" >> "$CSV"
	p=$(cat "$LP/tmpdskfs_release_pending")
	[ "$p" -gt "$maxpending" ] && maxpending=$p
	s=$(stat -c %s "$CKBACK".priv.* 2> /dev/null | awk '{s += $1} END {print s + 0}')
	[ "$s" -gt "$maxpriv" ] && maxpriv=$s
done
for _ in $(seq 1 600); do
	[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] && break
	sleep 0.05
done
[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] || fail "lifecycle repeat release stuck"
cut -d, -f1 "$CSV" > /tmp/alloc.us
cut -d, -f2 "$CSV" > /tmp/clear.us
pct() { sort -n "$1" | awk -v p="$2" '{v[NR] = $1} END { i = int((NR * p + 99) / 100); if (i < 1) i = 1; if (i > NR) i = NR; print v[i] }'; }
echo "lifecycle repeat cycles=$CYCLES fails=$fails alloc_p50=$(pct /tmp/alloc.us 50)us alloc_p95=$(pct /tmp/alloc.us 95)us alloc_p99=$(pct /tmp/alloc.us 99)us clear_p50=$(pct /tmp/clear.us 50)us clear_p95=$(pct /tmp/clear.us 95)us clear_p99=$(pct /tmp/clear.us 99)us max_pending=$maxpending max_priv_bytes=$maxpriv"
per_sec=$(( 1000000 / ($(pct /tmp/alloc.us 50) + $(pct /tmp/clear.us 50) + 1) ))
echo "lifecycle sustainable workspaces/sec ~ $per_sec"

# Allocate faster than Release: deferred slots are bounded by the ctx table,
# so the excess shows up as mount failures, not unbounded memory.
stamp "== lifecycle: backlog beyond release capacity =="
echo 50 > "$LP/tmpdskfs_release_delay_ms"
backfails=0
for i in $(seq 1 200); do
	d=$CMNT/b$((i % 8))
	mkdir -p "$d"
	if ! mount -t tmpdskfs "$CKBACK" "$d" 2> /dev/null; then
		backfails=$((backfails + 1))
		continue
	fi
	umount "$d" || fail "lifecycle backlog clear"
done
bp=$(cat "$LP/tmpdskfs_release_pending")
echo "lifecycle backlog mounts=200 fails=$backfails pending=$bp"
echo 0 > "$LP/tmpdskfs_release_delay_ms"
for _ in $(seq 1 600); do
	[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] && break
	sleep 0.05
done
[ "$(cat "$LP/tmpdskfs_release_pending")" = 0 ] || fail "lifecycle backlog stuck"
[ "$(cat "$LP/tmpdskfs_live_chunks")" = 0 ] || fail "deferred clone release leaked chunks"
echo 0 > "$LP/tmpdskfs_defer_release"
rmmod tmpdskfs || fail "checkpoint rmmod"

# rmmod with a deferred release still queued must drain the retired list:
# the worker exits on kthread_stop before it finishes the backlog.
insmod "$HERE/tmpdskfs.ko" tmpdskfs_checkpoint="$CIMG" || fail "drain insmod"
LP=/sys/module/tmpdskfs/parameters
echo 1 > "$LP/tmpdskfs_defer_release" || fail "drain defer"
echo 5000 > "$LP/tmpdskfs_release_delay_ms" || fail "drain delay"
mkdir -p "$CMNT/leak"
mount -t tmpdskfs "$CKBACK" "$CMNT/leak" || fail "drain mount"
umount "$CMNT/leak" || fail "drain clear"
[ "$(cat "$LP/tmpdskfs_release_pending")" -ge 1 ] || fail "drain not pending"
rmmod tmpdskfs || fail "drain rmmod"
if compgen -G "$CKBACK.priv.*" > /dev/null; then
	fail "drain left private backing"
fi
rm -f "$CIMG" "$CKBACK"

stamp "== direct mmap (default): write/truncate/COW clone consistency =="
DCK=/tmp/tmpdskfs-direct-ckpt.img
DBACK=/tmp/tmpdskfs-direct-backing.img
DCL=/tmp/tmpdskfs-direct-clone2
rm -rf "$DCL"; mkdir -p "$DCL"
rm -f "$DCK" "$DBACK" "$DBACK".priv.*
truncate -s 128M "$DBACK"
insmod "$HERE/tmpdskfs.ko" tmpdskfs_checkpoint="$DCK" || fail "direct ckpt insmod"
mount -t tmpdskfs "$DBACK" "$MNT" || fail "direct base mount"
python3 - "$MNT/data" <<'PY' || fail "direct base io"
import mmap, os, sys
p = sys.argv[1]
data = bytes((i * 13 + 7) & 255 for i in range(65536))
with open(p, "wb") as f:
    f.write(data)
with open(p, "r+b") as f:
    fd = f.fileno()
    with mmap.mmap(fd, 0, prot=mmap.PROT_READ | mmap.PROT_WRITE) as m:
        assert bytes(m[:4096]) == data[:4096]
        m[8192:8196] = b"WRT1"
        m.flush()
        os.pwrite(fd, b"ENGN", 8192)
        os.fsync(fd)
        assert m[8192:8196] == b"ENGN", bytes(m[8192:8196])
        os.ftruncate(fd, 32768)
        assert os.fstat(fd).st_size == 32768
    os.ftruncate(fd, 65536)
got = open(p, "rb").read()
assert got[8192:8196] == b"ENGN"
assert got[32768:] == b"\0" * (65536 - 32768)
PY
# A writable shared mapping, written and then unmapped without msync. It must
# use the tmpdskfs folio path (a backing folio mapped into a foreign inode's
# VMA cannot be write-protected by the backing inode's writeback, and zap then
# calls ext4_dirty_folio unlocked: the dmesg check below catches that WARN).
python3 - "$MNT/dirty" <<'PY' || fail "direct dirty munmap"
import mmap, os, sys
p = sys.argv[1]
with open(p, "wb") as f:
    f.write(b"C" * 8192)
    f.flush()
    os.fsync(f.fileno())
fd = os.open(p, os.O_RDWR)
m = mmap.mmap(fd, 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
m[0:4] = b"DIRT"
m.close()                      # munmap zaps a dirty PTE, no msync
os.fsync(fd)
os.close(fd)
PY
umount "$MNT" || fail "direct base umount"
DBACKSUM=$(sha256sum "$DBACK" | cut -d' ' -f1)
mount -t tmpdskfs "$DBACK" "$MNT" || fail "direct clone1 mount"
mount -t tmpdskfs "$DBACK" "$DCL" || fail "direct clone2 mount"
python3 - "$MNT/data" "$DCL/data" <<'PY' || fail "direct clone cow"
import mmap, os, sys
p1, p2 = sys.argv[1:]
base = open(p1, "rb").read()
assert len(base) == 65536
# Read-only direct mmap on clone maps the shared base page.
with open(p2, "rb") as f:
    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
        assert bytes(m[:4096]) == base[:4096]
# Writable shared mmap on clone must COW (fallback), never touch base.
with open(p1, "r+b") as f:
    fd = f.fileno()
    with mmap.mmap(fd, 0, prot=mmap.PROT_READ | mmap.PROT_WRITE) as m:
        m[0:4] = b"COW!"
        m.flush()
        os.pwrite(fd, b"TRUN", 100)
        os.fsync(fd)
        assert m[100:104] == b"TRUN"
with open(p1, "rb") as f:
    assert f.read(4) == b"COW!"
# Sibling clone stays on the original base data.
with open(p2, "rb") as f:
    other = f.read()
    assert other[:4] == base[:4]
    assert other[100:104] == base[100:104]
# Sibling write/truncate stays private too.
with open(p2, "r+b") as f:
    f.seek(0)
    f.write(b"NEW2")
    f.truncate(4096)
with open(p1, "rb") as f:
    assert f.read(4) == b"COW!"
    assert os.fstat(f.fileno()).st_size == 65536
PY
[ "$(sha256sum "$DBACK" | cut -d' ' -f1)" = "$DBACKSUM" ] || fail "direct clone modified base backing"
umount "$DCL" || fail "direct clone2 umount"
umount "$MNT" || fail "direct clone1 umount"
rmmod tmpdskfs || fail "direct ckpt rmmod"
rm -f "$DCK" "$DBACK" "$DBACK".priv.*
rm -rf "$DCL"

# COW allocation failure: with the private backing full, one overwrite must
# fail and the old base data must still read back unchanged.
stamp "== COW failure: private backing full =="
SMALL=/tmp/tmpdskfs-small
umount "$SMALL" 2>/dev/null || true
rm -rf "$SMALL"
mkdir -p "$SMALL"
mount -t tmpfs -o size=2m tmpfs "$SMALL" || fail "small tmpfs mount"
SMBACK=$SMALL/backing.img
SMCKPT=$SMALL/ckpt.img
insmod "$HERE/tmpdskfs.ko" tmpdskfs_checkpoint="$SMCKPT" || fail "small insmod"
mount -t tmpdskfs "$SMBACK" "$MNT" || fail "small mount1"
python3 - "$MNT/keep" <<'PY' || fail "small keep write"
import sys
with open(sys.argv[1], "wb") as f:
    f.write(bytes(range(256)) * 256)	# 64 KiB
PY
KEEPSUM=$(sha256sum "$MNT/keep" | cut -d' ' -f1)
umount "$MNT" || fail "small umount1"
mount -t tmpdskfs "$SMBACK" "$MNT" || fail "small clone mount"
# Fill the private backing (how far it gets is not the point).
dd if=/dev/zero of="$MNT/fill" bs=64k count=64 status=none 2> /dev/null || true
sync
# The write itself may stay in the page cache; fsync is where the failed
# allocation must surface.
if python3 - "$MNT/keep" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
os.pwrite(fd, b"Q" * 4096, 4096)
os.fsync(fd)
os.close(fd)
PY
then
	fail "overwrite succeeded with a full private backing"
fi
umount "$MNT" || fail "small umount2"
# Reload from the checkpoint: the base image must be unchanged.
mount -t tmpdskfs "$SMBACK" "$MNT" || fail "small remount"
[ "$(sha256sum "$MNT/keep" | cut -d' ' -f1)" = "$KEEPSUM" ] || fail "COW failure lost data"
umount "$MNT" || fail "small umount3"
rmmod tmpdskfs || fail "small rmmod"
umount "$SMALL" || fail "small tmpfs umount"

# Normal writer ENOSPC: a small host tmpfs is the physical upper bound for
# the single backing file. Once it is full, writes must fail/partially fail
# with ENOSPC without corrupting committed data, and workspace destroy/delete
# (unmount + remove backing) must reclaim the space so a fresh mount works.
stamp "== normal writer ENOSPC and bulk reclaim =="
NORM=/tmp/tmpdskfs-enospc-host
umount "$NORM" 2>/dev/null || true
rm -rf "$NORM"
mkdir -p "$NORM"
mount -t tmpfs -o size=4m tmpfs "$NORM" || fail "enospc tmpfs mount"
insmod "$HERE/tmpdskfs.ko" || fail "enospc insmod"
if mount -t tmpdskfs -o fsync_noop,fsync_full "$NORM/backing.img" "$MNT"; then
	fail "conflicting sync options accepted"
fi
for sync_mode in defaults fsync_full large_folios disposable,pipeline; do
stamp "== ENOSPC: $sync_mode =="
mount -t tmpdskfs -o "$sync_mode" "$NORM/backing.img" "$MNT" || fail "enospc mount $sync_mode"
if [ "$sync_mode" = fsync_full ]; then
	echo 1 > /sys/module/tmpdskfs/parameters/tmpdskfs_fsync_noop || fail "enable global noop"
fi
python3 - "$MNT" "$NORM" <<'PY' || fail "normal writer ENOSPC"
import ctypes, errno, hashlib, os, sys
root, host = sys.argv[1], sys.argv[2]
libc = ctypes.CDLL(None, use_errno=True)
directory = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
pressure = os.path.join(host, "pressure")
with open(pressure, "wb") as f:
    f.write(bytes(4 * 1024 * 1024 - 8192))
probe = os.path.join(root, "syncfs-error")
payload = bytes(range(251)) * 200
with open(probe, "w+b", buffering=0) as writer, open(probe, "rb") as observer:
    assert writer.write(payload) == len(payload)
    assert libc.syncfs(directory) == -1 and ctypes.get_errno() == errno.ENOSPC
    assert os.pread(writer.fileno(), len(payload), 0) == payload
    os.unlink(pressure)
    assert libc.syncfs(directory) == 0
    # Successful retry must not erase a past failure for either open file.
    for f in (writer, observer):
        try:
            os.fsync(f.fileno())
        except OSError as e:
            assert e.errno == errno.ENOSPC, e
        else:
            raise AssertionError("missed earlier writeback error")
        os.fsync(f.fileno())
    os.posix_fadvise(writer.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
    assert observer.read() == payload
os.close(directory)
os.unlink(probe)
keep = os.path.join(root, "keep")
# Leave less than a full writeback batch even with order-0 folios.
data = bytes((i * 29 + 7) & 255 for i in range(512 * 1024 + 4096))
with open(keep, "wb") as f:
    f.write(data)
    f.flush()
    os.fsync(f.fileno())
keep_sum = hashlib.sha256(data).hexdigest()

# Buffered writes stay in the page cache; host exhaustion is reported by
# writeback (fsync), not by write().
fill = os.path.join(root, "fill")
fd = os.open(fill, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
written = 0
for i in range(256):
    remaining = bytes([i & 255]) * (64 * 1024)
    while remaining:
        n = os.write(fd, remaining)
        assert n > 0, "write returned 0"
        written += n
        remaining = remaining[n:]
try:
    os.fsync(fd)
    raise AssertionError("fsync succeeded on a full host")
except OSError as e:
    assert e.errno == errno.ENOSPC, e
os.close(fd)
assert written >= 1024 * 1024, f"only wrote {written} bytes"

# Committed data must not be corrupted; a recorded error is acceptable.
try:
    with open(keep, "rb") as f:
        got = f.read()
except OSError as e:
    assert e.errno == errno.ENOSPC, e
else:
    assert hashlib.sha256(got).hexdigest() == keep_sum, "keep changed"

# The backing file's physical/logical size stays within the host tmpfs limit.
cap = os.statvfs(host)
limit = cap.f_blocks * cap.f_frsize
backing = os.stat(os.path.join(host, "backing.img"))
assert backing.st_blocks * 512 <= limit, (backing.st_blocks * 512, limit)
PY
umount "$MNT" || fail "enospc umount"
[ "$(cat /sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks)" = 0 ] || fail "enospc leaked chunks: $sync_mode"
echo 0 > /sys/module/tmpdskfs/parameters/tmpdskfs_fsync_noop || fail "reset global noop"
rm -f "$NORM/backing.img"
done
mount -t tmpdskfs "$NORM/backing.img" "$MNT" || fail "enospc recreate mount"
python3 - "$MNT" <<'PY' || fail "normal writer forward progress after reclaim"
import os, sys
root = sys.argv[1]
assert not os.path.exists(os.path.join(root, "fill"))
payload = bytes((i * 47 + 3) & 255 for i in range(1024 * 1024))
with open(os.path.join(root, "fresh"), "wb") as f:
    f.write(payload)
with open(os.path.join(root, "fresh"), "rb") as f:
    assert f.read() == payload
PY
umount "$MNT" || fail "enospc remount umount"
rmmod tmpdskfs || fail "enospc rmmod"
umount "$NORM" || fail "enospc host tmpfs umount"
rm -rf "$NORM"

stamp "== storage backends: multi/cpu/mem/block =="
be_check() { # label
	local label=$1 dir
	dir=/tmp/tmpdskfs-be-work
	rm -rf "$dir"; mkdir -p "$dir"
	python3 - "$MNT" <<'PY' || fail "backend $label io"
import mmap, os, sys
root = sys.argv[1]
a = os.path.join(root, "a.bin")
data = bytes((i * 37 + 11) & 255 for i in range(200000))
with open(a, "wb") as f:
    f.write(data)
assert open(a, "rb").read() == data
with open(a, "r+b") as f:
    f.seek(70000)
    f.write(b"Z" * 5000)
with open(a, "rb") as f:
    got = f.read()
assert got[70000:75000] == b"Z" * 5000 and len(got) == len(data)
with open(a, "rb") as f:
    with mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
        assert bytes(m[:4096]) == data[:4096]
with open(a, "r+b") as f:
    fd = f.fileno()
    with mmap.mmap(fd, 0,
                   prot=mmap.PROT_READ | mmap.PROT_WRITE) as m:
        m[4096:4100] = b"WXYZ"
        m.flush()
        # Engine write while writable mapping is open must be visible.
        os.pwrite(fd, b"ENGN", 4096)
        os.fsync(fd)
        assert m[4096:4100] == b"ENGN", bytes(m[4096:4100])
        m[4096:4100] = b"BACK"
        m.flush()
with open(a, "rb") as f:
    assert f.read()[4096:4100] == b"BACK"
# same-file fsync plus a second dirty file: both stay coherent.
b2 = os.path.join(root, "other.bin")
with open(b2, "wb") as f:
    f.write(b"other" * 5000)
    f.flush()
    os.fsync(f.fileno())
with open(a, "r+b") as f:
    f.seek(8192)
    f.write(b"F" * 64)
    f.flush()
    os.fsync(f.fileno())
with open(a, "rb") as f:
    assert f.read()[8192:8256] == b"F" * 64
with open(b2, "rb") as f:
    assert f.read() == b"other" * 5000
os.unlink(b2)
# A read-only direct mapping must be coherent after an engine write.
with open(a, "r+b") as f:
    fd = f.fileno()
    with mmap.mmap(fd, 0, prot=mmap.PROT_READ) as m:
        assert m[0:4] == data[0:4]
        os.pwrite(fd, b"COH1", 0)
        os.fsync(fd)
        assert m[0:4] == b"COH1", bytes(m[0:4])
        os.pwrite(fd, b"ABCD" * 4096, 65536 - 16384)
        assert m[65536 - 16384:65536 - 16380] == b"ABCD"
# Truncate while a mapping is still open, then grow again.
with open(a, "r+b") as f:
    fd = f.fileno()
    m = mmap.mmap(fd, 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
    os.ftruncate(fd, 70000)
    os.ftruncate(fd, 100000)
    m.close()
with open(a, "r+b") as f:
    f.truncate(100000)
assert os.path.getsize(a) == 100000
with open(a, "ab") as f:
    f.write(b"tail")
assert os.path.getsize(a) == 100004
os.rename(a, os.path.join(root, "b.bin"))
assert sorted(os.listdir(root)) == ["b.bin"]
os.unlink(os.path.join(root, "b.bin"))
PY
	rm -rf "$dir"
}
rm -f /tmp/tmpdskfs-be.img /tmp/tmpdskfs-be.img.b*
insmod "$HERE/tmpdskfs.ko" || fail "be insmod"
truncate -s 64M /tmp/tmpdskfs-be.img
mount -t tmpdskfs /tmp/tmpdskfs-be.img "$MNT" || fail "be mount"
be_check single
python3 - "$MNT" <<'PY' || fail "mmap direct isolation/concurrency"
import mmap, os, sys, threading
root = sys.argv[1]
def write_file(path, data):
    with open(path, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
def read_file(path):
    with open(path, "rb") as f:
        return f.read()
a_path = os.path.join(root, "iso-a.bin")
b_path = os.path.join(root, "iso-b.bin")
c_path = os.path.join(root, "iso-c.bin")
A = bytes((i * 13 + 1) & 255 for i in range(65536))
B = bytes((i * 29 + 7) & 255 for i in range(65536))
C = bytes((i * 53 + 11) & 255 for i in range(65536))
for pth, data in ((a_path, A), (b_path, B), (c_path, C)):
    write_file(pth, data)
fa = open(a_path, "r+b")
fb = open(b_path, "r+b")
fc = open(c_path, "r+b")
ma = mmap.mmap(fa.fileno(), 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
mb = mmap.mmap(fb.fileno(), 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
mc = mmap.mmap(fc.fileno(), 0, prot=mmap.PROT_READ | mmap.PROT_WRITE)
# Adjacent dense files: writes through one mapping must not touch neighbors.
B_mod = B
ma[4096:8192] = b"A" * 4096
os.pwrite(fa.fileno(), b"ENGINE-A", 12288)
os.fsync(fa.fileno())
assert ma[12288:12296] == b"ENGINE-A"
assert bytes(mb[:]) == B_mod and bytes(mc[:]) == C, "mmap neighbor changed"
mb[0:4096] = b"B" * 4096
B_mod = b"B" * 4096 + B[4096:]
assert bytes(mb[:]) == B_mod
assert bytes(ma[4096:8192]) == b"A" * 4096 and bytes(mc[:]) == C
# Truncate one file while its mapping is open; neighbors stay intact.
os.ftruncate(fa.fileno(), 32768)
assert os.fstat(fa.fileno()).st_size == 32768
assert bytes(mb[:]) == B_mod and bytes(mc[:]) == C
os.ftruncate(fa.fileno(), 65536)
# Unlink b while mapped; create a new file at the same name. Old mapping
# keeps its own shared pages until unmap; new file has independent data.
old_fd = fb.fileno()
os.unlink(b_path)
mb[4096:8192] = b"U" * 4096
os.pwrite(old_fd, b"UNL", 20480)
os.fsync(old_fd)
B_mod = b"B" * 4096 + b"U" * 4096 + B[8192:20480] + b"UNL" + B[20483:]
assert bytes(mb[:]) == B_mod
B2 = bytes((i * 67 + 19) & 255 for i in range(32768))
write_file(b_path, B2)
assert read_file(b_path) == B2
assert bytes(mb[:]) == B_mod, "old unlinked mapping aliased new file"
# Concurrent engine writes to c while mmap reads and neighbor a is checked.
page_pat = [bytes([i]) * 4096 for i in range(16)]
c_fd = fc.fileno()
for i in range(16):
    os.pwrite(c_fd, page_pat[i], i * 4096)
os.fsync(c_fd)
stop = threading.Event()
errs = []
lock = threading.Lock()
def worker(idx):
    try:
        n = 0
        while not stop.is_set() and n < 250:
            pg = idx + (n % 4) * 4
            os.pwrite(c_fd, page_pat[pg], pg * 4096)
            if n % 25 == 0:
                os.fsync(c_fd)
            n += 1
    except Exception as exc:
        with lock:
            errs.append(exc)
threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
for t in threads:
    t.start()
try:
    for _ in range(150):
        got = bytes(mc[:])
        if len(got) != 65536:
            raise AssertionError(len(got))
        for i in range(16):
            if got[i * 4096:(i + 1) * 4096] != page_pat[i]:
                raise AssertionError(f"page {i} corrupted")
        if bytes(ma[:4096]) != A[:4096]:
            raise AssertionError("neighbor a changed during c writes")
finally:
    stop.set()
    for t in threads:
        t.join()
if errs:
    raise AssertionError(errs)
assert read_file(c_path) == b"".join(page_pat)
mb.close(); fb.close()
ma.close(); fa.close()
mc.close(); fc.close()
os.unlink(a_path)
os.unlink(b_path)
os.unlink(c_path)
PY
umount "$MNT" || fail "be umount"
rmmod tmpdskfs || fail "be rmmod"
rm -f /tmp/tmpdskfs-be.img /tmp/tmpdskfs-be.img.b*

dmesg | grep -E "tmpdskfs" | tee "$OUT/dmesg.txt"
# The ring was cleared at start, so any warning below is from this run even
# when its first line (e.g. ext4_dirty_folio) does not name tmpdskfs.
dmesg > "$OUT/dmesg-full.txt"
grep -E 'WARNING:|BUG:|Oops|general protection|Unable to handle' "$OUT/dmesg-full.txt" \
	> "$OUT/kernel-errors.txt" || true
if [ -s "$OUT/kernel-errors.txt" ]; then
	echo "KERNEL ERRORS:"
	cat "$OUT/kernel-errors.txt"
	exit 1
fi
echo "TMPDSKFS_VFS_OK"
