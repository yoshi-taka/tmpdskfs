//! Minimal VFS filesystem data path in freestanding no_std Rust.
//!
//! There is one data path: dense extents in the backing file, with the
//! backing file's page cache (or mapped backing pages) serving reads and
//! writes. There is no Rust-side block cache or LRU layer.
//!
//! The namespace (names, inodes, directory entries) is the pool-backed
//! engine from `tmpdskfs-engine`; C only bridges VFS objects to it.
//!
//! Every mount owns one `Ctx` (namespace, file table, extent arena, data
//! path). A checkpoint image is shared read-only by all clone mounts; each
//! store copies a chunk on its first change. File data is split by offset:
//! base data lives below `BASE_LIMIT` in the shared backing, clone writes go
//! above it in the mount's private backing.
//!
//! No `alloc` crate and no dependency on Rust for Linux.

#![no_std]

extern crate self as tmpdskfs_engine;

#[path = "../../rust-fs/crates/tmpdskfs-engine/src/extent.rs"]
pub mod extent;
#[path = "../../rust-fs/crates/tmpdskfs-engine-kernel/src/chunked.rs"]
pub mod chunked;
#[path = "../../rust-fs/crates/tmpdskfs-engine/src/name_arena.rs"]
pub mod name_arena;
#[path = "../../rust-fs/crates/tmpdskfs-engine/src/namespace.rs"]
pub mod namespace;
#[path = "../../rust-fs/crates/tmpdskfs-engine-kernel/src/namespace_kernel.rs"]
pub mod namespace_kernel;

// `extern crate self as tmpdskfs_engine` lets the shared engine sources keep
// their `tmpdskfs_engine::...` paths in this single-crate build.

use core::mem::MaybeUninit;
use core::panic::PanicInfo;
use core::ptr::NonNull;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Error {
    NoMem,
    Overflow,
    Invalid,
    NotFound,
    Exists,
    NotDir,
    IsDir,
    NotEmpty,
}

pub type Result<T> = core::result::Result<T, Error>;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    #[cfg(target_arch = "x86_64")]
    unsafe {
        core::arch::asm!("ud2", options(noreturn));
    }
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!("brk #0x1234", options(noreturn));
    }
    #[allow(unreachable_code)]
    loop {
        core::hint::spin_loop();
    }
}

extern "C" {
    fn kfs_chunk_alloc(bytes: usize) -> *mut u8;
    fn kfs_chunk_free(ptr: *mut u8, bytes: usize);
    fn kfs_lock(ctx: u32);
    fn kfs_unlock(ctx: u32);
    fn kfs_stat_extent();
    fn kfs_punch_enabled() -> bool;
}

const CHUNK: usize = 4096;
const PAGE_SIZE: usize = 4096;

// Data offsets below BASE_LIMIT are base-image data (read-only for a clone);
// clone allocations start at BASE_LIMIT and live in the private backing.
// Keep in sync with the doff split described in research/instant-states.md §7.
const BASE_LIMIT: u64 = 1 << 40;

// Mount contexts are a fixed array; exceeding it is an explicit mount error.
const MAX_CTX: usize = 64;

// One inline extent keeps FileData at 40 B/file; a second extent (or a
// rewrite split) spills to a 4-slot range in the shared extent arena. Most
// files have <= 1 extent, so this saves 24 B/file versus two inline slots.
const INLINE_EXTENTS: usize = 1;
const EXTENT_INLINE: usize = 8;
const EXTENT_INDEX: usize = 64;
const MAX_EXTENT_ORDER: u8 = 20;
const FILES_INLINE: usize = 8;
// 64 index chunks address ~1.8M file handles at 72 B each, so the probe
// covers the 1M-file measurements. The inline directory is 1 KiB; Ctx is
// still a few KiB and is built in place, never as one stack temporary.
const FILES_INDEX: usize = 64;

#[derive(Clone, Copy)]
struct KernelSource;

impl chunked::ChunkSource for KernelSource {
    fn chunk(&mut self, bytes: usize) -> Option<NonNull<u8>> {
        let p = unsafe { kfs_chunk_alloc(bytes) };
        NonNull::new(p)
    }

    fn index_chunk(&mut self) -> Option<NonNull<u8>> {
        let p = unsafe { kfs_chunk_alloc(CHUNK) };
        NonNull::new(p)
    }

    fn free(&mut self, ptr: NonNull<u8>, bytes: usize) {
        unsafe { kfs_chunk_free(ptr.as_ptr(), bytes) }
    }
}

type ExtentVec = chunked::ChunkedVec<KernelSource, extent::Extent, EXTENT_INLINE, EXTENT_INDEX>;

/// Power-of-two range allocator over one shared extent array. Freed ranges
/// are reused exactly by size class; the bump pointer only advances when a
/// class is empty.
struct SharedExtents {
    mem: ExtentVec,
    /// Head offset + 1 per order (0 = empty); the next link lives in `foff`.
    free: [u32; MAX_EXTENT_ORDER as usize + 1],
    bump: usize,
    live: usize,
}

impl SharedExtents {
    fn new(src: KernelSource) -> Self {
        Self {
            mem: chunked::ChunkedVec::new(src),
            free: [0; MAX_EXTENT_ORDER as usize + 1],
            bump: 0,
            live: 0,
        }
    }

    fn alloc(&mut self, order: u8) -> Result<u32> {
        if order as usize >= self.free.len() {
            return Err(Error::NoMem);
        }
        let head = self.free[order as usize];
        if head != 0 {
            let off = head - 1;
            let next = self.mem.get(off as usize).map(|e| e.foff as u32).unwrap_or(0);
            self.free[order as usize] = next;
            self.live += 1 << order;
            return Ok(off);
        }
        let need = 1usize << order;
        let off = self.bump;
        let end = off.checked_add(need).ok_or(Error::Overflow)?;
        while self.mem.len() < end {
            self.mem.push(extent::Extent {
                foff: 0,
                doff: 0,
                len: 0,
            })?;
        }
        self.bump = end;
        self.live += need;
        Ok(off as u32)
    }

    fn free(&mut self, order: u8, off: u32) {
        if order as usize >= self.free.len() || self.live < 1 << order {
            return;
        }
        let head = self.free[order as usize];
        if let Some(s) = self.mem.get_mut(off as usize) {
            s.foff = head as u64;
        }
        self.free[order as usize] = off + 1;
        self.live -= 1 << order;
    }

    fn get(&self, i: u32) -> Option<extent::Extent> {
        self.mem.get(i as usize).copied()
    }

    fn set(&mut self, i: u32, e: extent::Extent) {
        if let Some(s) = self.mem.get_mut(i as usize) {
            *s = e;
        }
    }

    /// Move `count` extents at `start` one slot right. Caller reserves spare
    /// capacity. Bulk chunk copies replace per-element shifts: random writes
    /// insert into a long sorted extent array, so element-by-element loops
    /// made each write quadratic and dominated cargo sys time on arm64.
    fn shift_right(&mut self, start: usize, count: usize) {
        if count == 0 {
            return;
        }
        let slots = chunked::CHUNK_BYTES / core::mem::size_of::<extent::Extent>();
        let end = start + count;
        let first = (start + 1) / slots;
        let mut c = end / slots;
        loop {
            let cs = c * slots;
            let lo = core::cmp::max(cs, start + 1);
            let hi = core::cmp::min(cs + slots, end + 1);
            if lo < hi {
                let carry = if lo == cs {
                    if c > 0 {
                        self.get((cs - 1) as u32)
                    } else {
                        None
                    }
                } else {
                    None
                };
                let Some(chunk) = self.mem.chunk_mut(c) else {
                    return;
                };
                let ptr = chunk.as_mut_ptr().cast::<extent::Extent>();
                if lo == cs {
                    let n = hi - lo - 1;
                    if n > 0 {
                        // Safety: both ranges are inside this chunk and
                        // overlap; ptr::copy shifts them safely.
                        unsafe { core::ptr::copy(ptr, ptr.add(1), n) };
                    }
                    if let Some(e) = carry {
                        // Safety: slot 0 is inside this chunk.
                        unsafe { ptr.write(e) };
                    }
                } else {
                    let n = hi - lo;
                    let src = lo - 1 - cs;
                    let dst = lo - cs;
                    // Safety: source and destination stay inside this chunk.
                    unsafe { core::ptr::copy(ptr.add(src), ptr.add(dst), n) };
                }
            }
            if c == first {
                break;
            }
            c -= 1;
        }
    }

    /// Move `count` extents after `dst` one slot left into `dst`.
    fn shift_left(&mut self, dst: usize, count: usize) {
        if count == 0 {
            return;
        }
        let slots = chunked::CHUNK_BYTES / core::mem::size_of::<extent::Extent>();
        let end = dst + count;
        let first = dst / slots;
        let last = (end - 1) / slots;
        let mut c = first;
        loop {
            let cs = c * slots;
            let lo = core::cmp::max(cs, dst);
            let hi = core::cmp::min(cs + slots, end);
            if lo < hi {
                let boundary = hi == cs + slots;
                let carry = if boundary { self.get(hi as u32) } else { None };
                let Some(chunk) = self.mem.chunk_mut(c) else {
                    return;
                };
                let ptr = chunk.as_mut_ptr().cast::<extent::Extent>();
                if boundary {
                    let n = hi - lo - 1;
                    if n > 0 {
                        let src = lo + 1 - cs;
                        let dst = lo - cs;
                        // Safety: both ranges stay inside this chunk and
                        // overlap; ptr::copy shifts them safely.
                        unsafe { core::ptr::copy(ptr.add(src), ptr.add(dst), n) };
                    }
                    if let Some(e) = carry {
                        // Safety: the last slot is inside this chunk.
                        unsafe { ptr.add(slots - 1).write(e) };
                    }
                } else {
                    let n = hi - lo;
                    let src = lo + 1 - cs;
                    let dst = lo - cs;
                    // Safety: source and destination stay inside this chunk.
                    unsafe { core::ptr::copy(ptr.add(src), ptr.add(dst), n) };
                }
            }
            if c == last {
                break;
            }
            c += 1;
        }
    }
}

/// Per-file extent storage: inline array first, shared arena range after.
struct FileExtents {
    len: u32,
    off: u32,
    /// 0 = inline; otherwise the arena range capacity (a power of two).
    cap: u32,
    inline: [extent::Extent; INLINE_EXTENTS],
}

impl FileExtents {
    const fn new() -> Self {
        Self {
            len: 0,
            off: 0,
            cap: 0,
            inline: [extent::Extent {
                foff: 0,
                doff: 0,
                len: 0,
            }; INLINE_EXTENTS],
        }
    }

    fn capacity(&self) -> usize {
        if self.cap == 0 {
            INLINE_EXTENTS
        } else {
            self.cap as usize
        }
    }

    fn get_in(&self, a: Option<&SharedExtents>, i: usize) -> Option<extent::Extent> {
        if self.cap == 0 {
            self.inline.get(i).copied()
        } else {
            a?.get(self.off + i as u32)
        }
    }

    fn set_in(&mut self, a: Option<&mut SharedExtents>, i: usize, e: extent::Extent) {
        if self.cap == 0 {
            if let Some(s) = self.inline.get_mut(i) {
                *s = e;
            }
        } else if let Some(a) = a {
            a.set(self.off + i as u32, e);
        }
    }

    /// Return a spilled range to the arena of `ctx`.
    fn release(&mut self, ctx: u32) {
        if self.cap != 0 {
            if let Some(a) = arena_of(ctx) {
                a.free(self.cap.trailing_zeros() as u8, self.off);
            }
        }
        self.len = 0;
        self.off = 0;
        self.cap = 0;
    }
}

impl extent::ExtentStore for FileExtents {
    type Ctx = u32;

    fn len(&self) -> usize {
        self.len as usize
    }

    fn get(&self, i: usize, ctx: &u32) -> Option<extent::Extent> {
        if i >= self.len as usize {
            return None;
        }
        self.get_in(arena_ref_of(*ctx), i)
    }

    fn set(&mut self, i: usize, e: extent::Extent, ctx: &u32) {
        if i < self.len as usize {
            self.set_in(arena_of(*ctx), i, e);
        }
    }

    fn try_reserve(&mut self, extra: usize, ctx: &u32) -> Result<()> {
        let need = self.len as usize + extra;
        if need <= self.capacity() {
            return Ok(());
        }
        let ncap = need.next_power_of_two().max(4);
        let order = ncap.trailing_zeros() as u8;
        let Some(a) = arena_of(*ctx) else {
            return Err(Error::NoMem);
        };
        let noff = a.alloc(order)?;
        for i in 0..self.len as usize {
            if let Some(e) = self.get_in(Some(a), i) {
                a.set(noff + i as u32, e);
            }
        }
        if self.cap != 0 {
            a.free(self.cap.trailing_zeros() as u8, self.off);
        }
        self.off = noff;
        self.cap = ncap as u32;
        Ok(())
    }

    fn insert(&mut self, i: usize, e: extent::Extent, ctx: &u32) {
        let n = self.len as usize;
        if i > n || n >= self.capacity() {
            return;
        }
        if self.cap == 0 {
            let mut j = n;
            while j > i {
                self.inline[j] = self.inline[j - 1];
                j -= 1;
            }
            self.inline[i] = e;
            self.len += 1;
            return;
        }
        let Some(a) = arena_of(*ctx) else { return };
        let base = self.off as usize;
        a.shift_right(base + i, n - i);
        a.set((base + i) as u32, e);
        self.len += 1;
    }

    fn remove(&mut self, i: usize, ctx: &u32) {
        let n = self.len as usize;
        if i >= n {
            return;
        }
        if self.cap != 0 {
            if let Some(a) = arena_of(*ctx) {
                let base = self.off as usize;
                a.shift_left(base + i, n - i - 1);
            }
        }
        self.len = (n - 1) as u32;
    }

    fn truncate(&mut self, n: usize, _ctx: &u32) {
        self.len = (self.len as usize).min(n) as u32;
    }
}

struct FileData {
    map: extent::ExtentMap<FileExtents>,
}

const _: () = assert!(core::mem::size_of::<FileData>() <= 40);

impl FileData {
    fn new() -> Self {
        Self {
            map: extent::ExtentMap::from_store(FileExtents::new()),
        }
    }
}

type FileVec = chunked::ChunkedVec<KernelSource, FileData, FILES_INLINE, FILES_INDEX>;
type FileFree = chunked::ChunkedVec<KernelSource, u32, 4, 8>;

// ---------------- cold inode metadata ----------------
//
// uid/gid/atime/mtime/ctime are VFS inode attributes that the namespace Node
// (40 B) does not carry. A record exists only while the inode is evicted, so
// a mount that never evicts pays nothing; records are part of the checkpoint
// so restore/clone keep them. Keyed by ino, which is stable while the node
// exists; the entry is removed when the node is deleted.
#[derive(Clone, Copy)]
struct Meta {
    ino: u32, // 0 = empty slot
    uid: u32,
    gid: u32,
    /// xattr blob handle + 1; 0 = no xattrs. The blob is a FileData entry,
    /// so payloads use the normal data path and the checkpoint format keeps
    /// its 40-byte record.
    xattr_h: u32,
    atime: u64,
    mtime: u64,
    ctime: u64,
}

const _: () = assert!(core::mem::size_of::<Meta>() == 40);

type MetaVec = chunked::ChunkedVec<KernelSource, Meta, 2, 64>;

const META_EMPTY: Meta = Meta {
    ino: 0,
    uid: 0,
    gid: 0,
    xattr_h: 0,
    atime: 0,
    mtime: 0,
    ctime: 0,
};

// ---------------- per-mount contexts ----------------

/// One mount's engine state. The fields used to be module globals; they are
/// grouped here so several mounts can run at once. Accessors below take a
/// field's address from the static array directly, so two fields can be
/// borrowed at once without ever forming a `&mut Ctx` (which would alias
/// under the Rust memory model when clones share the image).
struct Ctx {
    files: FileVec,
    file_free: FileFree,
    arena: SharedExtents,
    meta: MetaVec,
    meta_live: u32,
    ns: Ns,
    data_next: u64,
    // Zero limit denotes a growable backing. Pending bytes have no offset.
    raw_limit: u64,
    raw_pending: u64,
    clone: bool,
}

static mut CTX: [MaybeUninit<Ctx>; MAX_CTX] = [const { MaybeUninit::uninit() }; MAX_CTX];
static mut CTX_USED: [bool; MAX_CTX] = [false; MAX_CTX];

fn ctx_base(id: u32) -> Option<*mut Ctx> {
    let i = id as usize;
    if i >= MAX_CTX {
        return None;
    }
    unsafe {
        if !CTX_USED[i] {
            return None;
        }
        Some((core::ptr::addr_of_mut!(CTX) as *mut Ctx).add(i))
    }
}

macro_rules! ctx_field {
    ($id:expr, $f:ident) => {{
        match ctx_base($id) {
            // Safety: the caller is in an unsafe block; the slot is
            // initialized and this field pointer is derived from the static
            // array, not from a `&mut Ctx`.
            Some(c) => Some(core::ptr::addr_of_mut!((*c).$f)),
            None => None,
        }
    }};
}

/// Serializes engine/store calls for one mount context. The kernel can enter
/// the VFS concurrently; each mount has its own lock, and the only shared
/// state left is the atomic chunk budget and the locked base image lifetime.
struct Guard(u32);

impl Guard {
    fn new(ctx: u32) -> Self {
        unsafe { kfs_lock(ctx) };
        Guard(ctx)
    }
}

impl Drop for Guard {
    fn drop(&mut self) {
        unsafe { kfs_unlock(self.0) };
    }
}

fn files_of(id: u32) -> Option<&'static mut FileVec> {
    // Safety: callers hold the engine lock, so the field is uniquely
    // borrowed for the duration of this call.
    unsafe { ctx_field!(id, files).map(|p| &mut *p) }
}

fn file_free_of(id: u32) -> Option<&'static mut FileFree> {
    unsafe { ctx_field!(id, file_free).map(|p| &mut *p) }
}

fn arena_of(id: u32) -> Option<&'static mut SharedExtents> {
    unsafe { ctx_field!(id, arena).map(|p| &mut *p) }
}

fn meta_of(id: u32) -> Option<&'static mut MetaVec> {
    // Safety: callers hold the engine lock, so the field is uniquely borrowed.
    unsafe { ctx_field!(id, meta).map(|p| &mut *p) }
}

fn meta_live_of(id: u32) -> Option<&'static mut u32> {
    // Safety: see meta_of; a different field, so no aliasing with it.
    unsafe { ctx_field!(id, meta_live).map(|p| &mut *p) }
}

fn arena_ref_of(id: u32) -> Option<&'static SharedExtents> {
    unsafe { ctx_field!(id, arena).map(|p| &*p) }
}

fn ns_of(id: u32) -> Option<&'static mut Ns> {
    unsafe { ctx_field!(id, ns).map(|p| &mut *p) }
}

/// Pack partial-page runs below 64 KiB at 8-byte granularity. Preserve
/// page alignment for whole pages and long runs (direct mmap), and for
/// reclaimable runs when last-unlink hole punching is enabled. Unaligned
/// mappings already use the VFS folio path; no new on-disk state.
fn dense_alloc(id: u32, len: u64, credit: &mut u64) -> Option<u64> {
    let len = len.checked_add(7)? & !7;
    let clone = clone_of(id);
    let align = PAGE_SIZE as u64;
    unsafe {
        let p = ctx_field!(id, data_next)?;
        let mut off = *p;
        let limit = *ctx_field!(id, raw_limit)?;
        if limit == 0 && len >= align && (len >= 64 * 1024 || len & (align - 1) == 0 || kfs_punch_enabled()) {
            off = off.checked_add(align - 1)? & !(align - 1);
        }
        let end = off.checked_add(len)?;
        if !clone && end >= BASE_LIMIT {
            return None;
        }
        if limit != 0 {
            let pending = ctx_field!(id, raw_pending)?;
            let used = len.min(*credit);
            if end.checked_add((*pending).checked_sub(used)?)? > limit {
                return None;
            }
            *pending -= used;
            *credit -= used;
        }
        *p = end;
        Some(if clone { BASE_LIMIT + off } else { off })
    }
}

/// Reserve one page-aligned virtual span for a pre-sized regular file. The
/// backing file is sparse, so no data blocks are allocated for unwritten
/// bytes; only the logical data-offset span is reserved. Returns None on a
/// clone (COW data must stay private) or when the span would cross the base
/// limit (the caller then falls back to ordinary extent allocation).
fn direct_reserve(id: u32, size: u64) -> Option<u64> {
    if clone_of(id) || size == 0 {
        return None;
    }
    let page = PAGE_SIZE as u64;
    let len = size.checked_add(page - 1)? & !(page - 1);
    unsafe {
        let p = ctx_field!(id, data_next)?;
        let off = (*p).checked_add(page - 1)? & !(page - 1);
        let end = off.checked_add(len)?;
        if end >= BASE_LIMIT {
            return None;
        }
        *p = end;
        Some(off)
    }
}

/// Map an uncovered file range directly onto a sparse reserved backing span.
/// Logical offsets inside the span are computed as `base + (foff - start)`;
/// unwritten holes stay sparse backing holes (zero reads, no disk blocks).
/// The span is capped at the next existing extent, and grows geometrically
/// from 4 KiB (up to 16 MiB) using the file's current mapped length. Returns
/// `(doff, covered_len)` for the current write; None means use the normal
/// extent allocator (clone, base-limit fallback, or no room).
fn direct_write_prepare(ctx: u32, h: u32, off: u64, end: u64) -> Option<(u64, u64)> {
    if clone_of(ctx) || off >= end {
        return None;
    }
    let files = files_of(ctx)?;
    let fd = files.get_mut(h as usize)?;
    let page = PAGE_SIZE as u64;
    let map_len = fd.map.len();
    if map_len == 0 {
        // A one-shot small write already stays a single extent and dense
        // packing must not spend a whole page on tiny files.
        return None;
    }
    let mut total = 0u64;
    if map_len <= 64 {
        for e in fd.map.extents_ctx(&ctx) {
            total = total.saturating_add(e.len);
        }
        if total < page {
            return None;
        }
    } else {
        total = u64::MAX;
    }
    let dist;
    {
        let mut segs = fd.map.segments_ctx(off, u64::MAX, &ctx);
        let seg = segs.next()?;
        if seg.doff.is_some() || seg.foff != off || seg.len == 0 {
            return None;
        }
        dist = seg.len;
    }
    let aligned = off & !(page - 1);
    let start = if aligned < off {
        let gap = off - aligned;
        let mut it = fd.map.segments_ctx(aligned, gap, &ctx);
        let safe = match it.next() {
            Some(s) => s.doff.is_none() && s.foff == aligned && s.len == gap,
            None => false,
        };
        if safe {
            aligned
        } else {
            off
        }
    } else {
        off
    };
    let next_exists = dist < u64::MAX - off;
    let mut growth = page;
    let cap = 16 * 1024 * 1024u64;
    while growth <= total && growth < cap {
        growth <<= 1;
    }
    let needed = end - off;
    let mut target = core::cmp::max(needed, growth);
    if next_exists {
        target = core::cmp::min(target, dist);
    }
    if target == 0 {
        return None;
    }
    let rounded = target.checked_add(page - 1)? & !(page - 1);
    if !next_exists || rounded <= dist {
        target = rounded;
    }
    let l = core::cmp::min(target, needed);
    if l == 0 {
        return None;
    }
    let region_end = off.checked_add(target)?;
    let region_len = region_end.checked_sub(start)?;
    let base = direct_reserve(ctx, region_len)?;
    if fd.map.insert_ctx(start, base, region_len, &ctx).is_err() {
        return None;
    }
    let doff = base.checked_add(off - start)?;
    Some((doff, l))
}

fn clone_of(id: u32) -> bool {
    unsafe { ctx_field!(id, clone).is_some_and(|p| *p) }
}

// ---------------- namespace ----------------

// Chunk budgets are compile-time caps: exceeding one is an explicit
// allocation error, never a silent stop. The C shim's atomic counter is the
// hard ceiling shared by every store (TMPDSKFS_CHUNKS_MAX).
//
// They are small on purpose: the chunk tables are inline arrays, and this
// value is built on the kernel stack (16 KiB on x86_64). The probe needs
// single-digit nodes; large-scale namespace runs use the userspace harness.
// Growing past this needs in-place construction, not bigger constants.
const NS_INLINE: usize = 2;
// Node slots are the largest need (one node per file).
const NS_NODE_INDEX: usize = 48;
const NS_NAME_INDEX: usize = 32;
// A 1M-entry directory reaches a 2^21-slot table and keeps the old 2^20-slot
// table alive while rehashing. 32 index chunks cap the table arena at 2^22
// slots, which the buddy's growth policy can overshoot; 64 leaves headroom
// without reserving chunks until they are used.
const NS_TABLE_INDEX: usize = 64;

type Ns = namespace_kernel::KernelNamespace<
    KernelSource,
    NS_INLINE,
    NS_NODE_INDEX,
    NS_INLINE,
    NS_TABLE_INDEX,
    NS_INLINE,
    NS_NAME_INDEX,
>;

fn errno(e: Error) -> i64 {
    match e {
        Error::NoMem => -12,
        Error::Overflow => -75,
        Error::Invalid => -22,
        Error::NotFound => -2,
        Error::Exists => -17,
        Error::NotDir => -20,
        Error::IsDir => -21,
        Error::NotEmpty => -39,
    }
}

fn kind_code(k: namespace::Kind) -> u32 {
    match k {
        namespace::Kind::Dir => 0,
        namespace::Kind::File => 1,
        namespace::Kind::Symlink => 2,
    }
}

/// Borrow a dentry name for the duration of the call. The VFS owns it.
unsafe fn name_at<'a>(p: *const u8, len: usize) -> &'a [u8] {
    if p.is_null() || len == 0 || len > namespace::MAX_NAME {
        return &[];
    }
    core::slice::from_raw_parts(p, len)
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_root(_ctx: u32) -> u64 {
    namespace::ROOT
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_lookup(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
) -> u64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return 0 };
    match ns.lookup(parent, unsafe { name_at(name, len) }) {
        Ok(Some(ino)) => ino,
        _ => 0,
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_create(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    dir: bool,
    mode: u32,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let name = unsafe { name_at(name, len) };
    let ino = match if dir {
        ns.mkdir(parent, name)
    } else {
        ns.create(parent, name, namespace::Kind::File)
    } {
        Ok(ino) => ino,
        Err(e) => return errno(e),
    };
    if mode != 0 {
        if let Err(e) = ns.set_mode(ino, (mode & 0o7777) as u16) {
            let _ = ns.unlink(parent, name);
            return errno(e);
        }
    }
    ino as i64
}

/// Look up a name, fetch inode metadata and mark the node open in one lock.
/// Returns 0 when the name does not exist, negative errno on error, or ino.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_lookup_iget(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    kind: *mut u32,
    nlink: *mut u32,
    size: *mut u64,
    mode: *mut u32,
    aux: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let name = unsafe { name_at(name, len) };
    let ino = match ns.lookup(parent, name) {
        Ok(Some(ino)) => ino,
        Ok(None) => return 0,
        Err(e) => return errno(e),
    };
    let Some(st) = ns.stat(ino) else { return -2 };
    let auxv = match ns.aux(ino) {
        Ok(v) => v,
        Err(e) => return errno(e),
    };
    if let Err(e) = ns.open(ino) {
        return errno(e);
    }
    unsafe {
        if let Some(v) = kind.as_mut() {
            *v = kind_code(st.kind);
        }
        if let Some(v) = nlink.as_mut() {
            *v = st.nlink;
        }
        if let Some(v) = size.as_mut() {
            *v = st.size;
        }
        if let Some(v) = mode.as_mut() {
            *v = st.mode as u32;
        }
        if let Some(v) = aux.as_mut() {
            *v = auxv;
        }
    }
    ino as i64
}

/// Fetch inode metadata and mark the namespace node open in one lock. The VFS
/// calls this only when it creates a new inode object for a namespace node.
/// Look up a regular file and open it, or create it when absent, under one
/// per-mount lock. Sets *created to 1 when a new file and data handle were
/// created. Returns 0 when absent and create is false, negative errno on
/// error, or the inode number.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_lookup_or_create_file(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    mode: u32,
    create: bool,
    created: *mut u8,
    kind: *mut u32,
    nlink: *mut u32,
    size: *mut u64,
    fmode: *mut u32,
    aux: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    if created.is_null() {
        return -22;
    }
    let Some(ns) = ns_of(ctx) else { return -5 };
    let name = unsafe { name_at(name, len) };
    let mut made = 0u8;
    let (ino, k, nl, sz, md, ax) = match ns.lookup(parent, name) {
        Ok(Some(ino)) => {
            let Some(st) = ns.stat(ino) else { return -2 };
            let auxv = match ns.aux(ino) {
                Ok(v) => v,
                Err(e) => return errno(e),
            };
            if let Err(e) = ns.open(ino) {
                return errno(e);
            }
            (ino, kind_code(st.kind), st.nlink, st.size, st.mode as u32, auxv)
        }
        Ok(None) => {
            if !create {
                return 0;
            }
            let ino = match ns.create(parent, name, namespace::Kind::File) {
                Ok(ino) => ino,
                Err(e) => return errno(e),
            };
            let Some(h) = alloc_file_data(ctx) else {
                let _ = ns.unlink(parent, name);
                return -12;
            };
            if ns.set_created_meta(ino, (mode & 0o7777) as u16, h as u64 + 1, true).is_err() {
                if let Some(ff) = file_free_of(ctx) {
                    let _ = ff.push(h);
                }
                let _ = ns.unlink(parent, name);
                return -5;
            }
            made = 1;
            (ino, kind_code(namespace::Kind::File), 1u32, 0u64, mode & 0o7777, h as u64 + 1)
        }
        Err(e) => return errno(e),
    };
    unsafe {
        *created = made;
        if let Some(v) = kind.as_mut() {
            *v = k;
        }
        if let Some(v) = nlink.as_mut() {
            *v = nl;
        }
        if let Some(v) = size.as_mut() {
            *v = sz;
        }
        if let Some(v) = fmode.as_mut() {
            *v = md;
        }
        if let Some(v) = aux.as_mut() {
            *v = ax;
        }
    }
    ino as i64
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_iget(
    ctx: u32,
    ino: u64,
    kind: *mut u32,
    nlink: *mut u32,
    size: *mut u64,
    mode: *mut u32,
    aux: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let Some(st) = ns.stat(ino) else { return -2 };
    let auxv = match ns.aux(ino) {
        Ok(v) => v,
        Err(e) => return errno(e),
    };
    if let Err(e) = ns.open(ino) {
        return errno(e);
    }
    unsafe {
        if let Some(v) = kind.as_mut() {
            *v = kind_code(st.kind);
        }
        if let Some(v) = nlink.as_mut() {
            *v = st.nlink;
        }
        if let Some(v) = size.as_mut() {
            *v = st.size;
        }
        if let Some(v) = mode.as_mut() {
            *v = st.mode as u32;
        }
        if let Some(v) = aux.as_mut() {
            *v = auxv;
        }
    }
    0
}

/// Reuse a file-table slot if one was freed, otherwise append. The slot is
/// always reset to a fresh empty extent map before being handed out.
fn alloc_file_data(ctx: u32) -> Option<u32> {
    let files = files_of(ctx)?;
    let file_free = file_free_of(ctx)?;
    let n = file_free.len();
    let reused = if n > 0 { file_free.remove_at(n - 1) } else { None };
    match reused {
        Some(h) => {
            *files.get_mut(h as usize)? = FileData::new();
            Some(h)
        }
        None => {
            let h = files.len();
            files.push(FileData::new()).ok()?;
            u32::try_from(h).ok()
        }
    }
}

/// Create a regular file and its data handle, set mode/aux, and mark the
/// namespace inode open in one per-mount lock acquisition. Returns the inode
/// number and writes aux = handle + 1 to `out_aux`; on failure no namespace or
/// file-table entry is left behind.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_create_file(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    mode: u32,
    out_aux: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    if out_aux.is_null() {
        return -22;
    }
    let Some(ns) = ns_of(ctx) else { return -5 };
    let name = unsafe { name_at(name, len) };
    let ino = match ns.create(parent, name, namespace::Kind::File) {
        Ok(i) => i,
        Err(e) => return errno(e),
    };
    let Some(h) = alloc_file_data(ctx) else {
        let _ = ns.unlink(parent, name);
        return -12;
    };
    if ns.set_created_meta(ino, (mode & 0o7777) as u16, h as u64 + 1, true).is_err() {
        if let Some(ff) = file_free_of(ctx) {
            let _ = ff.push(h);
        }
        let _ = ns.unlink(parent, name);
        return -5;
    }
    unsafe { *out_aux = h as u64 + 1 };
    ino as i64
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_unlink(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    dir: bool,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let name = unsafe { name_at(name, len) };
    let r = if dir {
        ns.rmdir(parent, name)
    } else {
        ns.unlink(parent, name)
    };
    match r {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_rename(
    ctx: u32,
    old_parent: u64,
    old_name: *const u8,
    old_len: usize,
    new_parent: u64,
    new_name: *const u8,
    new_len: usize,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let old = unsafe { name_at(old_name, old_len) };
    let new = unsafe { name_at(new_name, new_len) };
    match ns.rename(old_parent, old, new_parent, new) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_set_mode(ctx: u32, ino: u64, mode: u32) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.set_mode(ino, (mode & 0o7777) as u16) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_link(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
    ino: u64,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.link(ino, parent, unsafe { name_at(name, len) }) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_symlink(
    ctx: u32,
    parent: u64,
    name: *const u8,
    len: usize,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.create(parent, unsafe { name_at(name, len) }, namespace::Kind::Symlink) {
        Ok(ino) => ino as i64,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_set_size(ctx: u32, ino: u64, size: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.set_size(ino, size) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_close(ctx: u32, ino: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.close(ino) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_set_aux(ctx: u32, ino: u64, aux: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.set_aux(ino, aux) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

pub type EmitFn =
    extern "C" fn(*mut core::ffi::c_void, u64, u64, u32, *const u8, usize) -> bool;

#[no_mangle]
pub extern "C" fn tmpdskfs_ns_readdir(
    ctx: u32,
    ino: u64,
    start: u64,
    emit_ctx: *mut core::ffi::c_void,
    emit: EmitFn,
) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    let nsr: &Ns = ns;
    let mut buf = [0u8; 255];
    let r = nsr.readdir_ranges_from(ino, start as usize, |slot, child, kind, c| {
        if let Some(s) = c.inline_name() {
            return emit(
                emit_ctx,
                slot as u64,
                child,
                kind_code(kind),
                s.as_ptr(),
                s.len(),
            );
        }
        let Some(range) = c.arena_range() else { return false };
        if let Some(s) = nsr.name_slice(range) {
            return emit(
                emit_ctx,
                slot as u64,
                child,
                kind_code(kind),
                s.as_ptr(),
                s.len(),
            );
        }
        if !nsr.name(range, &mut buf[..range.len as usize]) {
            return false;
        }
        emit(
            emit_ctx,
            slot as u64,
            child,
            kind_code(kind),
            buf.as_ptr(),
            range.len as usize,
        )
    });
    match r {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

// ---------------- context lifecycle ----------------

/// Create the engine state for context `id`.
#[no_mangle]
pub extern "C" fn tmpdskfs_ctx_create(id: u32, clone: bool, raw_limit: u64) -> bool {
    let _g = Guard::new(id);
    if ctx_base(id).is_some() {
        return false;
    }
    let src = KernelSource;
    let Ok(ns) = Ns::new(src) else { return false };
    let files = FileVec::new(src);
    let file_free = FileFree::new(src);
    let arena = SharedExtents::new(src);
    let meta = MetaVec::new(src);
    unsafe {
        let c = (core::ptr::addr_of_mut!(CTX) as *mut Ctx).add(id as usize);
        // Write fields in place: a full Ctx temporary would be a large
        // kernel-stack object, and each field is independent.
        core::ptr::addr_of_mut!((*c).files).write(files);
        core::ptr::addr_of_mut!((*c).file_free).write(file_free);
        core::ptr::addr_of_mut!((*c).arena).write(arena);
        core::ptr::addr_of_mut!((*c).meta).write(meta);
        core::ptr::addr_of_mut!((*c).meta_live).write(0);
        core::ptr::addr_of_mut!((*c).ns).write(ns);
        core::ptr::addr_of_mut!((*c).data_next).write(0);
        core::ptr::addr_of_mut!((*c).raw_limit).write(raw_limit);
        core::ptr::addr_of_mut!((*c).raw_pending).write(0);
        core::ptr::addr_of_mut!((*c).clone).write(clone);
        CTX_USED[id as usize] = true;
    }
    true
}

/// Bytes of one context and the fixed table size, for the mount-time report.
#[no_mangle]
pub extern "C" fn tmpdskfs_ctx_size() -> u64 {
    core::mem::size_of::<Ctx>() as u64
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ctx_max() -> u64 {
    MAX_CTX as u64
}

#[no_mangle]
pub extern "C" fn tmpdskfs_ctx_live() -> u32 {
    let mut n = 0u32;
    let mut i = 0usize;
    while i < MAX_CTX {
        if unsafe { CTX_USED[i] } {
            n += 1;
        }
        i += 1;
    }
    n
}

/// Drop one context and everything it owns: namespace stores, file extents
/// and the extent arena. Private chunks are returned to the kernel;
/// chunks still shared with the base image are skipped by
/// `ChunkedVec`'s drop.
#[no_mangle]
pub extern "C" fn tmpdskfs_ctx_destroy(id: u32) {
    let _g = Guard::new(id);
    let i = id as usize;
    if i < MAX_CTX {
        unsafe {
            if CTX_USED[i] {
                CTX_USED[i] = false;
                let c = (core::ptr::addr_of_mut!(CTX) as *mut Ctx).add(i);
                core::ptr::drop_in_place(c);
            }
        }
    }
}

/// Evaluation-only extent-count histogram (queried through the
/// tmpdskfs_file_hist module parameter while the mount is idle). Counts
/// non-empty files by number of extents; no hot-path cost.
#[no_mangle]
pub extern "C" fn tmpdskfs_file_hist(ctx: u32, counts: *mut u64, n: u32) -> i64 {
    let _g = Guard::new(ctx);
    if counts.is_null() || n == 0 {
        return -22;
    }
    let Some(files) = files_of(ctx) else { return -5 };
    let nb = n as usize;
    let mut total = 0i64;
    for i in 0..files.len() {
        let Some(fd) = files.get(i) else { continue };
        let e = fd.map.len();
        if e == 0 {
            continue;
        }
        let b = core::cmp::min(e, nb - 1);
        unsafe {
            let p = counts.add(b);
            *p = *p + 1;
        }
        total += 1;
    }
    total
}

/// Backing-file data ranges of one file for range-scoped fsync.
/// Returns up to `max` extents starting after `skip`. Each call is
/// stateless: the caller advances `skip` when `more` is set, so a
/// fragmented file never forces a flush of another file packed between
/// its extents. Clone base extents are skipped because they are read-only.
#[no_mangle]
pub extern "C" fn tmpdskfs_file_fsync_ranges(
    ctx: u32,
    h: u32,
    skip: u32,
    max: u32,
    out_off: *mut u64,
    out_len: *mut u64,
    out_count: *mut u32,
    out_more: *mut u8,
) -> i64 {
    let _g = Guard::new(ctx);
    if out_off.is_null()
        || out_len.is_null()
        || out_count.is_null()
        || out_more.is_null()
        || max == 0
    {
        return -22;
    }
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get(h as usize) else { return -5 };
    let clone = clone_of(ctx);
    let mut seen = 0u32;
    let mut n = 0u32;
    let mut more = 0u8;
    for e in fd.map.extents_ctx(&ctx) {
        if e.len == 0 || (clone && e.doff < BASE_LIMIT) {
            continue;
        }
        if seen < skip {
            seen += 1;
            continue;
        }
        if n >= max {
            more = 1;
            break;
        }
        unsafe {
            out_off.add(n as usize).write(e.doff);
            out_len.add(n as usize).write(e.len);
        }
        n += 1;
        seen += 1;
    }
    unsafe {
        *out_count = n;
        *out_more = more;
    }
    0
}

// ---------------- checkpoint image ----------------

const CK_MAGIC: u64 = 0x3147_4d49_5346_5252; // "RRFSIMG1"
const CK_VERSION: u64 = 1;
const CK_NSEC: usize = 6;
const CK_HDR: usize = 32;
const CK_SEC: usize = 24;
const CK_PAYLOAD: usize = CK_HDR + CK_NSEC * CK_SEC;
const CK_SCALARS: u64 = 1;
const CK_FILES: u64 = 2;
const CK_FILE_FREE: u64 = 3;
const CK_ARENA: u64 = 4;
const CK_NAMESPACE: u64 = 5;
const CK_META: u64 = 6;

fn put64(dst: &mut [u8], off: usize, v: u64) {
    debug_assert!(off + 8 <= dst.len());
    // Safety: callers bound the destination; the kernel build has no panic
    // handlers, so this is a raw store rather than a checked slice.
    unsafe {
        core::ptr::write_unaligned(dst.as_mut_ptr().add(off) as *mut u64, v.to_le());
    }
}

fn get64(src: &[u8], off: usize) -> u64 {
    debug_assert!(off + 8 <= src.len());
    // Safety: callers bound the source; see put64.
    u64::from_le(unsafe { core::ptr::read_unaligned(src.as_ptr().add(off) as *const u64) })
}

/// Remaining bytes from off, or an empty slice (no panic path).
fn tail(dst: &mut [u8], off: usize) -> &mut [u8] {
    match dst.get_mut(off..) {
        Some(s) => s,
        None => &mut [],
    }
}

fn arena_image_len(a: &SharedExtents) -> usize {
    a.mem.image_len() + 8 * (MAX_EXTENT_ORDER as usize + 1) + 16
}

/// Serialize the engine state. With `dst == NULL` returns the required size;
/// otherwise writes the image and returns its length (negative on error).
#[no_mangle]
pub extern "C" fn tmpdskfs_checkpoint(ctx: u32, dst: *mut u8, cap: usize) -> isize {
    let _g = Guard::new(ctx);
    if clone_of(ctx) {
        return -1;
    }
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(ff) = file_free_of(ctx) else { return -5 };
    let Some(a) = arena_of(ctx) else { return -5 };
    let Some(ns) = ns_of(ctx) else { return -5 };
    let Some(meta) = meta_of(ctx) else { return -5 };
    let Some(meta_live) = meta_live_of(ctx) else {
        return -5;
    };

    let flen = files.image_len();
    let qlen = ff.image_len();
    let alen = arena_image_len(a);
    let nlen = ns.image_len();
    let mlen = meta.image_len();
    let need = CK_PAYLOAD + 16 + flen + qlen + alen + nlen + mlen;

    if dst.is_null() {
        return need as isize;
    }
    if cap < need {
        return -12;
    }
    let out = unsafe { core::slice::from_raw_parts_mut(dst, cap) };
    let mut off = CK_PAYLOAD;

    let data_next = unsafe {
        match ctx_field!(ctx, data_next) {
            Some(dn) => *dn,
            None => return -5,
        }
    };
    put64(out, off, *meta_live as u64);
    put64(out, off + 8, data_next);
    let scalars = off;
    off += 16;

    if files.image_write(tail(out, off)) != flen {
        return -11;
    }
    let foff = off;
    off += flen;

    if ff.image_write(tail(out, off)) != qlen {
        return -12;
    }
    let qoff = off;
    off += qlen;

    if a.mem.image_write(tail(out, off)) != a.mem.image_len() {
        return -13;
    }
    let mut p = off + a.mem.image_len();
    for v in a.free.iter() {
        put64(out, p, *v as u64);
        p += 8;
    }
    put64(out, p, a.bump as u64);
    put64(out, p + 8, a.live as u64);
    let aoff = off;
    off = p + 16;

    if ns.image_write(tail(out, off)) != nlen {
        return -14;
    }
    let noff = off;
    off += nlen;

    if meta.image_write(tail(out, off)) != mlen {
        return -15;
    }
    let moff = off;
    off += mlen;

    put64(out, 0, CK_MAGIC);
    put64(out, 8, CK_VERSION);
    put64(out, 16, off as u64);
    put64(out, 24, CK_NSEC as u64);
    let secs = [
        (CK_SCALARS, scalars, 16),
        (CK_FILES, foff, flen),
        (CK_FILE_FREE, qoff, qlen),
        (CK_ARENA, aoff, alen),
        (CK_NAMESPACE, noff, nlen),
        (CK_META, moff, mlen),
    ];
    for (i, (t, o, l)) in secs.iter().enumerate() {
        let b = CK_HDR + i * CK_SEC;
        put64(out, b, *t);
        put64(out, b + 8, *o as u64);
        put64(out, b + 16, *l as u64);
    }
    off as isize
}

/// Restore the engine state from an image that must outlive the mount.
/// Every store points into the shared image and copies on first change.
#[no_mangle]
pub extern "C" fn tmpdskfs_restore(ctx: u32, src: *const u8, len: usize) -> u32 {
    let _g = Guard::new(ctx);
    if src.is_null() || len < CK_PAYLOAD {
        return 1;
    }
    let clone = clone_of(ctx);
    let base = src as *mut u8;
    // Safety: [base, base + len) is the caller-owned image; each view is a
    // metadata range, disjoint from the chunk data ranges handed to stores.
    let meta = |off: usize, n: usize| -> &[u8] {
        unsafe { core::slice::from_raw_parts(base.add(off), n) }
    };

    let head = meta(0, CK_HDR);
    if get64(head, 0) != CK_MAGIC || get64(head, 8) != CK_VERSION {
        return 2;
    }
    let total = get64(head, 16) as usize;
    if get64(head, 24) as usize != CK_NSEC || total > len {
        return 3;
    }
    let tags = [
        CK_SCALARS,
        CK_FILES,
        CK_FILE_FREE,
        CK_ARENA,
        CK_NAMESPACE,
        CK_META,
    ];
    let mut sec = [(0usize, 0usize); CK_NSEC];
    let mut i = 0;
    while i < CK_NSEC {
        let e = meta(CK_HDR + i * CK_SEC, CK_SEC);
        let o = get64(e, 8) as usize;
        let l = get64(e, 16) as usize;
        if Some(&get64(e, 0)) != tags.get(i)
            || o < CK_PAYLOAD
            || o.checked_add(l).map_or(true, |x| x > total)
        {
            return 4;
        }
        match sec.get_mut(i) {
            Some(s) => *s = (o, l),
            None => return 14,
        }
        i += 1;
    }
    let one = |i: usize| sec.get(i).copied().unwrap_or((0, 0));

    let (so, sl) = one(0);
    if sl != 16 {
        return 5;
    }
    let scal = meta(so, 16);
    let meta_live = get64(scal, 0) as u32;
    let data_next = get64(scal, 8);

    // Arena tail: the slot image span comes from its own metadata.
    let (ao, al) = one(3);
    if al < 24 {
        return 6;
    }
    let Ok(amem) = ExtentVec::image_span_meta(meta(ao, 24)) else {
        return 7;
    };
    let tail = 8 * (MAX_EXTENT_ORDER as usize + 1) + 16;
    if amem + tail > al {
        return 8;
    }
    let at = meta(ao + amem, tail);
    let mut free = [0u32; MAX_EXTENT_ORDER as usize + 1];
    for (i, v) in free.iter_mut().enumerate() {
        *v = get64(at, i * 8) as u32;
    }
    let bump = get64(at, 8 * free.len()) as usize;
    let live = get64(at, 8 * free.len() + 8) as usize;

    let Some(files) = files_of(ctx) else { return 15 };
    let Some(ff) = file_free_of(ctx) else { return 15 };
    let Some(a) = arena_of(ctx) else { return 15 };
    let Some(ns) = ns_of(ctx) else { return 15 };
    let Some(meta_store) = meta_of(ctx) else {
        return 15;
    };

    if files.image_read(base, len, one(1).0).is_err() {
        return 9;
    }
    if ff.image_read(base, len, one(2).0).is_err() {
        return 10;
    }
    if a.mem.image_read(base, len, ao).is_err() {
        return 11;
    }
    if meta_store.image_read(base, len, one(5).0).is_err() {
        return 16;
    }
    // The namespace section is not at offset 0: shift the base to it.
    let (no, _nl) = one(4);
    match ns.image_read(unsafe { base.add(no) }, len.saturating_sub(no)) {
        Ok(_) => {}
        Err(_) => return 12,
    }
    if bump > a.mem.len() {
        return 13;
    }
    a.free = free;
    a.bump = bump;
    a.live = live;
    unsafe {
        match ctx_field!(ctx, data_next) {
            // A clone's writes start at its own private offset.
            Some(p) => *p = if clone { 0 } else { data_next },
            None => return 15,
        }
        match ctx_field!(ctx, meta_live) {
            Some(p) => *p = meta_live,
            None => return 15,
        }
    }
    0
}

// ---------------- file data path ----------------

#[no_mangle]
pub extern "C" fn tmpdskfs_new_file(ctx: u32) -> u32 {
    let _g = Guard::new(ctx);
    alloc_file_data(ctx).unwrap_or(u32::MAX)
}

fn release_file_data(ctx: u32, h: u32) {
    let Some(files) = files_of(ctx) else { return };
    let Some(fd) = files.get_mut(h as usize) else {
        return;
    };
    fd.map.store_mut().release(ctx);
    if let Some(f) = file_free_of(ctx) {
        let _ = f.push(h);
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_drop_file(ctx: u32, h: u32, size: u64) {
    let _ = size;
    let _g = Guard::new(ctx);
    release_file_data(ctx, h);
}

/// Release an inode on VFS eviction: optionally drop its file data handle and
/// close the namespace node under one lock.
#[no_mangle]
pub extern "C" fn tmpdskfs_release_inode(
    ctx: u32,
    h: u32,
    ino: u64,
    drop_data: bool,
) -> i64 {
    let _g = Guard::new(ctx);
    if drop_data && h != u32::MAX {
        release_file_data(ctx, h);
    }
    let Some(ns) = ns_of(ctx) else { return -5 };
    match ns.close(ino) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_truncate_file(ctx: u32, h: u32, ino: u64, size: u64) {
    let _g = Guard::new(ctx);
    if let Some(files) = files_of(ctx) {
        if let Some(fd) = files.get_mut(h as usize) {
            fd.map.truncate_ctx(size, &ctx);
        }
    }
    if let Some(ns) = ns_of(ctx) {
        let _ = ns.set_size(ino, size);
    }
}

/// Remove `[off, off + len)` from a file's extent map and return the private
/// backing ranges that became holes. Base-image extents of a clone are removed
/// from the clone's map but never returned: the shared image is read-only.
/// Fills up to `max` ranges; `more` asks the caller to punch them and call
/// again with the same range.
#[no_mangle]
pub extern "C" fn tmpdskfs_punch_file(
    ctx: u32,
    h: u32,
    off: u64,
    len: u64,
    out_off: *mut u64,
    out_len: *mut u64,
    max: u32,
    out_count: *mut u32,
    out_more: *mut u8,
) -> i64 {
    let _g = Guard::new(ctx);
    if out_off.is_null() || out_len.is_null() || out_count.is_null() || out_more.is_null() || max == 0
    {
        return -22;
    }
    let end = match off.checked_add(len) {
        Some(e) if len > 0 => e,
        _ => return -22,
    };
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get_mut(h as usize) else { return -5 };
    let clone = clone_of(ctx);
    let mut n = 0u32;
    let mut cut = off;
    let mut more = 0u8;
    for e in fd.map.extents_ctx(&ctx) {
        if e.foff >= end {
            break;
        }
        if e.end() <= off {
            continue;
        }
        let s = core::cmp::max(e.foff, off);
        let t = core::cmp::min(e.end(), end);
        if n >= max {
            more = 1;
            break;
        }
        // Only punch backing pages the hole covers completely: a partial
        // page still holds surviving data of this or a neighbouring file
        // (small extents are densely packed), and the backing punch would
        // zero it. The logical hole is removed either way.
        // Round inward in backing coordinates: packed files need not
        // start on a backing page boundary.
        let boff = (e.doff + (s - e.foff) + 4095) & !4095;
        let bend = (e.doff + (t - e.foff)) & !4095;
        if boff < bend && (!clone || e.doff >= BASE_LIMIT) {
            unsafe {
                out_off.add(n as usize).write(boff);
                out_len.add(n as usize).write(bend - boff);
            }
            n += 1;
        }
        cut = t;
    }
    if let Err(e) = fd.map.punch_ctx(off, if more == 1 { cut } else { end }, &ctx) {
        return errno(e);
    }
    unsafe {
        *out_count = n;
        *out_more = more;
    }
    0
}

// ---------------- cold metadata table ----------------

fn meta_hash(ino: u32) -> usize {
    ino.wrapping_mul(0x9E37_79B1) as usize
}

fn meta_find(t: &MetaVec, ino: u32) -> Option<usize> {
    let n = t.len();
    if n == 0 {
        return None;
    }
    let mask = n - 1;
    let mut i = meta_hash(ino) & mask;
    for _ in 0..n {
        let m = t.get(i)?;
        if m.ino == ino {
            return Some(i);
        }
        if m.ino == 0 {
            return None;
        }
        i = (i + 1) & mask;
    }
    None
}

fn meta_grow(t: &mut MetaVec) -> Result<()> {
    let old = t.len();
    let new = old * 2;
    for _ in old..new {
        t.push(META_EMPTY)?;
    }
    let mask = new - 1;
    for i in 0..old {
        let m = match t.get(i) {
            Some(m) if m.ino != 0 => *m,
            _ => continue,
        };
        if let Some(s) = t.get_mut(i) {
            *s = META_EMPTY;
        }
        let mut j = meta_hash(m.ino) & mask;
        loop {
            let cur = match t.get(j) {
                Some(s) => *s,
                None => return Err(Error::NoMem),
            };
            if cur.ino == 0 {
                if let Some(s) = t.get_mut(j) {
                    *s = m;
                }
                break;
            }
            j = (j + 1) & mask;
        }
    }
    Ok(())
}

fn meta_insert(t: &mut MetaVec, live: &mut u32, m: Meta) -> Result<()> {
    if let Some(i) = meta_find(t, m.ino) {
        if let Some(s) = t.get_mut(i) {
            *s = m;
        }
        return Ok(());
    }
    if t.len() == 0 {
        for _ in 0..8 {
            t.push(META_EMPTY)?;
        }
    } else if (*live as usize + 1) * 4 > t.len() * 3 {
        meta_grow(t)?;
    }
    let n = t.len();
    let mask = n - 1;
    let mut i = meta_hash(m.ino) & mask;
    for _ in 0..n {
        let cur = match t.get(i) {
            Some(s) => *s,
            None => return Err(Error::NoMem),
        };
        if cur.ino == 0 {
            if let Some(s) = t.get_mut(i) {
                *s = m;
            }
            *live += 1;
            return Ok(());
        }
        i = (i + 1) & mask;
    }
    Err(Error::NoMem)
}

fn meta_remove(t: &mut MetaVec, live: &mut u32, ino: u32) {
    let Some(i) = meta_find(t, ino) else { return };
    let mask = t.len() - 1;
    let mut hole = i;
    let mut j = i;
    loop {
        j = (j + 1) & mask;
        let Some(m) = t.get(j).copied() else { break };
        if m.ino == 0 {
            break;
        }
        let home = meta_hash(m.ino) & mask;
        // Moving m to `hole` must not break its probe chain.
        let stays = if hole <= j {
            hole < home && home <= j
        } else {
            hole < home || home <= j
        };
        if stays {
            continue;
        }
        if let Some(s) = t.get_mut(hole) {
            *s = m;
        }
        hole = j;
    }
    if let Some(s) = t.get_mut(hole) {
        *s = META_EMPTY;
    }
    *live = live.saturating_sub(1);
}

/// Read the saved VFS attributes of `ino`. Returns -ENOENT when the inode has
/// never been evicted (or its entry was dropped).
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_meta_get(
    ctx: u32,
    ino: u64,
    uid: *mut u32,
    gid: *mut u32,
    atime: *mut u64,
    mtime: *mut u64,
    ctime: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    if uid.is_null() || gid.is_null() || atime.is_null() || mtime.is_null() || ctime.is_null() {
        return -22;
    }
    let Ok(ino) = u32::try_from(ino) else { return -2 };
    let Some(t) = meta_of(ctx) else { return -5 };
    match meta_find(t, ino).and_then(|i| t.get(i)) {
        Some(m) => {
            unsafe {
                *uid = m.uid;
                *gid = m.gid;
                *atime = m.atime;
                *mtime = m.mtime;
                *ctime = m.ctime;
            }
            0
        }
        None => -2,
    }
}

/// Save the VFS attributes of `ino` before its inode is evicted.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_meta_set(
    ctx: u32,
    ino: u64,
    uid: u32,
    gid: u32,
    atime: u64,
    mtime: u64,
    ctime: u64,
) -> i64 {
    let _g = Guard::new(ctx);
    let Ok(ino) = u32::try_from(ino) else { return -75 };
    let Some(t) = meta_of(ctx) else { return -5 };
    let Some(live) = meta_live_of(ctx) else { return -5 };
    // The xattr handle belongs to the inode, not to this snapshot of VFS
    // attributes: eviction must not drop it.
    let xattr_h = meta_find(t, ino)
        .and_then(|i| t.get(i))
        .map(|m| m.xattr_h)
        .unwrap_or(0);
    let m = Meta {
        ino,
        uid,
        gid,
        xattr_h,
        atime,
        mtime,
        ctime,
    };
    match meta_insert(t, live, m) {
        Ok(()) => 0,
        Err(e) => errno(e),
    }
}

/// Read the xattr blob handle (+1, 0 = none) saved for `ino`.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_xattr_get(ctx: u32, ino: u64, out_h: *mut u32) -> i64 {
    let _g = Guard::new(ctx);
    if out_h.is_null() {
        return -22;
    }
    let Ok(ino) = u32::try_from(ino) else { return -2 };
    let Some(t) = meta_of(ctx) else { return -5 };
    let h = meta_find(t, ino)
        .and_then(|i| t.get(i))
        .map(|m| m.xattr_h)
        .unwrap_or(0);
    unsafe { *out_h = h };
    0
}

/// Set (or clear, with 0) the xattr blob handle of `ino`. The caller keeps
/// the old payload alive: a concurrent get may still be reading it.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_xattr_set(ctx: u32, ino: u64, h: u32) -> i64 {
    let _g = Guard::new(ctx);
    let Ok(ino) = u32::try_from(ino) else { return -2 };
    let Some(t) = meta_of(ctx) else { return -5 };
    let Some(i) = meta_find(t, ino) else { return -2 };
    match t.get_mut(i) {
        Some(m) => {
            m.xattr_h = h;
            0
        }
        None => -5,
    }
}

/// Drop the saved attributes of a deleted inode so a reused ino starts fresh.
#[no_mangle]
pub extern "C" fn tmpdskfs_ns_meta_del(ctx: u32, ino: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Ok(ino) = u32::try_from(ino) else { return 0 };
    let Some(t) = meta_of(ctx) else { return -5 };
    let Some(live) = meta_live_of(ctx) else { return -5 };
    meta_remove(t, live, ino);
    0
}

// ---------------- direct data-path range APIs ----------------
//
// The VFS bridge uses these to process a contiguous file range in one call:
// the per-mount lock is taken only to snapshot allocations/mappings; the
// actual backing I/O runs without the lock and without a 4 KiB bounce buffer.

fn reusable_extent(ctx: u32, h: u32, off: u64) -> Option<(u64, u64)> {
    let files = files_of(ctx)?;
    let fd = files.get(h as usize)?;
    let (d, avail) = fd.map.lookup_ctx(off, &ctx)?;
    if !clone_of(ctx) || d >= BASE_LIMIT {
        Some((d, avail))
    } else {
        None
    }
}

fn next_reusable_start(ctx: u32, h: u32, off: u64, end: u64) -> u64 {
    let Some(files) = files_of(ctx) else { return end };
    let Some(fd) = files.get(h as usize) else { return end };
    let clone = clone_of(ctx);
    for seg in fd.map.segments_ctx(off, end - off, &ctx) {
        if let Some(d) = seg.doff {
            if !clone || d >= BASE_LIMIT {
                return seg.foff;
            }
        }
    }
    end
}

/// Resolve the contiguous mapped run at a page-aligned file position for
/// direct mmap. Returns backing data offset and available contiguous bytes.
/// -ENOENT when not covered/aligned.
#[no_mangle]
pub extern "C" fn tmpdskfs_extent_run(
    ctx: u32,
    h: u32,
    pos: u64,
    out_off: *mut u64,
    out_len: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    if out_off.is_null() || out_len.is_null() {
        return -22;
    }
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get(h as usize) else { return -5 };
    if pos & 4095 != 0 {
        return -2;
    }
    if let Some((d, avail)) = fd.map.lookup_ctx(pos, &ctx) {
        if d & 4095 == 0 && avail >= 4096 {
            unsafe {
                *out_off = d;
                *out_len = avail;
            }
            return 0;
        }
    }
    -2
}

#[no_mangle]
pub extern "C" fn tmpdskfs_read_segments(
    ctx: u32,
    h: u32,
    pos: u64,
    len: u64,
    doffs: *mut u64,
    lens: *mut u64,
    max: u32,
    count: *mut u32,
) -> i64 {
    let _g = Guard::new(ctx);
    unsafe { kfs_stat_extent() };
    if doffs.is_null() || lens.is_null() || count.is_null() || max == 0 {
        return -22;
    }
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get(h as usize) else { return -5 };
    let mut i = 0u32;
    let mut total = 0u64;
    for seg in fd.map.segments_ctx(pos, len, &ctx) {
        if i >= max {
            break;
        }
        unsafe {
            doffs
                .add(i as usize)
                .write(seg.doff.unwrap_or(u64::MAX));
            lens.add(i as usize).write(seg.len);
        }
        i += 1;
        total += seg.len;
    }
    unsafe { *count = i };
    total as i64
}

// Charge only the holes writeback will fill, including dense packing padding.
// The folio lock serializes changes to this particular reservation. The same
// context lock protects the sum, allocation cursor and direct writes.
#[no_mangle]
pub extern "C" fn tmpdskfs_raw_charge(ctx: u32, h: u32, pos: u64, len: u64, old: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get(h as usize) else { return -5 };
    let mut need = 0;
    for s in fd.map.segments_ctx(pos, len, &ctx) {
        if s.doff.is_none() {
            need += (s.len + 7) & !7;
        }
    }
    if need <= old {
        return old as i64;
    }
    unsafe {
        let Some(limit) = ctx_field!(ctx, raw_limit) else { return -5 };
        let Some(next) = ctx_field!(ctx, data_next) else { return -5 };
        let Some(pending) = ctx_field!(ctx, raw_pending) else { return -5 };
        if need - old > (*limit).saturating_sub(*next + *pending) {
            return -28;
        }
        *pending += need - old;
    }
    need as i64
}

#[no_mangle]
pub extern "C" fn tmpdskfs_raw_release(ctx: u32, bytes: u64) {
    let _g = Guard::new(ctx);
    unsafe {
        if let Some(p) = ctx_field!(ctx, raw_pending) {
            *p -= bytes;
        }
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_raw_free(ctx: u32) -> u64 {
    let _g = Guard::new(ctx);
    unsafe {
        let Some(limit) = ctx_field!(ctx, raw_limit) else { return 0 };
        let Some(next) = ctx_field!(ctx, data_next) else { return 0 };
        let Some(pending) = ctx_field!(ctx, raw_pending) else { return 0 };
        (*limit).saturating_sub(*next + *pending)
    }
}

#[no_mangle]
pub extern "C" fn tmpdskfs_write_prepare(
    ctx: u32,
    h: u32,
    pos: u64,
    len: u64,
    doffs: *mut u64,
    lens: *mut u64,
    is_new: *mut u8,
    max: u32,
    count: *mut u32,
    credit: *mut u64,
) -> i64 {
    let _g = Guard::new(ctx);
    unsafe { kfs_stat_extent() };
    if doffs.is_null() || lens.is_null() || is_new.is_null() || count.is_null() || max == 0 {
        return -22;
    }
    let Some(end) = pos.checked_add(len) else { return -75 };
    let raw = unsafe { ctx_field!(ctx, raw_limit).is_some_and(|p| *p != 0) };
    let mut zero = 0;
    let remaining = unsafe { credit.as_mut() }.unwrap_or(&mut zero);
    let mut off = pos;
    let mut i = 0u32;
    let mut covered = 0u64;
    while off < end && i < max {
        let reuse = reusable_extent(ctx, h, off);
        if let Some((d, avail)) = reuse {
            let l = core::cmp::min(avail, end - off);
            unsafe {
                doffs.add(i as usize).write(d);
                lens.add(i as usize).write(l);
                is_new.add(i as usize).write(0);
            }
            off += l;
            covered += l;
            i += 1;
            continue;
        }
        let boundary = next_reusable_start(ctx, h, off, end);
        let gap = boundary - off;
        if gap == 0 {
            return -5;
        }
        // A raw device cannot promise zero-filled sparse growth beyond
        // the bytes written or spend another dirty folio's reservation.
        if let Some((d, l)) = if raw { None } else { direct_write_prepare(ctx, h, off, end) } {
            debug_assert!(l > 0 && l <= gap);
            unsafe {
                doffs.add(i as usize).write(d);
                lens.add(i as usize).write(l);
                // The range is already mapped by the direct reservation;
                // backing I/O only updates pages in the sparse span.
                is_new.add(i as usize).write(0);
            }
            off += l;
            covered += l;
            i += 1;
            continue;
        }
        let Some(d) = dense_alloc(ctx, gap, remaining) else {
            if raw && i != 0 {
                break;
            }
            return if raw { -28 } else { -12 };
        };
        unsafe {
            doffs.add(i as usize).write(d);
            lens.add(i as usize).write(gap);
            is_new.add(i as usize).write(1);
        }
        off += gap;
        covered += gap;
        i += 1;
    }
    unsafe { *count = i };
    covered as i64
}

/// Extend namespace size after a direct-mapped write that reused an existing
/// reservation (no new extent commit was needed).
#[no_mangle]
pub extern "C" fn tmpdskfs_write_set_size(ctx: u32, ino: u64, size: u64) -> i64 {
    let _g = Guard::new(ctx);
    let Some(ns) = ns_of(ctx) else { return -5 };
    if ns.stat(ino).is_some_and(|st| size > st.size) {
        if let Err(e) = ns.set_size(ino, size) {
            return errno(e);
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn tmpdskfs_write_commit(
    ctx: u32,
    h: u32,
    ino: u64,
    pos: u64,
    doff: u64,
    len: u64,
) -> i64 {
    let _g = Guard::new(ctx);
    unsafe { kfs_stat_extent() };
    let Some(files) = files_of(ctx) else { return -5 };
    let Some(fd) = files.get_mut(h as usize) else { return -5 };
    if let Err(e) = fd.map.insert_ctx(pos, doff, len, &ctx) {
        return errno(e);
    }
    if let Some(ns) = ns_of(ctx) {
        let end = pos.saturating_add(len);
        if ns.stat(ino).is_some_and(|st| end > st.size) {
            let _ = ns.set_size(ino, end);
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn tmpdskfs_exit() {
    for id in 0..MAX_CTX as u32 {
        if unsafe { CTX_USED[id as usize] } {
            tmpdskfs_ctx_destroy(id);
        }
    }
}
