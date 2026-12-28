// SPDX-License-Identifier: GPL-2.0
// Minimal VFS shim for the freestanding Rust data path.
//
// C owns the VFS objects (superblock, inode, dentry, file operations) and the
// kernel memory registry; Rust owns the namespace (names, inodes, directory
// entries), file data extents and blocks. Kernel memory is charged to the
// job's memory cgroup (GFP_KERNEL_ACCOUNT).
//
// Each mount owns one Rust context (namespace, file table, extent arena and
// data path). A checkpoint image is shared by every clone mount through a
// module-wide refcount; clone writes go to a per-mount private backing file.
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/falloc.h>
#include <linux/list.h>
#include <linux/wait.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/atomic.h>
#include <linux/bvec.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/pagevec.h>
#include <linux/pagemap.h>
#include <linux/random.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/math64.h>
#include <linux/statfs.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/vmalloc.h>
#include <linux/writeback.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <linux/xattr.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/smp.h>
#include <linux/kstrtox.h>

#define TMPDSKFS_MAX_CTX 64
#define TMPDSKFS_CHUNKS_MAX 131072
#define TMPDSKFS_NO_HANDLE ((u32)~0U)
/* Keep in sync with BASE_LIMIT in vfs_probe_rust.rs. */
#define TMPDSKFS_BASE_LIMIT (1ULL << 40)
#define TMPDSKFS_MAGIC 0x54444653u /* "TDFS" */
#define TMPDSKFS_IO_SEGS 64

extern bool tmpdskfs_ctx_create(u32 id, bool clone, u64 raw_limit);
extern s64 tmpdskfs_raw_charge(u32 ctx, u32 h, u64 pos, u64 len, u64 old);
extern void tmpdskfs_raw_release(u32 ctx, u64 bytes);
extern u64 tmpdskfs_raw_free(u32 ctx);
extern void tmpdskfs_ctx_destroy(u32 id);
extern u32 tmpdskfs_restore(u32 id, const u8 *src, size_t len);
extern ssize_t tmpdskfs_checkpoint(u32 id, u8 *dst, size_t cap);
extern u64 tmpdskfs_ctx_size(void);
extern u64 tmpdskfs_ctx_max(void);
extern u32 tmpdskfs_ctx_live(void);
extern void tmpdskfs_exit(void);
extern u32 tmpdskfs_new_file(u32 ctx);
extern void tmpdskfs_drop_file(u32 ctx, u32 h, u64 size);
extern s64 tmpdskfs_release_inode(u32 ctx, u32 h, u64 ino, bool drop_data);
extern s64 tmpdskfs_read_segments(u32 ctx, u32 h, u64 pos, u64 len,
				u64 *doffs, u64 *lens, u32 max, u32 *count);
extern s64 tmpdskfs_write_prepare(u32 ctx, u32 h, u64 pos, u64 len,
				u64 *doffs, u64 *lens, u8 *is_new, u32 max,
				u32 *count, u64 *credit);
extern s64 tmpdskfs_write_commit(u32 ctx, u32 h, u64 ino, u64 pos, u64 doff,
			      u64 len);
extern s64 tmpdskfs_write_set_size(u32 ctx, u64 ino, u64 size);
extern s64 tmpdskfs_file_fsync_ranges(u32 ctx, u32 h, u32 skip, u32 max, u64 *off, u64 *len, u32 *count, u8 *more);
extern s64 tmpdskfs_extent_run(u32 ctx, u32 h, u64 pos, u64 *out_off, u64 *out_len);
extern void tmpdskfs_truncate_file(u32 ctx, u32 h, u64 ino, u64 size);
extern s64 tmpdskfs_punch_file(u32 ctx, u32 h, u64 off, u64 len,
			    u64 *out_off, u64 *out_len, u32 max,
			    u32 *out_count, u8 *out_more);

extern u64 tmpdskfs_ns_root(u32 ctx);
extern u64 tmpdskfs_ns_lookup(u32 ctx, u64 parent, const u8 *name, size_t len);
extern s64 tmpdskfs_ns_lookup_iget(u32 ctx, u64 parent, const u8 *name, size_t len,
				 u32 *kind, u32 *nlink, u64 *size, u32 *mode,
				 u64 *aux);
extern s64 tmpdskfs_ns_create(u32 ctx, u64 parent, const u8 *name, size_t len,
			   bool dir, u32 mode);
extern s64 tmpdskfs_ns_symlink(u32 ctx, u64 parent, const u8 *name, size_t len);
extern s64 tmpdskfs_ns_create_file(u32 ctx, u64 parent, const u8 *name,
				 size_t len, u32 mode, u64 *out_aux);
extern s64 tmpdskfs_ns_lookup_or_create_file(u32 ctx, u64 parent, const u8 *name,
					  size_t len, u32 mode, bool create,
					  u8 *created, u32 *kind, u32 *nlink,
					  u64 *size, u32 *fmode, u64 *aux);
extern s64 tmpdskfs_ns_unlink(u32 ctx, u64 parent, const u8 *name, size_t len,
			   bool dir);
extern s64 tmpdskfs_ns_rename(u32 ctx, u64 op, const u8 *on, size_t ol, u64 np,
			   const u8 *nn, size_t nl);
extern s64 tmpdskfs_ns_iget(u32 ctx, u64 ino, u32 *kind, u32 *nlink,
			   u64 *size, u32 *mode, u64 *aux);
extern s64 tmpdskfs_ns_set_mode(u32 ctx, u64 ino, u32 mode);
extern s64 tmpdskfs_ns_link(u32 ctx, u64 parent, const u8 *name, size_t len,
			 u64 ino);
extern s64 tmpdskfs_ns_set_size(u32 ctx, u64 ino, u64 size);
extern s64 tmpdskfs_ns_close(u32 ctx, u64 ino);
extern s64 tmpdskfs_ns_meta_get(u32 ctx, u64 ino, u32 *uid, u32 *gid,
			      u64 *atime, u64 *mtime, u64 *ctime);
extern s64 tmpdskfs_ns_meta_set(u32 ctx, u64 ino, u32 uid, u32 gid,
			      u64 atime, u64 mtime, u64 ctime);
extern s64 tmpdskfs_ns_meta_del(u32 ctx, u64 ino);
extern s64 tmpdskfs_ns_xattr_get(u32 ctx, u64 ino, u32 *out_h);
extern s64 tmpdskfs_ns_xattr_set(u32 ctx, u64 ino, u32 h);
extern s64 tmpdskfs_ns_set_aux(u32 ctx, u64 ino, u64 aux);
extern s64 tmpdskfs_file_hist(u32 ctx, u64 *counts, u32 n);

typedef bool (*tmpdskfs_emit_fn)(void *ctx, u64 slot, u64 ino, u32 kind,
			       const u8 *name, size_t len);
extern s64 tmpdskfs_ns_readdir(u32 ctx, u64 ino, u64 start, void *emit_ctx,
			    tmpdskfs_emit_fn emit);

/* namespace kinds, as returned by tmpdskfs_ns_stat */
#define TMPDSKFS_KIND_DIR 0
#define TMPDSKFS_KIND_REG 1
#define TMPDSKFS_KIND_LNK 2

/* One mount's storage: one backing file (shared read-only by clones) and,
 * for a clone, one private COW backing file. */
struct tmpdskfs_backend {
	struct file *base;
	struct file *priv;
	char *priv_path;
};

/* Mount-private state. The Rust side only knows the numeric context id. */
struct tmpdskfs_mount {
	u64 raw_limit;
	u32 ctx;
	bool clone;
	struct tmpdskfs_backend *be;
	/*
	 * Backing folios mapped by a direct VMA must never be truncated: the
	 * VMA sits under the tmpdskfs inode, not the backing inode's i_mmap,
	 * so the truncate path cannot unmap its PTE. This short mutex guards
	 * the counters below and is never held across a return to userspace
	 * (holding a lock for the VMA lifetime trips lockdep).
	 */
	struct mutex direct_lock;
	u32 direct_maps;
	bool direct_punch;
	bool fsync_noop;
	bool fsync_full;
	bool fsync_writeback;
	bool disposable;
	bool disposing;
	bool large_folios;
	bool pipeline;
	struct work_struct submit_work;
	atomic64_t submit_end;
	u64 submitted_end;
	struct list_head node;
};

struct tmpdskfs_fs_context {
	char *build_path;
	bool overwrite;
	bool fsync_noop;
	bool fsync_full;
	bool disposable;
	bool large_folios;
	bool pipeline;
};

static struct tmpdskfs_mount *tmpdskfs_mounts[TMPDSKFS_MAX_CTX];
/* Context ids whose mount was cleared but not released yet. */
static bool tmpdskfs_reserved[TMPDSKFS_MAX_CTX];

static struct tmpdskfs_mount *tmpdskfs_mount_of(u32 ctx)
{
	if (ctx >= TMPDSKFS_MAX_CTX)
		return NULL;
	return READ_ONCE(tmpdskfs_mounts[ctx]);
}

static inline u32 tmpdskfs_ctx(struct super_block *sb)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;

	return m ? m->ctx : 0;
}

static const struct inode_operations tmpdskfs_dir_inode_operations;
static const struct inode_operations tmpdskfs_file_inode_operations;
static const struct inode_operations tmpdskfs_symlink_inode_operations;
static const struct file_operations tmpdskfs_file_operations;
static const struct file_operations tmpdskfs_dir_operations;
static const struct super_operations tmpdskfs_super_operations;

void *kfs_chunk_alloc(size_t bytes);
void kfs_chunk_free(void *p, size_t bytes);
void kfs_lock(u32 ctx);
void kfs_unlock(u32 ctx);

/*
 * One lock per mount context: independent Ctx values share nothing mutable
 * except the atomic chunk budget and the separately locked base image.
 * Time spent waiting is recorded only on the contended path so the
 * uncontended fast path stays a single trylock.
 */
static struct mutex tmpdskfs_ctx_locks[TMPDSKFS_MAX_CTX];
static atomic64_t tmpdskfs_lock_wait_ns = ATOMIC64_INIT(0);
static atomic_t tmpdskfs_lock_contended = ATOMIC_INIT(0);
/* Protects the shared image refcount and the ctx -> mount table. */
static DEFINE_MUTEX(tmpdskfs_global_lock);

/*
 * Data-path accounting for FS-body A/B evaluation. Counters are read through
 * the tmpdskfs_data_stats module parameter and reset by writing
 * tmpdskfs_data_stats_reset. They do not affect behavior.
 */
static atomic64_t tmpdskfs_stat_locks = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_extents = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_backing_calls = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_copy_events = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_copy_bytes = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_bounce_bytes = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_temp_alloc_bytes = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_chunk_allocs = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_chunk_frees = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_mmap_read_folios = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_mmap_read_bytes = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_mmap_wp_folios = ATOMIC64_INIT(0);
static atomic64_t tmpdskfs_stat_mmap_wp_bytes = ATOMIC64_INIT(0);

/*
 * Evaluation counters are compiled in but disabled on the normal hot path.
 * The stat functions are called only when this switch is set so ordinary
 * benchmarks do not pay global atomic traffic or alter lock timing.
 */
int tmpdskfs_stats_enabled;
module_param_named(tmpdskfs_stats_enable, tmpdskfs_stats_enabled, int, 0644);
MODULE_PARM_DESC(tmpdskfs_stats_enable, "enable data/lock statistics counters");

void kfs_stat_extent(void)
{
	if (unlikely(!tmpdskfs_stats_enabled))
		return;
	atomic64_inc(&tmpdskfs_stat_extents);
}
void kfs_stat_backing_call(void)
{
	if (unlikely(!tmpdskfs_stats_enabled))
		return;
	atomic64_inc(&tmpdskfs_stat_backing_calls);
}
void kfs_stat_copy(unsigned long events, unsigned long bytes)
{
	if (unlikely(!tmpdskfs_stats_enabled))
		return;
	atomic64_add(events, &tmpdskfs_stat_copy_events);
	atomic64_add(bytes, &tmpdskfs_stat_copy_bytes);
}
void kfs_stat_bounce(unsigned long bytes)
{
	if (unlikely(!tmpdskfs_stats_enabled))
		return;
	atomic64_add(bytes, &tmpdskfs_stat_bounce_bytes);
}
void kfs_stat_temp_alloc(unsigned long bytes)
{
	if (unlikely(!tmpdskfs_stats_enabled))
		return;
	atomic64_add(bytes, &tmpdskfs_stat_temp_alloc_bytes);
}

static int tmpdskfs_data_stats_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE,
			 "locks=%llu extents=%llu backing_calls=%llu copy_events=%llu copy_bytes=%llu bounce_bytes=%llu temp_alloc_bytes=%llu\n",
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_locks),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_extents),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_backing_calls),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_copy_events),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_copy_bytes),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_bounce_bytes),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_temp_alloc_bytes));
}

static const struct kernel_param_ops tmpdskfs_data_stats_ops = {
	.get = tmpdskfs_data_stats_get,
};
module_param_cb(tmpdskfs_data_stats, &tmpdskfs_data_stats_ops, NULL, 0444);

static int tmpdskfs_data_stats_reset_set(const char *val,
				       const struct kernel_param *kp)
{
	(void)val;
	(void)kp;
	atomic64_set(&tmpdskfs_stat_locks, 0);
	atomic64_set(&tmpdskfs_stat_extents, 0);
	atomic64_set(&tmpdskfs_stat_backing_calls, 0);
	atomic64_set(&tmpdskfs_stat_copy_events, 0);
	atomic64_set(&tmpdskfs_stat_copy_bytes, 0);
	atomic64_set(&tmpdskfs_stat_bounce_bytes, 0);
	atomic64_set(&tmpdskfs_stat_temp_alloc_bytes, 0);
	atomic64_set(&tmpdskfs_stat_chunk_allocs, 0);
	atomic64_set(&tmpdskfs_stat_chunk_frees, 0);
	atomic64_set(&tmpdskfs_stat_mmap_read_folios, 0);
	atomic64_set(&tmpdskfs_stat_mmap_read_bytes, 0);
	atomic64_set(&tmpdskfs_stat_mmap_wp_folios, 0);
	atomic64_set(&tmpdskfs_stat_mmap_wp_bytes, 0);
	return 0;
}

static const struct kernel_param_ops tmpdskfs_data_stats_reset_ops = {
	.set = tmpdskfs_data_stats_reset_set,
};
module_param_cb(tmpdskfs_data_stats_reset, &tmpdskfs_data_stats_reset_ops, NULL,
		0200);

void kfs_lock(u32 ctx)
{
	u64 t0;
	bool stats = READ_ONCE(tmpdskfs_stats_enabled);

	if (stats)
		atomic64_inc(&tmpdskfs_stat_locks);
	if (ctx >= TMPDSKFS_MAX_CTX)
		return;
	if (likely(mutex_trylock(&tmpdskfs_ctx_locks[ctx])))
		return;
	if (stats) {
		atomic_inc(&tmpdskfs_lock_contended);
		t0 = ktime_get_ns();
	}
	mutex_lock(&tmpdskfs_ctx_locks[ctx]);
	if (stats)
		atomic64_add(ktime_get_ns() - t0, &tmpdskfs_lock_wait_ns);
}

void kfs_unlock(u32 ctx)
{
	if (ctx < TMPDSKFS_MAX_CTX)
		mutex_unlock(&tmpdskfs_ctx_locks[ctx]);
}

static int tmpdskfs_lock_stats_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE, "contended=%d wait_ns=%lld\n",
			 atomic_read(&tmpdskfs_lock_contended),
			 (long long)atomic64_read(&tmpdskfs_lock_wait_ns));
}

static const struct kernel_param_ops tmpdskfs_lock_stats_ops = {
	.get = tmpdskfs_lock_stats_get,
};
module_param_cb(tmpdskfs_lock_stats, &tmpdskfs_lock_stats_ops, NULL, 0444);

static int tmpdskfs_lock_stats_reset_set(const char *val,
				       const struct kernel_param *kp)
{
	(void)val;
	(void)kp;
	atomic_set(&tmpdskfs_lock_contended, 0);
	atomic64_set(&tmpdskfs_lock_wait_ns, 0);
	return 0;
}

static const struct kernel_param_ops tmpdskfs_lock_stats_reset_ops = {
	.set = tmpdskfs_lock_stats_reset_set,
};
module_param_cb(tmpdskfs_lock_stats_reset, &tmpdskfs_lock_stats_reset_ops, NULL,
		0200);


#define TMPDSKFS_FILE_HIST_N 16
static int tmpdskfs_file_hist_get(char *buf, const struct kernel_param *kp)
{
	u64 counts[TMPDSKFS_FILE_HIST_N] = {0};
	unsigned long long files = 0;
	int len, i;

	(void)kp;
	for (i = 0; i < TMPDSKFS_MAX_CTX; i++) {
		s64 f;

		if (!READ_ONCE(tmpdskfs_mounts[i]))
			continue;
		f = tmpdskfs_file_hist((u32)i, counts, TMPDSKFS_FILE_HIST_N);
		if (f > 0)
			files += (unsigned long long)f;
	}
	len = scnprintf(buf, PAGE_SIZE, "%llu", files);
	for (i = 0; i < TMPDSKFS_FILE_HIST_N; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, ",%llu",
				 (unsigned long long)counts[i]);
	return len;
}

static const struct kernel_param_ops tmpdskfs_file_hist_ops = {
	.get = tmpdskfs_file_hist_get,
};
module_param_cb(tmpdskfs_file_hist, &tmpdskfs_file_hist_ops, NULL, 0444);
MODULE_PARM_DESC(tmpdskfs_file_hist,
		 "non-empty file extent-count histogram (evaluation)");

static int tmpdskfs_mmap_stats_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE, "%llu,%llu,%llu,%llu",
			 (unsigned long long)atomic64_read(
				 &tmpdskfs_stat_mmap_read_folios),
			 (unsigned long long)atomic64_read(
				 &tmpdskfs_stat_mmap_read_bytes),
			 (unsigned long long)atomic64_read(
				 &tmpdskfs_stat_mmap_wp_folios),
			 (unsigned long long)atomic64_read(
				 &tmpdskfs_stat_mmap_wp_bytes));
}

static const struct kernel_param_ops tmpdskfs_mmap_stats_ops = {
	.get = tmpdskfs_mmap_stats_get,
};
module_param_cb(tmpdskfs_mmap_stats, &tmpdskfs_mmap_stats_ops, NULL, 0444);

static int tmpdskfs_alloc_stats_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE, "allocs=%llu frees=%llu\n",
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_chunk_allocs),
			 (unsigned long long)atomic64_read(&tmpdskfs_stat_chunk_frees));
}

static const struct kernel_param_ops tmpdskfs_alloc_stats_ops = {
	.get = tmpdskfs_alloc_stats_get,
};
module_param_cb(tmpdskfs_alloc_stats, &tmpdskfs_alloc_stats_ops, NULL, 0444);

#define TMPDSKFS_CHECKPOINT_MAX (1UL << 30)

static char *tmpdskfs_ckpt;
module_param_named(tmpdskfs_checkpoint, tmpdskfs_ckpt, charp, 0444);
MODULE_PARM_DESC(tmpdskfs_checkpoint,
		 "namespace checkpoint file: restored on mount, saved on unmount");

/*
 * One immutable image, vmalloc'd once and shared by every clone mount. The
 * last context to detach frees it. Sections are referenced in place; each
 * mount's stores copy a chunk on first change.
 */
static u8 *tmpdskfs_image;
static size_t tmpdskfs_image_len;
static unsigned int tmpdskfs_image_refs;
/* A mount that may still write the checkpoint is exclusive per module. */
static int tmpdskfs_writer_mounts;
static atomic_t tmpdskfs_priv_seq = ATOMIC_INIT(0);

static int tmpdskfs_load_image(void)
{
	struct file *f;
	loff_t pos = 0;
	loff_t size;
	ssize_t n;
	u8 *img;
	int err = 0;

	f = filp_open(tmpdskfs_ckpt, O_RDONLY, 0);
	if (IS_ERR(f)) {
		if (PTR_ERR(f) == -ENOENT)
			return 0;
		return PTR_ERR(f);
	}
	size = i_size_read(file_inode(f));
	if (size < 32 || size > (loff_t)TMPDSKFS_CHECKPOINT_MAX) {
		err = -EINVAL;
		goto out;
	}
	img = vmalloc((size_t)size);
	if (!img) {
		err = -ENOMEM;
		goto out;
	}
	n = kernel_read(f, img, size, &pos);
	if (n != size) {
		vfree(img);
		err = -EIO;
		goto out;
	}
	tmpdskfs_image = img;
	tmpdskfs_image_len = size;
out:
	filp_close(f, NULL);
	return err;
}

/* Attach this mount to the shared image, or reserve the single writer. */
static int tmpdskfs_attach_image(bool *clone)
{
	int err = 0;

	mutex_lock(&tmpdskfs_global_lock);
	if (!tmpdskfs_ckpt) {
		*clone = false;
		goto out;
	}
	if (!tmpdskfs_image) {
		err = tmpdskfs_load_image();
		if (err)
			goto out;
	}
	if (tmpdskfs_image) {
		tmpdskfs_image_refs++;
		*clone = true;
		goto out;
	}
	if (tmpdskfs_writer_mounts) {
		err = -EBUSY;
		goto out;
	}
	tmpdskfs_writer_mounts++;
	*clone = false;
out:
	mutex_unlock(&tmpdskfs_global_lock);
	return err;
}

static void tmpdskfs_detach_image(bool clone)
{
	mutex_lock(&tmpdskfs_global_lock);
	if (clone) {
		if (tmpdskfs_image_refs)
			tmpdskfs_image_refs--;
		if (!tmpdskfs_image_refs && tmpdskfs_image) {
			vfree(tmpdskfs_image);
			tmpdskfs_image = NULL;
			tmpdskfs_image_len = 0;
		}
	} else if (tmpdskfs_ckpt && tmpdskfs_writer_mounts) {
		tmpdskfs_writer_mounts--;
	}
	mutex_unlock(&tmpdskfs_global_lock);
}

static void tmpdskfs_save_checkpoint(u32 ctx)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t need;
	u8 *buf;

	if (!tmpdskfs_ckpt)
		return;
	need = tmpdskfs_checkpoint(ctx, NULL, 0);
	if (need <= 0 || need > (ssize_t)TMPDSKFS_CHECKPOINT_MAX) {
		pr_info("tmpdskfs: checkpoint size %zd\n", need);
		return;
	}
	buf = vmalloc(need);
	if (!buf)
		return;
	{
		ssize_t got = tmpdskfs_checkpoint(ctx, buf, (size_t)need);

		if (got != need) {
			pr_info("tmpdskfs: checkpoint serialize failed: %zd != %zd\n",
				got, need);
			vfree(buf);
			return;
		}
	}
	f = filp_open(tmpdskfs_ckpt, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (IS_ERR(f)) {
		pr_info("tmpdskfs: checkpoint open failed: %ld\n", PTR_ERR(f));
		vfree(buf);
		return;
	}
	if (kernel_write(f, buf, need, &pos) != need)
		pr_info("tmpdskfs: checkpoint write failed\n");
	filp_close(f, NULL);
	vfree(buf);
}

/* ---------------- storage backend ---------------- */

static inline struct file *tmpdskfs_file_for(struct tmpdskfs_mount *m, bool priv)
{
	if (!m || !m->be)
		return NULL;
	return priv ? m->be->priv : m->be->base;
}

/*
 * Always address the backing page cache through the opened file's mapping.
 * For a block device path (/dev/loopN), file_inode(f) is the device node
 * inode whose i_mapping has empty_aops; blkdev_open() installs the block
 * device inode's mapping in f->f_mapping. read_mapping_page() on the empty
 * device node mapping calls a NULL ->read_folio and Oopses. Regular files
 * have f->f_mapping == file_inode(f)->i_mapping, so this is universal.
 */
static inline struct address_space *tmpdskfs_backing_mapping(struct file *f)
{
	return f->f_mapping;
}

static ssize_t tmpdskfs_be_read_kbuf(struct tmpdskfs_mount *m, bool priv, u64 off,
				   void *buf, size_t len)
{
	struct file *f = tmpdskfs_file_for(m, priv);
	loff_t pos = (loff_t)off;
	ssize_t n;

	if (!f)
		return -EIO;
	kfs_stat_backing_call();
	n = kernel_read(f, buf, len, &pos);
	if (n > 0)
		kfs_stat_copy(1, (unsigned long)n);
	return n;
}

static ssize_t tmpdskfs_be_write_kbuf(struct tmpdskfs_mount *m, bool priv, u64 off,
				    const void *buf, size_t len)
{
	struct file *f = tmpdskfs_file_for(m, priv);
	loff_t pos = (loff_t)off;
	ssize_t n;

	if (!f)
		return -EIO;
	kfs_stat_backing_call();
	n = kernel_write(f, buf, len, &pos);
	if (n > 0)
		kfs_stat_copy(1, (unsigned long)n);
	return n;
}

static ssize_t tmpdskfs_be_read_iov(struct tmpdskfs_mount *m, bool priv, u64 off,
				  struct iov_iter *to, size_t len)
{
	struct file *f = tmpdskfs_file_for(m, priv);
	loff_t pos = (loff_t)off;
	size_t total = min_t(size_t, len, iov_iter_count(to));
	struct iov_iter sub = *to;
	ssize_t n;

	if (!f)
		return -EIO;
	iov_iter_truncate(&sub, total);
	kfs_stat_backing_call();
	n = vfs_iter_read(f, &sub, &pos, 0);
	if (n > 0) {
		kfs_stat_copy(1, (unsigned long)n);
		iov_iter_advance(to, n);
	}
	return n;
}

static ssize_t tmpdskfs_be_write_iov(struct tmpdskfs_mount *m, bool priv, u64 off,
				   struct iov_iter *from, size_t len)
{
	struct file *f = tmpdskfs_file_for(m, priv);
	loff_t pos = (loff_t)off;
	size_t total = min_t(size_t, len, iov_iter_count(from));
	struct iov_iter sub = *from;
	ssize_t n;

	if (!f)
		return -EIO;
	iov_iter_truncate(&sub, total);
	kfs_stat_backing_call();
	n = vfs_iter_write(f, &sub, &pos, 0);
	if (n > 0) {
		kfs_stat_copy(1, (unsigned long)n);
		iov_iter_advance(from, n);
	}
	return n;
}

static int tmpdskfs_be_fsync_range(struct tmpdskfs_mount *m, bool priv, u64 off,
				 size_t len, int datasync)
{
	struct file *f = tmpdskfs_file_for(m, priv);

	if (!f)
		return -EIO;
	if (!len)
		return 0;
	/* Default for scratch files. Wait for the host mapping
	 * too, without requesting a journal commit or device cache flush. */
	if (m->fsync_writeback)
		return file_write_and_wait_range(f, off, off + len - 1);
	return vfs_fsync_range(f, (loff_t)off, (loff_t)(off + len - 1),
			       datasync);
}

static int tmpdskfs_be_fsync(struct tmpdskfs_mount *m)
{
	struct file *f;
	int err = 0, r;

	f = tmpdskfs_file_for(m, false);
	if (f && m->fsync_writeback)
		return file_write_and_wait_range(f, 0, LLONG_MAX);
	if (f)
		err = vfs_fsync(f, 0);
	if (m && m->clone) {
		f = tmpdskfs_file_for(m, true);
		if (f) {
			r = vfs_fsync(f, 0);
			if (r)
				err = r;
		}
	}
	return err;
}

static void tmpdskfs_be_destroy(struct tmpdskfs_mount *m)
{
	struct tmpdskfs_backend *be = m ? m->be : NULL;

	if (!be)
		return;
	if (be->priv)
		filp_close(be->priv, NULL);
	if (be->base)
		filp_close(be->base, NULL);
	kfree(be->priv_path);
	kfree(be);
	m->be = NULL;
}

static int tmpdskfs_be_open(struct tmpdskfs_mount *m, struct fs_context *fc,
			  bool clone)
{
	struct tmpdskfs_fs_context *fctx = fc->fs_private;
	struct tmpdskfs_backend *be;
	int err;

	be = kzalloc(sizeof(*be), GFP_KERNEL);
	if (!be)
		return -ENOMEM;
	if (clone)
		be->base = filp_open(fc->source, O_RDONLY | O_LARGEFILE, 0);
	else
		be->base = filp_open(fc->source,
				     O_RDWR | O_CREAT | O_LARGEFILE, 0600);
	if (IS_ERR(be->base)) {
		err = PTR_ERR(be->base);
		be->base = NULL;
		goto fail;
	}
	/*
	 * A raw block device is the disk itself. A clone would need a second
	 * device for its private COW data, which this interface does not
	 * have; refuse instead of writing a .priv file next to /dev/...
	 */
	if (S_ISBLK(file_inode(be->base)->i_mode)) {
		u8 probe[4096];
		loff_t pos = 0;
		ssize_t n;
		bool blank = true;

		if (clone) {
			pr_err("tmpdskfs: clone is not supported on a block device\n");
			err = -EINVAL;
			goto fail;
		}
		memset(probe, 0, sizeof(probe));
		n = kernel_read(be->base, probe, sizeof(probe), &pos);
		if (n > 0) {
			ssize_t i;

			for (i = 0; i < n; i++) {
				if (probe[i]) {
					blank = false;
					break;
				}
			}
		}
		if (!blank && !(fctx && fctx->overwrite)) {
			pr_err("tmpdskfs: block device is not empty; mount with -o overwrite to use it\n");
			err = -EPERM;
			goto fail;
		}
		/* The /dev inode describes a device node, not its capacity. */
		m->raw_limit = min_t(u64, i_size_read(be->base->f_mapping->host),
				     TMPDSKFS_BASE_LIMIT - 8);
		if (!m->raw_limit) {
			err = -ENOSPC;
			goto fail;
		}
	}
	if (clone) {
		be->priv_path = kasprintf(GFP_KERNEL, "%s.priv.%u", fc->source,
					  atomic_inc_return(&tmpdskfs_priv_seq));
		if (!be->priv_path) {
			err = -ENOMEM;
			goto fail;
		}
		be->priv = filp_open(be->priv_path,
				     O_RDWR | O_CREAT | O_TRUNC | O_LARGEFILE,
				     0600);
		if (IS_ERR(be->priv)) {
			err = PTR_ERR(be->priv);
			be->priv = NULL;
			goto fail;
		}
	}
	m->be = be;
	return 0;
fail:
	if (be->base)
		filp_close(be->base, NULL);
	kfree(be->priv_path);
	kfree(be);
	return err;
}

/*
 * ChunkedVec owns the private allocations, including index and COW chunks.
 * Keep the aggregate limit without a header that pushes a 4096-byte
 * request into the next kmalloc size class.
 */
static atomic_t tmpdskfs_live_chunks = ATOMIC_INIT(0);

static int tmpdskfs_live_chunks_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&tmpdskfs_live_chunks));
}

static const struct kernel_param_ops tmpdskfs_live_chunks_ops = {
	.get = tmpdskfs_live_chunks_get,
};
module_param_cb(tmpdskfs_live_chunks, &tmpdskfs_live_chunks_ops, NULL, 0444);
MODULE_PARM_DESC(tmpdskfs_live_chunks, "live kernel chunks owned by the module");

void *kfs_chunk_alloc(size_t bytes)
{
	void *p;

	if (!atomic_add_unless(&tmpdskfs_live_chunks, 1, TMPDSKFS_CHUNKS_MAX))
		return NULL;
	p = kmalloc(bytes, GFP_NOFS | __GFP_ACCOUNT);
	if (!p) {
		atomic_dec(&tmpdskfs_live_chunks);
		return NULL;
	}
	if (unlikely(tmpdskfs_stats_enabled))
		atomic64_inc(&tmpdskfs_stat_chunk_allocs);
	return p;
}

void kfs_chunk_free(void *p, size_t bytes)
{
	(void)bytes;
	if (!p)
		return;
	kfree(p);
	atomic_dec(&tmpdskfs_live_chunks);
	if (unlikely(tmpdskfs_stats_enabled))
		atomic64_inc(&tmpdskfs_stat_chunk_frees);
}

static inline bool tmpdskfs_has_handle(struct inode *inode)
{
	return inode->i_private != NULL;
}

/*
 * Release the backing blocks of a file whose last reference just went away.
 * File data is bump-allocated, so deleted bytes are never referenced again;
 * dropping their page cache before writeback avoids writing data that is
 * about to be discarded. Only whole page-aligned extents are punched: the
 * dense 8-byte packing of small files is not block aligned. Base-image
 * extents of a clone are never returned by the range walk, so a clone can
 * only punch its private backing. Failures are best effort; unlink must
 * still succeed.
 */
static unsigned int tmpdskfs_punch_hole;
module_param_named(tmpdskfs_punch_hole, tmpdskfs_punch_hole, uint, 0644);
MODULE_PARM_DESC(tmpdskfs_punch_hole,
		 "release backing blocks when the last link to a file is removed");

bool kfs_punch_enabled(void);
bool kfs_punch_enabled(void)
{
	return READ_ONCE(tmpdskfs_punch_hole) != 0;
}

/*
 * Explicit opt-in to the disposable-workspace fsync semantics: return
 * immediately instead of waiting for writeback. Durability is lost, so the
 * default waits for writeback; a recorded writeback error is still reported.
 */
static unsigned int tmpdskfs_fsync_noop;
module_param_named(tmpdskfs_fsync_noop, tmpdskfs_fsync_noop, uint, 0644);
MODULE_PARM_DESC(tmpdskfs_fsync_noop,
		 "do not wait for writeback on fsync/fdatasync/msync (loses durability)");

/*
 * A punch may not run while a direct VMA maps backing folios. The mutex is
 * only a guard for the counters, so it is released before returning to
 * userspace; a VMA-lifetime lock would be flagged by lockdep.
 */
static bool tmpdskfs_direct_punch_begin(struct tmpdskfs_mount *m)
{
	if (!m)
		return false;
	if (!mutex_trylock(&m->direct_lock))
		return false;
	if (m->direct_maps || m->direct_punch) {
		mutex_unlock(&m->direct_lock);
		return false;
	}
	m->direct_punch = true;
	return true;
}

static void tmpdskfs_direct_punch_end(struct tmpdskfs_mount *m)
{
	if (!m)
		return;
	m->direct_punch = false;
	mutex_unlock(&m->direct_lock);
}

static void tmpdskfs_punch_ranges(struct tmpdskfs_mount *m, u32 ctx, u32 h)
{
	u32 skip = 0;

	if (!tmpdskfs_punch_hole || !m)
		return;
	/*
	 * Reclaim can evict this inode from inside a write to the backing
	 * inode, which already holds that inode's lock; punching there would
	 * deadlock. Skip it and let the blocks go with the workspace instead.
	 */
	if (current->flags & PF_MEMALLOC)
		return;
	/* A backing folio may span adjacent files; if a direct mapping of any
	 * of them exists, truncating it would hit a mapped folio. New direct
	 * mappings wait for the punch instead. */
	if (!tmpdskfs_direct_punch_begin(m))
		return;
	for (;;) {
		u64 offs[32], lens[32];
		u32 n = 0, i;
		u8 more = 0;
		s64 r = tmpdskfs_file_fsync_ranges(ctx, h, skip, 32, offs, lens,
						  &n, &more);

		if (r < 0)
			break;
		for (i = 0; i < n; i++) {
			bool priv = offs[i] >= TMPDSKFS_BASE_LIMIT;
			u64 off = priv ? offs[i] - TMPDSKFS_BASE_LIMIT : offs[i];
			u64 len = lens[i];
			struct file *f;

			if (len < PAGE_SIZE || (off & (PAGE_SIZE - 1)))
				continue;
			len &= ~(u64)(PAGE_SIZE - 1);
			f = tmpdskfs_file_for(m, priv);
			if (!f || !len)
				continue;
			invalidate_mapping_pages(tmpdskfs_backing_mapping(f),
						 off >> PAGE_SHIFT,
						 (off + len - 1) >> PAGE_SHIFT);
			vfs_fallocate(f,
				      FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				      (loff_t)off, (loff_t)len);
		}
		if (!more)
			break;
		skip += n;
	}
	tmpdskfs_direct_punch_end(m);
}

/* i_private holds aux = handle + 1, so handle 0 is a valid file. */
static inline u32 tmpdskfs_handle(struct inode *inode)
{
	return (u32)(unsigned long)inode->i_private - 1;
}

/* ---------------- file data path ---------------- */

static int tmpdskfs_writeback_range(struct inode *inode, loff_t start,
				   loff_t end);

/*
 * Buffered writes and writable MAP_SHARED share this mapping. While dirty
 * or under writeback, the newest bytes may only exist here. The tags are
 * inode-wide, so a read spanning clean and dirty pages uses filemap for
 * the entire request. Direct I/O has its own flush and invalidate path.
 */
static bool tmpdskfs_range_needs_writeback(struct inode *inode, loff_t start,
					 loff_t end)
{
	struct address_space *mapping = inode->i_mapping;

	(void)start;
	(void)end;
	if (mapping_empty(mapping))
		return false;
	return mapping_tagged(mapping, PAGECACHE_TAG_DIRTY) ||
	       mapping_tagged(mapping, PAGECACHE_TAG_WRITEBACK);
}

static ssize_t tmpdskfs_backing_read(struct tmpdskfs_mount *m, u64 doff,
				   struct iov_iter *to, size_t len)
{
	bool priv = doff >= TMPDSKFS_BASE_LIMIT;

	return tmpdskfs_be_read_iov(m, priv,
				  priv ? doff - TMPDSKFS_BASE_LIMIT : doff,
				  to, len);
}

static ssize_t tmpdskfs_backing_write(struct tmpdskfs_mount *m, u64 doff,
				    struct iov_iter *from, size_t len)
{
	bool priv = doff >= TMPDSKFS_BASE_LIMIT;

	return tmpdskfs_be_write_iov(m, priv,
				   priv ? doff - TMPDSKFS_BASE_LIMIT : doff,
				   from, len);
}

/* Kernel-buffer variants for the mmap page-cache path. */
static ssize_t tmpdskfs_backing_read_kbuf(struct tmpdskfs_mount *m, u64 doff,
					void *buf, size_t len)
{
	bool priv = doff >= TMPDSKFS_BASE_LIMIT;

	return tmpdskfs_be_read_kbuf(m, priv,
				   priv ? doff - TMPDSKFS_BASE_LIMIT : doff,
				   buf, len);
}

static ssize_t tmpdskfs_backing_write_kbuf(struct tmpdskfs_mount *m, u64 doff,
					 const void *buf, size_t len)
{
	bool priv = doff >= TMPDSKFS_BASE_LIMIT;

	return tmpdskfs_be_write_kbuf(m, priv,
				    priv ? doff - TMPDSKFS_BASE_LIMIT : doff,
				    buf, len);
}

/*
 * Read a file range into a kernel buffer using the range snapshot API. The
 * engine lock is released before backing I/O; holes and short backing reads
 * are zero-filled without pre-zeroing mapped bytes.
 */
static ssize_t tmpdskfs_read_kbuf_direct(struct tmpdskfs_mount *m, u32 ctx,
				       u32 h, u64 pos, void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		u64 doffs[TMPDSKFS_IO_SEGS], lens[TMPDSKFS_IO_SEGS];
		u32 cnt = 0, i;
		s64 cov;

		cov = tmpdskfs_read_segments(ctx, h, pos + done, len - done,
					   doffs, lens, TMPDSKFS_IO_SEGS, &cnt);
		if (cov < 0)
			return cov;
		if (!cnt)
			break;
		for (i = 0; i < cnt && done < len; i++) {
			size_t l = lens[i];
			u8 *dst = (u8 *)buf + done;

			if (l > len - done)
				l = len - done;
			if (doffs[i] == ~0ULL) {
				memset(dst, 0, l);
			} else {
				ssize_t n = tmpdskfs_backing_read_kbuf(m, doffs[i],
								     dst, l);

				if (n < 0)
					return n;
				if ((size_t)n < l)
					memset(dst + n, 0, l - (size_t)n);
			}
			done += l;
		}
	}
	return (ssize_t)done;
}

/*
 * Write a kernel buffer range through the direct extent path without holding
 * the engine lock across backing I/O.
 */
static ssize_t tmpdskfs_write_kbuf_direct(struct tmpdskfs_mount *m, u32 ctx,
					u32 h, u64 ino, u64 pos, const void *buf,
					size_t len)
{
	size_t done = 0;

	while (done < len) {
		u64 doffs[TMPDSKFS_IO_SEGS], lens[TMPDSKFS_IO_SEGS];
		u8 is_new[TMPDSKFS_IO_SEGS];
		u32 cnt = 0, i;
		s64 cov;

		cov = tmpdskfs_write_prepare(ctx, h, pos + done, len - done,
					   doffs, lens, is_new,
					   TMPDSKFS_IO_SEGS, &cnt, NULL);
		if (cov < 0)
			return done ? (ssize_t)done : cov;
		if (!cnt)
			break;
		for (i = 0; i < cnt && done < len; i++) {
			size_t l = lens[i];
			const u8 *src = (const u8 *)buf + done;
			ssize_t n, cr;

			if (l > len - done)
				l = len - done;
			n = tmpdskfs_backing_write_kbuf(m, doffs[i], src, l);
			if (n < 0)
				return done ? (ssize_t)done : n;
			if (!n)
				return done ? (ssize_t)done : -EIO;
			if (is_new[i]) {
				cr = tmpdskfs_write_commit(ctx, h, ino, pos + done,
							 doffs[i], (u64)n);
				if (cr < 0)
					return done ? (ssize_t)done : cr;
			}
			done += (size_t)n;
			if ((size_t)n < l)
				return done ? (ssize_t)done : -EIO;
		}
	}
	return (ssize_t)done;
}

/*
 * Direct range read: take a segment snapshot under the ctx lock, then copy
 * directly from the backing file page cache into the caller's iov without a
 * bounce buffer or lock held across I/O.
 */
static ssize_t tmpdskfs_read_iter_direct(struct inode *inode,
				       struct iov_iter *to, loff_t *ppos,
				       size_t left)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	u32 h = tmpdskfs_handle(inode);
	loff_t pos = *ppos;
	ssize_t done = 0;

	while (left) {
		u64 doffs[TMPDSKFS_IO_SEGS], lens[TMPDSKFS_IO_SEGS];
		u32 cnt = 0, i;
		s64 cov;

		cov = tmpdskfs_read_segments(ctx, h, (u64)pos, (u64)left,
					   doffs, lens, TMPDSKFS_IO_SEGS, &cnt);
		if (cov < 0) {
			if (!done)
				return cov;
			break;
		}
		if (!cnt)
			break;
		for (i = 0; i < cnt && left; i++) {
			u64 l = lens[i];
			u64 d = doffs[i];
			ssize_t n;

			if (l > left)
				l = left;
			if (d == ~0ULL) {
				size_t z = iov_iter_zero(l, to);

				if (z != l) {
					pos += z;
					done += z;
					left -= z;
					goto out;
				}
			} else {
				n = tmpdskfs_backing_read(m, d, to, l);
				if (n < 0) {
					if (!done) {
						*ppos = pos;
						return n;
					}
					goto out;
				}
				if ((u64)n < l) {
					size_t z = iov_iter_zero(l - (u64)n, to);

					if (z != l - (u64)n) {
						done += n + z;
						pos += n + z;
						goto out;
					}
				}
			}
			pos += l;
			done += l;
			left -= l;
		}
	}
out:
	*ppos = pos;
	return done;
}

/*
 * O_DIRECT: the data path already bypasses the page cache. Enforce the
 * alignment the VFS expects for direct I/O and drop cached pages first so a
 * direct read or write cannot bypass dirty mmap data.
 */
#define TMPDSKFS_DIO_ALIGN PAGE_SIZE

static bool tmpdskfs_dio_aligned(loff_t pos, struct iov_iter *iter, size_t len,
				loff_t size, bool allow_eof_tail)
{
	size_t mask = TMPDSKFS_DIO_ALIGN - 1;

	if ((pos | iov_iter_alignment(iter)) & mask)
		return false;
	if ((len & mask) && !(allow_eof_tail && pos + len >= size))
		return false;
	return true;
}

static int tmpdskfs_dio_prepare(struct inode *inode, loff_t start, loff_t end)
{
	int err = tmpdskfs_writeback_range(inode, start, end);

	if (err)
		return err;
	return invalidate_inode_pages2_range(inode->i_mapping,
					    start >> PAGE_SHIFT,
					    end >> PAGE_SHIFT);
}

static ssize_t tmpdskfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t left = iov_iter_count(to);
	loff_t pos = iocb->ki_pos;
	loff_t size = i_size_read(inode);
	ssize_t done;

	if (pos < 0 || pos >= size)
		return 0;
	if (left > (size_t)(size - pos))
		left = size - pos;
	if (!left)
		return 0;
	if (iocb->ki_flags & IOCB_DIRECT) {
		if (!tmpdskfs_dio_aligned(pos, to, left, size, true))
			return -EINVAL;
		{
			int err = tmpdskfs_dio_prepare(inode, pos, pos + left - 1);

			if (err)
				return err;
		}
	} else if (tmpdskfs_range_needs_writeback(inode, pos, pos + left - 1) ||
		   (size <= PAGE_SIZE && !mapping_empty(inode->i_mapping))) {
		/* For a one-page file the writer's clean folio can serve the
		 * whole read after sync. Keep cold reads on the backing path. */
		return filemap_read(iocb, to, 0);
	}
	done = tmpdskfs_read_iter_direct(inode, to, &pos, left);
	iocb->ki_pos = pos;
	return done;
}

static ssize_t tmpdskfs_write_iter_direct(struct kiocb *iocb,
					struct iov_iter *from, loff_t *ppos,
					size_t *leftp, ssize_t *done_out,
					ssize_t *err_out, u64 *committed_end)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	u32 h = tmpdskfs_handle(inode);
	loff_t pos = *ppos;
	ssize_t done = *done_out;
	size_t left = *leftp;

	*committed_end = 0;
	while (left) {
		u64 doffs[TMPDSKFS_IO_SEGS], lens[TMPDSKFS_IO_SEGS];
		u8 is_new[TMPDSKFS_IO_SEGS];
		u32 cnt = 0, i;
		s64 cov;

		cov = tmpdskfs_write_prepare(ctx, h, (u64)pos, (u64)left,
					   doffs, lens, is_new, TMPDSKFS_IO_SEGS,
					   &cnt, NULL);
		if (cov < 0) {
			*err_out = cov;
			break;
		}
		if (!cnt)
			break;
		for (i = 0; i < cnt && left; i++) {
			u64 l = lens[i];
			ssize_t n, cr;

			if (l > left)
				l = left;
			n = tmpdskfs_backing_write(m, doffs[i], from, l);
			if (n < 0) {
				*err_out = n;
				*ppos = pos;
				*done_out = done;
				*leftp = left;
				return n;
			}
			if (is_new[i] && n > 0) {
				cr = tmpdskfs_write_commit(ctx, h, inode->i_ino,
							 (u64)pos, doffs[i],
							 (u64)n);
				if (cr < 0) {
					*err_out = cr;
					*ppos = pos;
					*done_out = done;
					*leftp = left;
					return cr;
				}
				*committed_end = (u64)pos + (u64)n;
			}
			pos += n;
			done += n;
			left -= (size_t)n;
			if ((u64)n < l) {
				*ppos = pos;
				*done_out = done;
				*leftp = left;
				return 0;
			}
		}
	}
	*ppos = pos;
	*done_out = done;
	*leftp = left;
	return 0;
}

static ssize_t tmpdskfs_write_iter_locked(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret = generic_write_checks(iocb, from);
	loff_t start, pos, old_size;
	u64 committed_end = 0;
	ssize_t done = 0;
	ssize_t derr = 0;
	size_t left;

	if (ret <= 0)
		return ret;
	ret = file_modified(iocb->ki_filp);
	if (ret)
		return ret;
	/* Buffered writes stay in the page cache: extents are allocated and
	 * written by writepages, so a file deleted before writeback never
	 * reaches the backing file. */
	if (!(iocb->ki_flags & IOCB_DIRECT)) {
		/* write_end publishes i_size before dirtying each folio. Mirror
		 * the final size once under i_rwsem, including short writes. */
		old_size = i_size_read(inode);
		ret = generic_perform_write(iocb, from);
		pos = i_size_read(inode);
		if (pos > old_size)
			tmpdskfs_ns_set_size(tmpdskfs_ctx(inode->i_sb),
					     inode->i_ino, pos);
		return ret;
	}

	start = iocb->ki_pos;
	pos = iocb->ki_pos;
	old_size = i_size_read(inode);
	left = iov_iter_count(from);
	if (!left)
		return 0;
	if (!tmpdskfs_dio_aligned(start, from, left, 0, false))
		return -EINVAL;
	ret = tmpdskfs_dio_prepare(inode, start, start + left - 1);
	if (ret)
		return ret;
	tmpdskfs_write_iter_direct(iocb, from, &pos, &left, &done, &derr,
				 &committed_end);
	if (derr < 0)
		ret = derr;
	if (pos > old_size) {
		if (done > 0 && committed_end < (u64)pos)
			tmpdskfs_write_set_size(tmpdskfs_ctx(inode->i_sb),
					      inode->i_ino, (u64)pos);
		i_size_write(inode, pos);
	}
	if (done && !mapping_empty(inode->i_mapping)) {
		long r = invalidate_inode_pages2_range(
			inode->i_mapping, start >> PAGE_SHIFT,
			(pos - 1) >> PAGE_SHIFT);

		if (r == -EBUSY) {
			tmpdskfs_writeback_range(inode, start, pos - 1);
			invalidate_inode_pages2_range(
				inode->i_mapping, start >> PAGE_SHIFT,
				(pos - 1) >> PAGE_SHIFT);
		}
	}
	/* Direct mappings share the backing page and need no unmap; only a
	 * populated tmpdskfs folio cache (fallback mappings) can hold stale
	 * pages, and that path also owns the range invalidation above. */
	if (done && !mapping_empty(inode->i_mapping))
		unmap_mapping_range(inode->i_mapping, start, pos - start, 1);
	iocb->ki_pos = pos;
	return done ? done : ret;
}

/*
 * The VFS does not take i_rwsem for ->write_iter; the filesystem must.
 * file_modified() -> file_remove_privs() -> notify_change() warns without it,
 * and generic_write_checks() updates ki_pos/i_size under the same lock.
 */
static ssize_t tmpdskfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret;

	inode_lock(inode);
	ret = tmpdskfs_write_iter_locked(iocb, from);
	inode_unlock(inode);
	return ret;
}

/*
 * fallocate: only hole punch is supported. Mode 0 would have to reserve real
 * space; the data path allocates lazily, so claiming success would be a lie.
 * Direct mappings pin backing folios that truncation cannot unmap from the
 * tmpdskfs inode, so a busy mount gets -EBUSY instead of a freed page that is
 * still mapped.
 */
static long tmpdskfs_fallocate(struct file *file, int mode, loff_t offset,
			      loff_t len)
{
	struct inode *inode = file_inode(file);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	loff_t end = offset + len;
	long ret;

	if ((mode & FALLOC_FL_MODE_MASK) != FALLOC_FL_PUNCH_HOLE)
		return -EOPNOTSUPP;
	if (!m || !tmpdskfs_has_handle(inode))
		return -EIO;
	if (offset >= i_size_read(inode))
		return 0;
	if (end > i_size_read(inode))
		end = i_size_read(inode);

	inode_lock(inode);
	ret = file_modified(file);
	if (ret)
		goto out_unlock;
	if (!tmpdskfs_direct_punch_begin(m)) {
		ret = -EBUSY;
		goto out_unlock;
	}
	ret = tmpdskfs_writeback_range(inode, offset, end - 1);
	if (ret)
		goto out_direct;
	truncate_pagecache_range(inode, offset, end - 1);
	while (offset < end) {
		u64 offs[64], lens[64];
		u32 n = 0, i;
		u8 more = 0;
		s64 r = tmpdskfs_punch_file(ctx, tmpdskfs_handle(inode),
					   (u64)offset, (u64)(end - offset),
					   offs, lens, 64, &n, &more);

		if (r < 0) {
			ret = (long)r;
			break;
		}
		for (i = 0; i < n; i++) {
			bool priv = offs[i] >= TMPDSKFS_BASE_LIMIT;
			u64 off = priv ? offs[i] - TMPDSKFS_BASE_LIMIT : offs[i];
			struct file *bf = tmpdskfs_file_for(m, priv);

			if (!bf || !lens[i])
				continue;
			invalidate_mapping_pages(tmpdskfs_backing_mapping(bf),
						 off >> PAGE_SHIFT,
						 (off + lens[i] - 1) >> PAGE_SHIFT);
			vfs_fallocate(bf,
				      FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				      (loff_t)off, (loff_t)lens[i]);
		}
		if (!more)
			break;
	}
out_direct:
	tmpdskfs_direct_punch_end(m);
out_unlock:
	inode_unlock(inode);
	return ret;
}

static bool tmpdskfs_skip_sync(const struct tmpdskfs_mount *m)
{
	if (m && m->fsync_full)
		return false;
	return READ_ONCE(tmpdskfs_fsync_noop) || (m && m->fsync_noop);
}

static int tmpdskfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct tmpdskfs_mount *m = sb->s_fs_info;
	int err;

	if (tmpdskfs_skip_sync(m))
		return file_check_and_advance_wb_err(file);
	err = file_write_and_wait_range(file, start, end);
	if (err)
		return err;
	if (!m)
		return 0;
	if (tmpdskfs_has_handle(file_inode(file))) {
		u32 skip = 0;

		for (;;) {
			u64 offs[32], lens[32];
			u32 n = 0, i;
			u8 more = 0;
			s64 r = tmpdskfs_file_fsync_ranges(
				tmpdskfs_ctx(sb), tmpdskfs_handle(file_inode(file)),
				skip, 32, offs, lens, &n, &more);

			if (r < 0)
				return (int)r;
			if (!n && !more)
				break;
			for (i = 0; i < n; i++) {
				bool priv = offs[i] >= TMPDSKFS_BASE_LIMIT;
				u64 off = priv ? offs[i] - TMPDSKFS_BASE_LIMIT : offs[i];

				if (!lens[i])
					continue;
				err = tmpdskfs_be_fsync_range(m, priv, off,
							     (size_t)lens[i], datasync);
				if (err)
					return err;
			}
			if (!more)
				break;
			skip += n;
		}
		return 0;
	}
	return tmpdskfs_be_fsync(m);
}

/*
 * Direct mmap maps the backing file's page-cache page into the process PTE
 * for read-only and private mappings, with no tmpdskfs folio cache copy.
 * Small files, partial last pages, unaligned/multi-extent ranges and holes
 * fall back to filemap_fault and the normal folio path.
 *
 * Shared mappings that may become writable (VM_MAYWRITE, not just VM_WRITE:
 * mprotect can upgrade a read-only mapping later) must not map a backing
 * folio: the backing inode's writeback cleans PTEs through its own i_mmap,
 * which does not contain this VMA, so a dirty PTE could outlive a cleaned
 * folio and zap would call ext4_dirty_folio unlocked. They use the folio path.
 */
extern vm_fault_t filemap_fault(struct vm_fault *vmf);
extern vm_fault_t filemap_page_mkwrite(struct vm_fault *vmf);

#define TMPDSKFS_DIRECT_AROUND 16UL /* pages in an aligned fault-around window */

static vm_fault_t tmpdskfs_direct_fault(struct vm_fault *vmf);
static vm_fault_t tmpdskfs_direct_single(struct vm_fault *vmf);

/* Resolve one file page to a backing page, optionally only when already
 * uptodate in the backing page cache (fault-around uses that for neighbours
 * so cold faults do not trigger extra disk reads). */
static struct page *tmpdskfs_direct_page(struct tmpdskfs_mount *m, u64 doff,
				       bool might_read)
{
	struct file *f;
	loff_t off;
	struct page *page;
	bool priv = doff >= TMPDSKFS_BASE_LIMIT;

	f = tmpdskfs_file_for(m, priv);
	off = priv ? (loff_t)(doff - TMPDSKFS_BASE_LIMIT) : (loff_t)doff;
	if (!f || (off & (PAGE_SIZE - 1)))
		return ERR_PTR(-EIO);
	if (might_read)
		page = read_mapping_page(tmpdskfs_backing_mapping(f),
					 off >> PAGE_SHIFT, NULL);
	else {
		page = find_get_page(tmpdskfs_backing_mapping(f),
				     off >> PAGE_SHIFT);
		if (page && !PageUptodate(page)) {
			put_page(page);
			page = NULL;
		}
		if (!page)
			return ERR_PTR(-EAGAIN);
	}
	return page;
}

/* Read-only fault-around: map an aligned 16-page window of backing pages
 * directly. Pages absent from the backing cache are left for their own
 * faults (no synchronous extra I/O in the read-only fault path). */
static vm_fault_t tmpdskfs_direct_fault_around(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct inode *inode = file_inode(file);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	u32 h = tmpdskfs_handle(inode);
	u64 fsz = (u64)i_size_read(inode);
	unsigned long vstart = vmf->vma->vm_pgoff;
	unsigned long vend = vstart + vma_pages(vmf->vma);
	unsigned long fend = (unsigned long)(fsz >> PAGE_SHIFT);
	unsigned long start = vmf->pgoff & ~(TMPDSKFS_DIRECT_AROUND - 1);
	unsigned long end = start + TMPDSKFS_DIRECT_AROUND;
	unsigned long p;
	bool mapped_current = false;
	vm_fault_t err = 0;

	if (start < vstart)
		start = vstart;
	if (end > vstart + vma_pages(vmf->vma))
		end = vstart + vma_pages(vmf->vma);
	if (end > fend)
		end = fend;
	p = start;
	while (p < end) {
		u64 off = (u64)p << PAGE_SHIFT;
		u64 doff = 0, avail = 0;
		unsigned long run;
		s64 r = tmpdskfs_extent_run(ctx, h, off, &doff, &avail);

		if (r) {
			p++;
			continue;
		}
		run = (unsigned long)(avail >> PAGE_SHIFT);
		if (!run)
			run = 1;
		if (run > end - p)
			run = end - p;
		while (run) {
			struct page *page;
			unsigned long addr;

			page = tmpdskfs_direct_page(m, doff, p == vmf->pgoff);
			if (IS_ERR(page)) {
				if (PTR_ERR(page) != -EAGAIN &&
				    p == vmf->pgoff && !err)
					err = PTR_ERR(page) == -ENOMEM ?
						VM_FAULT_OOM : VM_FAULT_SIGBUS;
				goto next;
			}
			addr = vmf->vma->vm_start +
			       ((p - vmf->vma->vm_pgoff) << PAGE_SHIFT);
			if (vmf_insert_page(vmf->vma, addr, page) &
			    (VM_FAULT_OOM | VM_FAULT_SIGBUS)) {
				if (p == vmf->pgoff && !err)
					err = VM_FAULT_SIGBUS;
			} else if (p == vmf->pgoff) {
				mapped_current = true;
			}
			put_page(page);
next:
			p++;
			doff += PAGE_SIZE;
			run--;
		}
	}
	if (err)
		return err;
	if (mapped_current)
		return VM_FAULT_NOPAGE;
	/* Current page was not cached (or not mapped): fall back to one-page
	 * fault handling so the page is read from backing. */
	return tmpdskfs_direct_single(vmf);
}

static vm_fault_t tmpdskfs_direct_single(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct inode *inode = file_inode(file);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	loff_t pos = (loff_t)vmf->pgoff << PAGE_SHIFT;
	u64 doff = 0, avail = 0;
	struct page *page;
	s64 r;

	r = tmpdskfs_extent_run(ctx, tmpdskfs_handle(inode), (u64)pos, &doff,
			       &avail);
	if (r || avail < PAGE_SIZE)
		return filemap_fault(vmf);
	page = tmpdskfs_direct_page(m, doff, true);
	if (IS_ERR(page))
		return PTR_ERR(page) == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
	/* Return unlocked: __do_fault() locks the page when the handler does
	 * not return VM_FAULT_LOCKED (and unlocks it again before
	 * page_mkwrite on a write fault). */
	vmf->page = page;
	return 0;
}

static vm_fault_t tmpdskfs_direct_fault(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	loff_t pos = (loff_t)vmf->pgoff << PAGE_SHIFT;
	loff_t size = i_size_read(inode);

	if (!m || !m->be || !tmpdskfs_has_handle(inode))
		return VM_FAULT_SIGBUS;
	if (pos >= size)
		return VM_FAULT_SIGBUS;
	/* Writable mappings may leave dirty folios in the inode's fallback
	 * page cache. Direct backing-page mapping must not bypass them until
	 * writeback has reached the extent data path. */
	if (tmpdskfs_range_needs_writeback(inode, pos, pos + 1))
		return filemap_fault(vmf);
	if ((u64)(size - pos) < PAGE_SIZE)
		return filemap_fault(vmf);
	if (!(vmf->vma->vm_flags & VM_WRITE)) {
		u64 doff = 0, avail = 0;
		s64 r = tmpdskfs_extent_run(tmpdskfs_ctx(inode->i_sb),
					  tmpdskfs_handle(inode), (u64)pos,
					  &doff, &avail);

		if (r || avail < PAGE_SIZE)
			return filemap_fault(vmf);
		return tmpdskfs_direct_fault_around(vmf);
	}
	return tmpdskfs_direct_single(vmf);
}

static vm_fault_t tmpdskfs_direct_page_mkwrite(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct inode *inode = file_inode(file);
	struct folio *folio = page_folio(vmf->page);

	if (!folio || !folio->mapping)
		return VM_FAULT_NOPAGE;
	/* Partial/last or unaligned pages use the VFS folio fallback. */
	if (folio->mapping == inode->i_mapping)
		return filemap_page_mkwrite(vmf);
	file_update_time(file);
	folio_lock(folio);
	/*
	 * This folio belongs to the backing file. Dirty it while it is locked,
	 * like filemap_page_mkwrite: its own writeback then persists the bytes,
	 * and the core's dirty-PTE zap path (folio_mark_dirty without the lock)
	 * no longer enters ext4_dirty_folio's unlocked WARN.
	 */
	folio_mark_dirty(folio);
	folio_wait_stable(folio);
	return VM_FAULT_LOCKED;
}

/* One reference per direct VMA: taken at mmap, copied on fork/split,
 * dropped when the VMA goes away. */
static void tmpdskfs_direct_open(struct vm_area_struct *vma)
{
	struct tmpdskfs_mount *m = file_inode(vma->vm_file)->i_sb->s_fs_info;

	if (!m)
		return;
	mutex_lock(&m->direct_lock);
	m->direct_maps++;
	mutex_unlock(&m->direct_lock);
}

static void tmpdskfs_direct_close(struct vm_area_struct *vma)
{
	struct tmpdskfs_mount *m = file_inode(vma->vm_file)->i_sb->s_fs_info;

	if (!m)
		return;
	mutex_lock(&m->direct_lock);
	if (WARN_ON_ONCE(!m->direct_maps))
		m->direct_maps = 0;
	else
		m->direct_maps--;
	mutex_unlock(&m->direct_lock);
}

static const struct vm_operations_struct tmpdskfs_direct_vm_ops = {
	.open = tmpdskfs_direct_open,
	.close = tmpdskfs_direct_close,
	.fault = tmpdskfs_direct_fault,
	.page_mkwrite = tmpdskfs_direct_page_mkwrite,
};

/* A dirty raw folio owns a byte credit, never a backing offset. Keep the
 * charged prefix as well: a later sparse extension need not write zeros
 * past the original EOF. Both fields fit in one word on our 64-bit targets.
 * All private changes are made with the folio locked. */
static int tmpdskfs_raw_reserve(struct folio *folio, size_t len)
{
	struct inode *inode = folio->mapping->host;
	unsigned long old = (unsigned long)folio_get_private(folio);
	s64 credit;
	void *value;

	if (len <= lower_32_bits(old))
		return 0;
	credit = tmpdskfs_raw_charge(tmpdskfs_ctx(inode->i_sb),
				    tmpdskfs_handle(inode), folio_pos(folio),
				    len, upper_32_bits(old));
	if (credit < 0)
		return credit;
	value = (void *)(unsigned long)(((u64)credit << 32) | len);
	if (old)
		folio_change_private(folio, value);
	else
		folio_attach_private(folio, value);
	return 0;
}

static void tmpdskfs_invalidate_folio(struct folio *folio, size_t offset,
				      size_t length)
{
	if (!folio_test_private(folio))
		return;
	if (!offset && length == folio_size(folio)) {
		unsigned long v = (unsigned long)folio_detach_private(folio);

		tmpdskfs_raw_release(tmpdskfs_ctx(folio->mapping->host->i_sb),
				     upper_32_bits(v));
	} else if (offset && offset + length == folio_size(folio)) {
		unsigned long v = (unsigned long)folio_get_private(folio);

		/* A truncate can remove previously mapped bytes. Recheck
		 * the holes if a later write grows past the new EOF. */
		if (offset < lower_32_bits(v))
			folio_change_private(folio, (void *)((v & ~0xffffffffUL) | offset));
	}
}

static bool tmpdskfs_release_folio(struct folio *folio, gfp_t gfp)
{
	/* Splitting or reclaiming this dirty folio would separate its bytes
	 * from their credit. The default helper expects buffer_heads. */
	return !folio_test_private(folio);
}

static vm_fault_t tmpdskfs_raw_mkwrite(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct inode *inode = file_inode(file);
	struct folio *folio = page_folio(vmf->page);
	vm_fault_t ret = VM_FAULT_LOCKED;
	loff_t size;

	sb_start_pagefault(inode->i_sb);
	file_update_time(file);
	folio_lock(folio);
	size = i_size_read(inode);
	if (folio->mapping != inode->i_mapping || folio_pos(folio) >= size) {
		ret = VM_FAULT_NOPAGE;
	} else if (tmpdskfs_raw_reserve(folio, folio_size(folio))) {
		/* A writable PTE can survive a same-page extension. Reserve
		 * the entire folio; writeback still clips to the actual EOF. */
		ret = VM_FAULT_SIGBUS;
	} else {
		folio_mark_dirty(folio);
		folio_wait_stable(folio);
	}
	if (ret != VM_FAULT_LOCKED)
		folio_unlock(folio);
	sb_end_pagefault(inode->i_sb);
	return ret;
}

static const struct vm_operations_struct tmpdskfs_raw_vm_ops = {
	.fault = filemap_fault,
	.map_pages = filemap_map_pages,
	.page_mkwrite = tmpdskfs_raw_mkwrite,
};

static int tmpdskfs_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;

	if (S_ISREG(inode->i_mode) && m && m->be &&
	    tmpdskfs_has_handle(inode) &&
	    !((vma->vm_flags & VM_SHARED) && (vma->vm_flags & VM_MAYWRITE))) {
		bool direct = false;

		/* Never block under mmap_lock: if a punch is running, this
		 * VMA uses the folio path instead. */
		if (mutex_trylock(&m->direct_lock)) {
			if (!m->direct_punch) {
				m->direct_maps++;
				direct = true;
			}
			mutex_unlock(&m->direct_lock);
		}
		if (direct) {
			file_accessed(file);
			vm_flags_set(vma, VM_MIXEDMAP);
			vma->vm_ops = &tmpdskfs_direct_vm_ops;
			return 0;
		}
	}
	if (m && m->raw_limit && S_ISREG(inode->i_mode)) {
		int err = generic_file_mmap(file, vma);

		if (!err)
			vma->vm_ops = &tmpdskfs_raw_vm_ops;
		return err;
	}
	return generic_file_mmap(file, vma);
}

static const struct file_operations tmpdskfs_file_operations = {
	.read_iter = tmpdskfs_read_iter,
	.write_iter = tmpdskfs_write_iter,
	.splice_read = filemap_splice_read,
	.splice_write = iter_file_splice_write,
	.mmap = tmpdskfs_mmap,
	.fsync = tmpdskfs_fsync,
	.fallocate = tmpdskfs_fallocate,
	.llseek = generic_file_llseek,
};

/* ---------------- page cache (mmap) ---------------- */

/*
 * Page cache path for mmap.
 *
 * Read-only mappings (git maps config, index and pack files) only need
 * read_folio. Writable MAP_SHARED mappings additionally need dirty_folio on
 * the write fault and writepages to push the dirty folio back into the data
 * path; without them folio_mark_dirty() oopses on a NULL a_ops->dirty_folio.
 *
 * Buffered writes use generic_perform_write and write_begin/write_end.
 * Buffered reads can consume these folios before extent allocation.
 */
/* Fill a locked folio from the extent data path and mark it uptodate. */
static int tmpdskfs_folio_fill(struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	loff_t pos = folio_pos(folio);
	size_t len = folio_size(folio);
	size_t want;
	u8 *dst = kmap_local_folio(folio, 0);
	ssize_t n = 0;

	if (READ_ONCE(tmpdskfs_stats_enabled)) {
		atomic64_inc(&tmpdskfs_stat_mmap_read_folios);
		atomic64_add(len, &tmpdskfs_stat_mmap_read_bytes);
	}
	want = (size_t)min_t(loff_t, len,
			     max_t(loff_t, i_size_read(inode) - pos, 0));
	if (!want) {
		memset(dst, 0, len);
	} else {
		n = tmpdskfs_read_kbuf_direct(m, ctx, tmpdskfs_handle(inode),
					    (u64)pos, dst, want);
		if (n < 0) {
			kunmap_local(dst);
			return (int)n;
		}
		if ((size_t)n < want)
			memset(dst + n, 0, want - (size_t)n);
		if (want < len)
			memset(dst + want, 0, len - want);
	}
	flush_dcache_folio(folio);
	kunmap_local(dst);
	folio_mark_uptodate(folio);
	return 0;
}

static int tmpdskfs_read_folio(struct file *file, struct folio *folio)
{
	int err = tmpdskfs_folio_fill(folio);

	(void)file;
	folio_unlock(folio);
	return err;
}

/*
 * Buffered writes land in the page cache. Extent allocation and the actual
 * backing write happen in writepages, so nothing reaches the device before
 * writeback and a file removed while dirty writes no data at all.
 */
static bool tmpdskfs_skip_fill(struct folio *folio, loff_t pos, unsigned len)
{
	struct inode *inode = folio->mapping->host;
	u64 off, avail;

	if (pos != folio_pos(folio))
		return false;
	if (pos >= i_size_read(inode))
		return true;
	/* For packed partial pages the backing filesystem must read the
	 * neighbours anyway. Keep sequential readahead in that case rather
	 * than forcing synchronous read/modify/write during writeback. */
	/* generic_perform_write clips the request to the actual folio
	 * after write_begin. Allocation may have fallen back to order 0. */
	if (len < folio_size(folio))
		return false;
	return !tmpdskfs_extent_run(tmpdskfs_ctx(inode->i_sb),
				    tmpdskfs_handle(inode), pos, &off, &avail) &&
	       IS_ALIGNED(off, PAGE_SIZE) && avail >= folio_size(folio);
}

static int tmpdskfs_write_begin(const struct kiocb *iocb, struct address_space *mapping,
			       loff_t pos, unsigned len, struct folio **foliop,
			       void **fsdata)
{
	struct folio *folio;
	struct tmpdskfs_mount *m = mapping->host->i_sb->s_fs_info;
	unsigned int order_len = len;
	int err;

	(void)iocb;
	if (m->raw_limit && len > PAGE_SIZE &&
	    tmpdskfs_raw_free(m->ctx) < len)
		order_len = PAGE_SIZE;
	folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT,
				    FGP_WRITEBEGIN | fgf_set_order(order_len),
				    mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	/* The writer holds i_rwsem. If the copy replaces every live byte
	 * from the start of this folio, there is nothing to read from disk.
	 * Leave it !uptodate until write_end sees a complete copy. */
	if (!folio_test_uptodate(folio) && !tmpdskfs_skip_fill(folio, pos, len)) {
		err = tmpdskfs_folio_fill(folio);
		if (err) {
			folio_unlock(folio);
			folio_put(folio);
			return err;
		}
	}
	if (m->raw_limit) {
		loff_t start = folio_pos(folio);
		loff_t end = max_t(loff_t, pos + len, i_size_read(mapping->host));

		err = tmpdskfs_raw_reserve(folio, min_t(size_t, end - start,
						       folio_size(folio)));
		if (err) {
			folio_unlock(folio);
			folio_put(folio);
			return err;
		}
	}
	*foliop = folio;
	*fsdata = NULL;
	return 0;
}

static int tmpdskfs_write_end(const struct kiocb *iocb, struct address_space *mapping,
			      loff_t pos, unsigned len, unsigned copied,
			      struct folio *folio, void *fsdata)
{
	struct inode *inode = mapping->host;
	loff_t end = pos + copied;

	(void)iocb;
	(void)fsdata;
	if (folio_test_private(folio) && !folio_test_dirty(folio) &&
	    (!copied || (!folio_test_uptodate(folio) && copied != len)))
		tmpdskfs_invalidate_folio(folio, 0, folio_size(folio));
	if (!folio_test_uptodate(folio)) {
		/* generic_perform_write reverts the iterator and retries with
		 * the copied prefix. The retry must preserve the old suffix. */
		if (unlikely(copied != len)) {
			folio_unlock(folio);
			folio_put(folio);
			return 0;
		}
		if (copied < folio_size(folio))
			folio_zero_segment(folio, copied, folio_size(folio));
		folio_mark_uptodate(folio);
	}
	if (copied) {
		if (end > i_size_read(inode))
			i_size_write(inode, end);
		folio_mark_dirty(folio);
	}
	folio_unlock(folio);
	folio_put(folio);
	return copied;
}

/* Overlap upper sync with lower writeback on private disposable images.
 * Hints may coalesce or arrive out of order. Limit the scan across sparse
 * reservations and leave all waiting and error checks to normal sync. */
#define TMPDSKFS_WINDOW (4ULL << 20)
static void tmpdskfs_submit_work(struct work_struct *work)
{
	struct tmpdskfs_mount *m = container_of(work, struct tmpdskfs_mount,
					       submit_work);
	struct address_space *mapping = m->be->base->f_mapping;
	u64 end = atomic64_read(&m->submit_end);
	u64 start = max(m->submitted_end, end - min(end, 8 * TMPDSKFS_WINDOW));

	if (start >= end || READ_ONCE(m->disposing))
		return;
	/* A failed WB_SYNC_NONE hint is not a failed integrity sync. The
	 * lower FS records its own writeback errors; never set errors on
	 * the host superblock for a scheduling or allocation failure. */
	filemap_flush_range(mapping, start, end - 1);
	m->submitted_end = end;
}

/*
 * Write multiple folios through one bvec iov_iter without bouncing through a
 * kernel buffer. The engine lock is only taken inside write_prepare/commit;
 * backing I/O runs unlocked, as with tmpdskfs_write_kbuf_direct.
 */
static int tmpdskfs_write_range_direct(struct tmpdskfs_mount *m, u32 ctx,
				      u32 h, u64 ino, u64 pos,
				      struct iov_iter *from, size_t *written,
				      u64 *submit, u64 *credit)
{
	size_t len = iov_iter_count(from);
	size_t done = 0;

	while (done < len) {
		u64 doffs[TMPDSKFS_IO_SEGS], lens[TMPDSKFS_IO_SEGS];
		u8 is_new[TMPDSKFS_IO_SEGS];
		u32 cnt = 0, i;
		s64 cov;

		cov = tmpdskfs_write_prepare(ctx, h, pos + done, len - done,
					   doffs, lens, is_new,
					   TMPDSKFS_IO_SEGS, &cnt, credit);
		if (cov < 0)
			return (int)cov;
		if (!cnt)
			return -EIO;
		for (i = 0; i < cnt && done < len; i++) {
			size_t l = lens[i];
			ssize_t n, cr;

			if (l > len - done)
				l = len - done;
			/* A short write can hide ENOSPC. The iterator has
			 * advanced; retry only the unwritten part of this
			 * reservation and propagate the backing error. */
retry_segment:
			n = tmpdskfs_backing_write(m, doffs[i], from, l);
			if (n < 0)
				return (int)n;
			if (!n)
				return -EIO;
			if (is_new[i]) {
				cr = tmpdskfs_write_commit(ctx, h, ino, pos + done,
							 doffs[i], (u64)n);
				if (cr < 0)
					return (int)cr;
				/* Trigger on the first write into each new window.
				 * Exclude the page that is still being packed. */
				if (m->pipeline && doffs[i] &&
				    ((doffs[i] - 1) ^ (doffs[i] + n - 1)) >= TMPDSKFS_WINDOW)
					*submit = round_down(doffs[i] + n - 1,
							     TMPDSKFS_WINDOW);
			}
			done += (size_t)n;
			*written = done;
			if (unlikely((size_t)n < l)) {
				doffs[i] += n;
				l -= n;
				goto retry_segment;
			}
		}
	}
	return 0;
}

#define TMPDSKFS_WP_BATCH 16

struct tmpdskfs_wp_batch {
	struct folio *folios[TMPDSKFS_WP_BATCH];
	size_t lens[TMPDSKFS_WP_BATCH];
	unsigned int nr;
	u64 start;
	u64 next;
};

static void tmpdskfs_wp_flush(struct tmpdskfs_wp_batch *b,
			      struct writeback_control *wbc,
			      struct tmpdskfs_mount *m, u32 ctx, u32 h,
			      u64 ino, int *errp)
{
	struct bio_vec bvec[TMPDSKFS_WP_BATCH];
	struct iov_iter iter;
	size_t total = 0, done = 0, written = 0;
	u64 submit = 0, credit = 0;
	int err;
	unsigned int i;

	if (!b->nr)
		return;
	for (i = 0; i < b->nr; i++) {
		bvec_set_folio(&bvec[i], b->folios[i], b->lens[i], 0);
		total += b->lens[i];
		if (folio_test_private(b->folios[i])) {
			unsigned long v = (unsigned long)folio_get_private(b->folios[i]);

			credit += upper_32_bits(v);
		}
		folio_start_writeback(b->folios[i]);
	}
	iov_iter_bvec(&iter, ITER_SOURCE, bvec, b->nr, total);
	/* Keep ENOSPC and other errors even after committing a prefix. */
	err = tmpdskfs_write_range_direct(m, ctx, h, ino, b->start, &iter,
					 &written, &submit, &credit);
	if (m->raw_limit) {
		/* Allocation consumes the batch credit from the front. Keep
		 * any unspent suffix attached to the folios being retried. */
		size_t end = total;

		for (i = b->nr; i-- > 0; end -= b->lens[i]) {
			struct folio *folio = b->folios[i];
			unsigned long v;
			u64 left;

			if (!folio_test_private(folio))
				continue;
			if (written >= end) {
				folio_detach_private(folio);
				continue;
			}
			v = (unsigned long)folio_get_private(folio);
			left = min_t(u64, credit, upper_32_bits(v));
			folio_change_private(folio, (void *)(unsigned long)
					     ((left << 32) | lower_32_bits(v)));
			credit -= left;
		}
		if (credit)
			tmpdskfs_raw_release(ctx, credit);
	}
	if (err) {
		/* Flusher callbacks have no caller to consume their return value.
		 * Publish before ending writeback so syncfs and open file
		 * descriptions can observe the failure even after a retry. */
		if (err != -ENOMEM || wbc->sync_mode != WB_SYNC_ALL)
			mapping_set_error(b->folios[0]->mapping, err);
		if (!*errp)
			*errp = err;
	}
	for (i = 0; i < b->nr; i++) {
		folio_end_writeback(b->folios[i]);
		if (written < done + b->lens[i])
			folio_redirty_for_writepage(wbc, b->folios[i]);
		done += b->lens[i];
	}
	for (i = 0; i < b->nr; i++)
		folio_unlock(b->folios[i]);
	b->nr = 0;
	if (submit && !*errp && wbc->tagged_writepages && !wbc->for_background &&
	    !wbc->for_kupdate && !READ_ONCE(m->disposing)) {
		s64 prev = atomic64_read(&m->submit_end);

		while (prev < submit) {
			if (atomic64_try_cmpxchg(&m->submit_end, &prev, submit)) {
				queue_work(system_unbound_wq, &m->submit_work);
				break;
			}
		}
	}
}

static int tmpdskfs_writepages_common(struct address_space *mapping,
				     struct writeback_control *wbc, bool force)
{
	struct inode *inode = mapping->host;
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	u32 h = tmpdskfs_handle(inode);
	struct tmpdskfs_wp_batch batch = {};
	struct folio *folio = NULL;
	int err = 0;

	if (!tmpdskfs_has_handle(inode))
		return -EIO;
	/*
	 * fsync_noop also covers sync_file_range, sync(2)/syncfs and msync-like
	 * writeback, which reach writepages without going through ->fsync.
	 * Only background and kupdate flusher work (the paths that satisfy
	 * memory pressure and dirty expiry) may write pages out in that mode.
	 * Internal coherence flushes (O_DIRECT, punch) pass force=true.
	 */
	if (!force && (tmpdskfs_skip_sync(m) || (m && READ_ONCE(m->disposing))) &&
	    !wbc->for_background && !wbc->for_kupdate)
		return 0;
	/*
	 * Reclaim can call writepages while this task already holds the
	 * engine lock (tmpdskfs_write allocates under it), which would
	 * deadlock. iomap treats reclaim writeback as a VM bug and refuses
	 * it; leave the folios dirty for normal writeback instead.
	 */
	if (current->flags & PF_MEMALLOC)
		return 0;
	while ((folio = writeback_iter(mapping, wbc, folio, &err))) {
		loff_t pos = folio_pos(folio);
		loff_t isize = i_size_read(inode);
		size_t len = folio_size(folio);

		if (!folio_test_uptodate(folio) || pos >= isize) {
			/* Whole folio past EOF: never file data. */
			tmpdskfs_invalidate_folio(folio, 0, folio_size(folio));
			folio_unlock(folio);
			continue;
		}
		if ((u64)len > (u64)(isize - pos))
			len = isize - pos;
		if (folio_test_private(folio))
			len = min_t(size_t, len, lower_32_bits((unsigned long)folio_get_private(folio)));
		if (READ_ONCE(tmpdskfs_stats_enabled)) {
			atomic64_inc(&tmpdskfs_stat_mmap_wp_folios);
			atomic64_add(len, &tmpdskfs_stat_mmap_wp_bytes);
		}
		if (batch.nr && (u64)pos != batch.next)
			tmpdskfs_wp_flush(&batch, wbc, m, ctx, h, inode->i_ino,
					  &err);
		if (!batch.nr) {
			batch.start = (u64)pos;
			batch.next = (u64)pos;
		}
		batch.folios[batch.nr] = folio;
		batch.lens[batch.nr] = len;
		batch.nr++;
		batch.next += len;
		if (batch.nr == TMPDSKFS_WP_BATCH)
			tmpdskfs_wp_flush(&batch, wbc, m, ctx, h, inode->i_ino,
					  &err);
	}
	tmpdskfs_wp_flush(&batch, wbc, m, ctx, h, inode->i_ino, &err);
	return err;
}

static int tmpdskfs_writepages(struct address_space *mapping,
			     struct writeback_control *wbc)
{
	return tmpdskfs_writepages_common(mapping, wbc, false);
}

/* Internal writeback that must run even in fsync_noop mode (data coherence
 * for read, O_DIRECT and punch). The implementation writes each folio
 * synchronously, so no separate fdatawait is needed. */
static int tmpdskfs_writeback_range(struct inode *inode, loff_t start,
				   loff_t end)
{
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_ALL,
		.nr_to_write = LONG_MAX,
		.range_start = start,
		.range_end = end,
	};

	if (end < start)
		return 0;
	return tmpdskfs_writepages_common(inode->i_mapping, &wbc, true);
}

static const struct address_space_operations tmpdskfs_aops = {
	.read_folio = tmpdskfs_read_folio,
	.write_begin = tmpdskfs_write_begin,
	.write_end = tmpdskfs_write_end,
	.dirty_folio = filemap_dirty_folio,
	.writepages = tmpdskfs_writepages,
	.invalidate_folio = tmpdskfs_invalidate_folio,
	.release_folio = tmpdskfs_release_folio,
#ifdef CONFIG_MIGRATION
	/* filemap migration transfers the raw reservation with its folio. */
	.migrate_folio = filemap_migrate_folio,
#endif
	/* O_DIRECT open support; the iter paths do the real work. */
	.direct_IO = noop_direct_IO,
};

/* ---------------- inode bridge ---------------- */

static void tmpdskfs_init_mapping(struct inode *inode)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;

	inode->i_mapping->a_ops = &tmpdskfs_aops;
	/* One-byte edits can dirty an entire folio. Opt in only for
	 * streaming workloads on the supported direct-mapped targets. */
	if (m->large_folios && S_ISREG(inode->i_mode))
		mapping_set_folio_order_range(inode->i_mapping, 0, 4);
}

/* VFS times are timespec64; the cold side table stores exact nanoseconds. */
static u64 tmpdskfs_ts_pack(struct timespec64 ts)
{
	return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

static struct timespec64 tmpdskfs_ts_unpack(u64 v)
{
	struct timespec64 ts;
	s64 ns = (s64)v;

	ts.tv_sec = ns / 1000000000LL;
	ts.tv_nsec = ns % 1000000000LL;
	if (ts.tv_nsec < 0) {
		ts.tv_nsec += 1000000000LL;
		ts.tv_sec--;
	}
	return ts;
}

/*
 * Owner and timestamps are VFS state that the 40 B namespace Node does not
 * hold. They are saved when an inode is evicted and restored when it is
 * reloaded; a genuinely fresh inode keeps the creating process's values.
 * Never replace a stored value with "now" or the accessing process's uid.
 */
static int tmpdskfs_apply_meta(struct inode *inode, u32 ctx, u64 ino, bool created)
{
	u32 uid, gid;
	u64 at, mt, ct;

	/* A newly allocated regular file has no eviction record to restore. */
	if (created || tmpdskfs_ns_meta_get(ctx, ino, &uid, &gid, &at, &mt, &ct)) {
		simple_inode_init_ts(inode);
		inode->i_uid = current_fsuid();
		inode->i_gid = current_fsgid();
		/*
		 * Reserve the eviction record now. Inserting it later, while
		 * the inode is being destroyed, cannot report ENOMEM; here a
		 * failure fails the lookup/create instead of losing owner
		 * and timestamps silently.
		 */
		if (tmpdskfs_ns_meta_set(ctx, ino,
					from_kuid(&init_user_ns, inode->i_uid),
					from_kgid(&init_user_ns, inode->i_gid),
					tmpdskfs_ts_pack(inode_get_atime(inode)),
					tmpdskfs_ts_pack(inode_get_mtime(inode)),
					tmpdskfs_ts_pack(inode_get_ctime(inode))))
			return -ENOMEM;
		return 0;
	}
	inode->i_uid = make_kuid(&init_user_ns, uid);
	inode->i_gid = make_kgid(&init_user_ns, gid);
	inode_set_atime_to_ts(inode, tmpdskfs_ts_unpack(at));
	inode_set_mtime_to_ts(inode, tmpdskfs_ts_unpack(mt));
	inode_set_ctime_to_ts(inode, tmpdskfs_ts_unpack(ct));
	return 0;
}

static void tmpdskfs_save_meta(struct inode *inode, u32 ctx)
{
	s64 r = tmpdskfs_ns_meta_set(ctx, inode->i_ino,
				    from_kuid(&init_user_ns, inode->i_uid),
				    from_kgid(&init_user_ns, inode->i_gid),
				    tmpdskfs_ts_pack(inode_get_atime(inode)),
				    tmpdskfs_ts_pack(inode_get_mtime(inode)),
				    tmpdskfs_ts_pack(inode_get_ctime(inode)));

	/* Eviction cannot fail, but a lost record must not be silent. */
	if (r)
		pr_warn_ratelimited("tmpdskfs: metadata save failed: %lld\n", r);
}

/* ---------------- extended attributes ----------------
 *
 * A payload is a blob in the normal data path:
 *   [u32 total][u16 nlen, u16 vlen, name, value]...
 * The FileData handle + 1 lives in the cold Meta record, so xattrs survive
 * inode eviction, checkpoint and clone COW without growing Node (40 B) or
 * Meta (40 B). getxattr does not hold i_rwsem, so a replaced blob is not
 * freed immediately: a reader may still hold the old handle. Blobs are
 * reclaimed with the workspace, and the current one when a deleted inode is
 * evicted.
 */
#define TMPDSKFS_XATTR_MAX (64 * 1024)

/* Writes can query security.capability even on a fresh inode. Resolve the
 * immutable blob once and allocate only when the attribute list exists. */
static ssize_t tmpdskfs_xattr_load(struct inode *inode, void **out)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	u32 total, h1;
	void *buf;
	ssize_t n;

	*out = NULL;
	if (tmpdskfs_ns_xattr_get(ctx, inode->i_ino, &h1) < 0)
		return -EIO;
	if (!h1)
		return 0;
	n = tmpdskfs_read_kbuf_direct(m, ctx, h1 - 1, 0, &total, 4);
	if (n != 4 || total < 4)
		return -EIO;
	if (total > TMPDSKFS_XATTR_MAX)
		return -ERANGE;
	buf = kvmalloc(total, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	n = tmpdskfs_read_kbuf_direct(m, ctx, h1 - 1, 0, buf, total);
	if (n != total) {
		kvfree(buf);
		return -EIO;
	}
	*out = buf;
	return total;
}

static int tmpdskfs_xattr_store(struct inode *inode, const void *blob,
			       size_t len)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	ssize_t n;
	u32 h;
	int err;

	if (!len)
		return (int)tmpdskfs_ns_xattr_set(ctx, inode->i_ino, 0);
	h = tmpdskfs_new_file(ctx);
	if (h == TMPDSKFS_NO_HANDLE)
		return -ENOMEM;
	/* ~0 is not a namespace entry, so the write updates no node size. */
	n = tmpdskfs_write_kbuf_direct(m, ctx, h, ~0ULL, 0, blob, len);
	if (n != (ssize_t)len) {
		tmpdskfs_drop_file(ctx, h, 0);
		return n < 0 ? (int)n : -EIO;
	}
	err = (int)tmpdskfs_ns_xattr_set(ctx, inode->i_ino, h + 1);
	if (err)
		tmpdskfs_drop_file(ctx, h, 0);
	return err;
}

static bool tmpdskfs_xattr_next(const u8 **pos, const u8 *end, u16 *nlen,
			       u16 *vlen, const u8 **name, const u8 **val)
{
	const u8 *p = *pos;

	if (end - p < 4)
		return false;
	memcpy(nlen, p, 2);
	memcpy(vlen, p + 2, 2);
	p += 4;
	if ((size_t)(end - p) < (size_t)*nlen + *vlen)
		return false;
	*name = p;
	p += *nlen;
	*val = p;
	p += *vlen;
	*pos = p;
	return true;
}

static int tmpdskfs_xattr_get_one(struct inode *inode, const char *name,
				 void *value, size_t size)
{
	const u8 *pos, *end, *n, *v;
	size_t nlen = strlen(name);
	ssize_t total;
	u16 nl, vl;
	void *blob;
	int ret = -ENODATA;

	total = tmpdskfs_xattr_load(inode, &blob);
	if (total <= 0)
		return total ? (int)total : -ENODATA;
	pos = (const u8 *)blob + 4;
	end = (const u8 *)blob + total;
	while (tmpdskfs_xattr_next(&pos, end, &nl, &vl, &n, &v)) {
		if (nl != nlen || memcmp(name, n, nl))
			continue;
		if (!value) {
			ret = vl;
		} else if (size < vl) {
			ret = -ERANGE;
		} else {
			memcpy(value, v, vl);
			ret = vl;
		}
		break;
	}
	kvfree(blob);
	return ret;
}

static int tmpdskfs_xattr_set_one(struct inode *inode, const char *name,
				 const void *value, size_t size, int flags)
{
	const u8 *pos, *end, *n, *v;
	size_t nlen = strlen(name), used = 4;
	bool found = false;
	void *old, *new;
	ssize_t olen;
	u16 nl, vl;
	int ret;

	if (!nlen || nlen > 255 || size > XATTR_SIZE_MAX)
		return -EINVAL;
	olen = tmpdskfs_xattr_load(inode, &old);
	if (olen < 0)
		return (int)olen;
	if (!olen && (!value || (flags & XATTR_REPLACE)))
		return -ENODATA;
	new = kvmalloc(TMPDSKFS_XATTR_MAX, GFP_KERNEL);
	if (!new) {
		ret = -ENOMEM;
		goto out;
	}
	pos = olen ? (const u8 *)old + 4 : NULL;
	end = olen ? (const u8 *)old + olen : NULL;
	while (olen && tmpdskfs_xattr_next(&pos, end, &nl, &vl, &n, &v)) {
		if (nl == nlen && !memcmp(n, name, nlen)) {
			found = true;
			continue;
		}
		if (used + 4 + nl + vl > TMPDSKFS_XATTR_MAX) {
			ret = -ENOSPC;
			goto out;
		}
		memcpy((u8 *)new + used, &nl, 2);
		memcpy((u8 *)new + used + 2, &vl, 2);
		memcpy((u8 *)new + used + 4, n, nl);
		memcpy((u8 *)new + used + 4 + nl, v, vl);
		used += 4 + nl + vl;
	}
	if (value) {
		if ((flags & XATTR_CREATE) && found) {
			ret = -EEXIST;
			goto out;
		}
		if ((flags & XATTR_REPLACE) && !found) {
			ret = -ENODATA;
			goto out;
		}
		if (used + 4 + nlen + size > TMPDSKFS_XATTR_MAX) {
			ret = -ENOSPC;
			goto out;
		}
		nl = nlen;
		vl = size;
		memcpy((u8 *)new + used, &nl, 2);
		memcpy((u8 *)new + used + 2, &vl, 2);
		memcpy((u8 *)new + used + 4, name, nlen);
		memcpy((u8 *)new + used + 4 + nlen, value, size);
		used += 4 + nlen + size;
	} else if (!found) {
		ret = -ENODATA;
		goto out;
	}
	*(u32 *)new = used;
	ret = tmpdskfs_xattr_store(inode, new, used == 4 ? 0 : used);
out:
	kvfree(old);
	kvfree(new);
	return ret;
}

static int tmpdskfs_xattr_handler_get(const struct xattr_handler *handler,
				     struct dentry *dentry,
				     struct inode *inode, const char *name,
				     void *buffer, size_t size)
{
	(void)dentry;
	return tmpdskfs_xattr_get_one(inode, xattr_full_name(handler, name),
				     buffer, size);
}

static int tmpdskfs_xattr_handler_set(const struct xattr_handler *handler,
				     struct mnt_idmap *idmap,
				     struct dentry *dentry,
				     struct inode *inode, const char *name,
				     const void *buffer, size_t size,
				     int flags)
{
	(void)idmap;
	(void)dentry;
	return tmpdskfs_xattr_set_one(inode, xattr_full_name(handler, name),
				     buffer, size, flags);
}

static const struct xattr_handler tmpdskfs_user_xattr_handler = {
	.prefix = XATTR_USER_PREFIX,
	.get = tmpdskfs_xattr_handler_get,
	.set = tmpdskfs_xattr_handler_set,
};

static const struct xattr_handler tmpdskfs_trusted_xattr_handler = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get = tmpdskfs_xattr_handler_get,
	.set = tmpdskfs_xattr_handler_set,
};

static const struct xattr_handler tmpdskfs_security_xattr_handler = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = tmpdskfs_xattr_handler_get,
	.set = tmpdskfs_xattr_handler_set,
};

static const struct xattr_handler * const tmpdskfs_xattr_handlers[] = {
	&tmpdskfs_user_xattr_handler,
	&tmpdskfs_trusted_xattr_handler,
	&tmpdskfs_security_xattr_handler,
	NULL,
};

static ssize_t tmpdskfs_listxattr(struct dentry *dentry, char *list,
				 size_t size)
{
	struct inode *inode = d_inode(dentry);
	const u8 *pos, *end, *n, *v;
	size_t need = 0, used = 0;
	ssize_t total;
	u16 nl, vl;
	void *blob;
	int ret;

	total = tmpdskfs_xattr_load(inode, &blob);
	if (total <= 0)
		return total;
	pos = (const u8 *)blob + 4;
	end = (const u8 *)blob + total;
	while (tmpdskfs_xattr_next(&pos, end, &nl, &vl, &n, &v)) {
		if (nl > 8 && !memcmp(n, XATTR_TRUSTED_PREFIX, 8) &&
		    !capable(CAP_SYS_ADMIN))
			continue;
		need += nl + 1; /* names are NUL separated */
	}
	if (!list) {
		ret = need;
	} else if (size < need) {
		ret = -ERANGE;
	} else {
		pos = (const u8 *)blob + 4;
		while (tmpdskfs_xattr_next(&pos, end, &nl, &vl, &n, &v)) {
			if (nl > 8 && !memcmp(n, XATTR_TRUSTED_PREFIX, 8) &&
			    !capable(CAP_SYS_ADMIN))
				continue;
			memcpy(list + used, n, nl);
			list[used + nl] = '\0';
			used += nl + 1;
		}
		ret = need;
	}
	kvfree(blob);
	return ret;
}

static umode_t tmpdskfs_mode(u32 kind)
{
	switch (kind) {
	case TMPDSKFS_KIND_DIR:
		return S_IFDIR | 0755;
	case TMPDSKFS_KIND_LNK:
		return S_IFLNK | 0777;
	default:
		return S_IFREG | 0644;
	}
}

/* One inode per namespace ino; the namespace node is held open while the
 * inode exists and closed on eviction. Regular-file data handles live in the
 * node's aux field, so an icache miss can reattach to the same data. */
static struct inode *tmpdskfs_iget_fill(struct super_block *sb, struct inode *inode,
				     u64 ino, u32 ctx, u32 kind, u32 nlink,
				     u64 size, u32 mode, u64 aux)
{
	inode->i_mode = tmpdskfs_mode(kind);
	if (mode)
		inode->i_mode = (inode->i_mode & S_IFMT) | (mode & 07777);
	set_nlink(inode, nlink);
	i_size_write(inode, (loff_t)size);
	inode->i_blocks = (size + 511) >> 9;
	if (tmpdskfs_apply_meta(inode, ctx, ino, false)) {
		set_nlink(inode, 0);
		iget_failed(inode);
		return ERR_PTR(-ENOMEM);
	}
	if (kind == TMPDSKFS_KIND_DIR) {
		inode->i_op = &tmpdskfs_dir_inode_operations;
		inode->i_fop = &tmpdskfs_dir_operations;
	} else {
		inode->i_op = kind == TMPDSKFS_KIND_LNK ?
			&tmpdskfs_symlink_inode_operations :
			&tmpdskfs_file_inode_operations;
		inode->i_fop = &tmpdskfs_file_operations;
		tmpdskfs_init_mapping(inode);
		if (kind == TMPDSKFS_KIND_REG || kind == TMPDSKFS_KIND_LNK) {
			if (!aux) {
				tmpdskfs_ns_close(ctx, ino);
				iget_failed(inode);
				return ERR_PTR(-EIO);
			}
			inode->i_private = (void *)(unsigned long)aux;
		}
	}
	unlock_new_inode(inode);
	return inode;
}

static struct inode *tmpdskfs_iget(struct super_block *sb, u64 ino)
{
	struct inode *inode = iget_locked(sb, ino);
	u32 ctx = tmpdskfs_ctx(sb);
	u32 kind = TMPDSKFS_KIND_REG, nlink = 1;
	u32 mode = 0;
	u64 size = 0, aux = 0;
	s64 err;

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read_once(inode) & I_NEW))
		return inode;
	err = tmpdskfs_ns_iget(ctx, ino, &kind, &nlink, &size, &mode, &aux);
	if (err) {
		iget_failed(inode);
		return ERR_PTR((int)err);
	}
	return tmpdskfs_iget_fill(sb, inode, ino, ctx, kind, nlink, size, mode, aux);
}

/*
 * Ino reuse is safe because the namespace handle is only freed here, during
 * eviction: a concurrent iget_locked() on the reused number finds this inode
 * with I_FREEING and waits in __wait_on_freeing_inode() until the VFS removes
 * it from the hash (evict() wakes __I_NEW afterwards). Freeing a handle
 * earlier would break that protocol. The engine calls themselves still
 * assume one writer; the shim does not serialize them yet.
 */
static void tmpdskfs_evict_inode(struct inode *inode)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	u32 ctx = tmpdskfs_ctx(inode->i_sb);

	truncate_inode_pages_final(inode->i_mapping);
	/* No re-iget or checkpoint after final detach. The whole namespace,
	 * file table and metadata are freed together by ctx_destroy. */
	if (m && READ_ONCE(m->disposing) && inode->i_nlink) {
		clear_inode(inode);
		return;
	}
	/* A still-linked file keeps its data; aux reattaches it on re-iget. */
	{
		bool drop = (S_ISREG(inode->i_mode) || S_ISLNK(inode->i_mode)) &&
			    tmpdskfs_has_handle(inode) && inode->i_nlink == 0;
		u32 h = drop ? tmpdskfs_handle(inode) : TMPDSKFS_NO_HANDLE;

		/* Owner and timestamps outlive this inode object. A deleted
		 * inode drops its record so a reused ino starts fresh. */
		if (inode->i_nlink) {
			tmpdskfs_save_meta(inode, ctx);
		} else {
			u32 xh = 0;

			if (!tmpdskfs_ns_xattr_get(ctx, inode->i_ino, &xh) && xh)
				tmpdskfs_drop_file(ctx, xh - 1, 0);
			tmpdskfs_ns_meta_del(ctx, inode->i_ino);
		}
		/* Last reference gone: no open file or mapping can still read
		 * these extents, so their backing blocks can be released
		 * before the extent map itself is dropped. */
		if (drop)
			tmpdskfs_punch_ranges(m, ctx, h);
		tmpdskfs_release_inode(ctx, h, inode->i_ino, drop);
		if (drop)
			inode->i_private = NULL;
	}
	/* The VFS requires I_FREEING|I_CLEAR after evict_inode. */
	clear_inode(inode);
}

/* ---------------- directory operations ---------------- */

static struct dentry *tmpdskfs_lookup(struct inode *dir, struct dentry *dentry,
				   unsigned int flags)
{
	struct inode *inode = NULL;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	u32 kind = TMPDSKFS_KIND_REG, nlink = 1, mode = 0;
	u64 size = 0, aux = 0;
	s64 ino;

	(void)flags;
	if (dentry->d_name.len > 255)
		return ERR_PTR(-ENAMETOOLONG);
	ino = tmpdskfs_ns_lookup_iget(ctx, dir->i_ino,
				   (const u8 *)dentry->d_name.name,
				   dentry->d_name.len, &kind, &nlink,
				   &size, &mode, &aux);
	if (ino < 0)
		return ERR_PTR((int)ino);
	if (ino) {
		inode = iget_locked(dir->i_sb, (u64)ino);
		if (!inode)
			tmpdskfs_ns_close(ctx, (u64)ino);
		else if (!(inode_state_read_once(inode) & I_NEW)) {
			/* Another lookup instantiated this inode first. */
			tmpdskfs_ns_close(ctx, (u64)ino);
		} else {
			inode = tmpdskfs_iget_fill(dir->i_sb, inode, (u64)ino,
						 ctx, kind, nlink, size,
						 mode, aux);
		}
		if (IS_ERR(inode))
			return ERR_CAST(inode);
	}
	return d_splice_alias(inode, dentry);
}

static struct inode *tmpdskfs_new_file_inode(struct super_block *sb, u64 ino,
					   umode_t mode, u64 aux);

/* atomic_open can receive either an in-lookup/unhashed dentry (d_splice_alias
 * valid) or a hashed negative dentry from a prior failed lookup
 * (d_instantiate valid). d_splice_alias BUGs on a hashed dentry in 7.0. */
static struct dentry *tmpdskfs_instantiate(struct dentry *dentry,
					 struct inode *inode)
{
	if (d_unhashed(dentry))
		return d_splice_alias(inode, dentry);
	d_instantiate(dentry, inode);
	return NULL;
}

/*
 * POSIX: adding or removing a directory entry marks the parent directory's
 * mtime and ctime for update. The removal helpers do this themselves;
 * creation paths must do it explicitly.
 */
static void tmpdskfs_touch_dir(struct inode *dir)
{
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
}

/*
 * Atomic open fuses VFS lookup and create for a negative dentry: one Core
 * lock covers lookup, stat/aux/open (or create + handle allocation + meta).
 * Existing names return to the normal VFS open path via finish_no_open so
 * VFS policy (O_EXCL, O_TRUNC, permissions) stays in the adapter.
 */
static int tmpdskfs_atomic_open(struct inode *dir, struct dentry *dentry,
			      struct file *file, unsigned int open_flag,
			      umode_t create_mode)
{
	struct inode *inode = NULL;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	u32 kind = TMPDSKFS_KIND_REG, nlink = 1, mode = 0;
	u64 size = 0, aux = 0;
	u8 created = 0;
	struct dentry *res;
	s64 ino;
	bool want_create = open_flag & O_CREAT;

	if (dentry->d_name.len > 255)
		return -ENAMETOOLONG;
	ino = tmpdskfs_ns_lookup_or_create_file(ctx, dir->i_ino,
					      (const u8 *)dentry->d_name.name,
					      dentry->d_name.len,
					      (u32)create_mode, want_create,
					      &created, &kind, &nlink, &size,
					      &mode, &aux);
	if (ino < 0)
		return (int)ino;
	if (!ino)
		return -ENOENT;
	if (created) {
		if (!want_create) {
			tmpdskfs_drop_file(ctx, (u32)aux - 1, 0);
			tmpdskfs_ns_close(ctx, (u64)ino);
			tmpdskfs_ns_unlink(ctx, dir->i_ino,
					 (const u8 *)dentry->d_name.name,
					 dentry->d_name.len, false);
			return -EIO;
		}
		inode = tmpdskfs_new_file_inode(dir->i_sb, (u64)ino,
					      create_mode, aux);
		if (IS_ERR(inode)) {
			u32 h = (u32)aux - 1;
			s64 err = PTR_ERR(inode);

			tmpdskfs_drop_file(ctx, h, 0);
			tmpdskfs_ns_close(ctx, (u64)ino);
			tmpdskfs_ns_unlink(ctx, dir->i_ino,
					 (const u8 *)dentry->d_name.name,
					 dentry->d_name.len, false);
			return (int)err;
		}
		file->f_mode |= FMODE_CREATED;
		res = tmpdskfs_instantiate(dentry, inode);
		if (IS_ERR(res))
			return PTR_ERR(res);
		tmpdskfs_touch_dir(dir);
		return finish_no_open(file, res);
	}
	/* Existing name: enforce O_EXCL in the adapter, not Core. */
	if (want_create && (open_flag & O_EXCL)) {
		tmpdskfs_ns_close(ctx, (u64)ino);
		return -EEXIST;
	}
	inode = iget_locked(dir->i_sb, (u64)ino);
	if (!inode) {
		tmpdskfs_ns_close(ctx, (u64)ino);
		return -ENOMEM;
	}
	if (!(inode_state_read_once(inode) & I_NEW)) {
		/* Another lookup instantiated this inode first. */
		tmpdskfs_ns_close(ctx, (u64)ino);
	} else {
		inode = tmpdskfs_iget_fill(dir->i_sb, inode, (u64)ino, ctx,
					 kind, nlink, size, mode, aux);
	}
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	res = tmpdskfs_instantiate(dentry, inode);
	if (IS_ERR(res))
		return PTR_ERR(res);
	return finish_no_open(file, res);
}

static struct inode *tmpdskfs_new_file_inode(struct super_block *sb, u64 ino,
					   umode_t mode, u64 aux)
{
	struct inode *inode = iget_locked(sb, ino);

	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read_once(inode) & I_NEW))
		return inode;
	inode->i_mode = S_IFREG | (mode & 07777);
	set_nlink(inode, 1);
	i_size_write(inode, 0);
	inode->i_blocks = 0;
	if (tmpdskfs_apply_meta(inode, tmpdskfs_ctx(sb), ino, true)) {
		set_nlink(inode, 0);
		iget_failed(inode);
		return ERR_PTR(-ENOMEM);
	}
	inode->i_op = &tmpdskfs_file_inode_operations;
	inode->i_fop = &tmpdskfs_file_operations;
	tmpdskfs_init_mapping(inode);
	inode->i_private = (void *)(unsigned long)aux;
	unlock_new_inode(inode);
	return inode;
}

static int tmpdskfs_create(struct mnt_idmap *idmap, struct inode *dir,
			 struct dentry *dentry, umode_t mode, bool excl)
{
	const u8 *name = (const u8 *)dentry->d_name.name;
	size_t len = dentry->d_name.len;
	struct inode *inode;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	u64 aux = 0;
	s64 ino;

	(void)idmap;
	(void)excl;
	ino = tmpdskfs_ns_create_file(ctx, dir->i_ino, name, len, mode, &aux);
	if (ino < 0)
		return (int)ino;
	inode = tmpdskfs_new_file_inode(dir->i_sb, (u64)ino, mode, aux);
	if (IS_ERR(inode)) {
		u32 h = (u32)aux - 1;
		s64 err = PTR_ERR(inode);

		tmpdskfs_drop_file(ctx, h, 0);
		tmpdskfs_ns_close(ctx, (u64)ino);
		tmpdskfs_ns_unlink(ctx, dir->i_ino, name, len, false);
		return (int)err;
	}
	d_instantiate(dentry, inode);
	tmpdskfs_touch_dir(dir);
	return 0;
}

/*
 * O_TMPFILE: the namespace has no anonymous node type, so create the file
 * under a random hidden name, open it, then unlink the name while the inode
 * is held. The Core keeps the node while opens > 0, and linkat(AT_EMPTY_PATH)
 * later inserts a real child for the same ino. The hidden name exists only
 * between these calls.
 */
static int tmpdskfs_tmpfile(struct mnt_idmap *idmap, struct inode *dir,
			    struct file *file, umode_t mode)
{
	char name[40];
	struct inode *inode;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	u64 aux = 0;
	s64 ino, err;

	(void)idmap;
	snprintf(name, sizeof(name), ".tmpfile.%016llx",
		 (unsigned long long)get_random_u64());
	ino = tmpdskfs_ns_create_file(ctx, dir->i_ino, (const u8 *)name,
				     strlen(name), mode, &aux);
	if (ino < 0)
		return (int)ino;
	inode = tmpdskfs_new_file_inode(dir->i_sb, (u64)ino, mode, aux);
	if (IS_ERR(inode)) {
		err = PTR_ERR(inode);
		tmpdskfs_drop_file(ctx, (u32)aux - 1, 0);
		tmpdskfs_ns_close(ctx, (u64)ino);
		tmpdskfs_ns_unlink(ctx, dir->i_ino, (const u8 *)name,
				   strlen(name), false);
		return (int)err;
	}
	err = tmpdskfs_ns_unlink(ctx, dir->i_ino, (const u8 *)name,
				strlen(name), false);
	if (err) {
		iput(inode);
		return (int)err;
	}
	/* d_tmpfile drops the VFS link count to match the Core's zero. */
	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);
}

static struct dentry *tmpdskfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
				  struct dentry *dentry, umode_t mode)
{
	const u8 *name = (const u8 *)dentry->d_name.name;
	size_t len = dentry->d_name.len;
	struct inode *inode;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	s64 ino;

	(void)idmap;
	ino = tmpdskfs_ns_create(ctx, dir->i_ino, name, len, true, mode);
	if (ino < 0)
		return ERR_PTR((int)ino);
	inode = tmpdskfs_iget(dir->i_sb, ino);
	if (IS_ERR(inode)) {
		tmpdskfs_ns_unlink(ctx, dir->i_ino, name, len, true);
		return ERR_CAST(inode);
	}
	inc_nlink(dir);
	d_instantiate(dentry, inode);
	tmpdskfs_touch_dir(dir);
	return NULL;
}

static int tmpdskfs_unlink(struct inode *dir, struct dentry *dentry)
{
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	s64 err = tmpdskfs_ns_unlink(ctx, dir->i_ino,
				  (const u8 *)dentry->d_name.name,
				  dentry->d_name.len, false);

	if (err)
		return (int)err;
	__simple_unlink(dir, dentry);
	return 0;
}

static int tmpdskfs_link(struct dentry *old_dentry, struct inode *dir,
		       struct dentry *dentry)
{
	struct inode *inode = d_inode(old_dentry);
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	s64 err;

	err = tmpdskfs_ns_link(ctx, dir->i_ino,
			     (const u8 *)dentry->d_name.name,
			     dentry->d_name.len, inode->i_ino);
	if (err)
		return (int)err;
	inode_set_mtime_to_ts(dir,
			      inode_set_ctime_to_ts(dir,
						    inode_set_ctime_current(inode)));
	inc_nlink(inode);
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

/*
 * A symlink target is just file data: the node has Kind::Symlink, a data
 * handle in aux, and the target bytes in the normal data path. That keeps
 * one storage mechanism and lets the target survive eviction.
 */
static void tmpdskfs_free_link(void *p)
{
	kfree(p);
}

static const char *tmpdskfs_get_link(struct dentry *dentry, struct inode *inode,
				  struct delayed_call *done)
{
	size_t size = (size_t)i_size_read(inode);
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	char *buf;
	ssize_t n;

	if (!dentry)
		return ERR_PTR(-ECHILD);
	if (!tmpdskfs_has_handle(inode))
		return ERR_PTR(-EIO);
	buf = kmalloc(size + 1, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	n = tmpdskfs_read_kbuf_direct(tmpdskfs_mount_of(ctx), ctx,
				    tmpdskfs_handle(inode), 0, buf, size);
	if (n != (ssize_t)size) {
		kfree(buf);
		return ERR_PTR(-EIO);
	}
	buf[size] = '\0';
	set_delayed_call(done, tmpdskfs_free_link, buf);
	return buf;
}

static int tmpdskfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
			  struct dentry *dentry, const char *target)
{
	const u8 *name = (const u8 *)dentry->d_name.name;
	size_t len = dentry->d_name.len;
	size_t tlen = strlen(target);
	struct inode *inode;
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	s64 ino, err;
	ssize_t w;
	u32 fh;

	(void)idmap;
	ino = tmpdskfs_ns_symlink(ctx, dir->i_ino, name, len);
	if (ino < 0)
		return (int)ino;
	fh = tmpdskfs_new_file(ctx);
	if (fh == TMPDSKFS_NO_HANDLE) {
		tmpdskfs_ns_unlink(ctx, dir->i_ino, name, len, false);
		return -ENOMEM;
	}
	err = tmpdskfs_ns_set_aux(ctx, ino, (u64)fh + 1);
	if (err)
		goto fail;
	w = tmpdskfs_write_kbuf_direct(tmpdskfs_mount_of(ctx), ctx, fh, (u64)ino,
				     0, target, tlen);
	if (w != (ssize_t)tlen) {
		err = w < 0 ? (s64)w : -EIO;
		goto fail;
	}
	tmpdskfs_ns_set_size(ctx, ino, tlen);
	inode = tmpdskfs_iget(dir->i_sb, ino);
	if (IS_ERR(inode)) {
		err = PTR_ERR(inode);
		goto fail;
	}
	d_instantiate(dentry, inode);
	tmpdskfs_touch_dir(dir);
	return 0;
fail:
	tmpdskfs_drop_file(ctx, fh, 0);
	tmpdskfs_ns_unlink(ctx, dir->i_ino, name, len, false);
	return (int)err;
}

static int tmpdskfs_rename(struct mnt_idmap *idmap, struct inode *old_dir,
			 struct dentry *old_dentry, struct inode *new_dir,
			 struct dentry *new_dentry, unsigned int flags)
{
	struct inode *moved = d_inode(old_dentry);
	struct inode *target = d_inode(new_dentry);
	bool moved_is_dir = S_ISDIR(moved->i_mode);
	u32 ctx = tmpdskfs_ctx(old_dir->i_sb);
	s64 err;

	(void)idmap;
	if (flags & ~(unsigned int)RENAME_NOREPLACE)
		return -EINVAL;
	if (target && (flags & RENAME_NOREPLACE))
		return -EEXIST;
	err = tmpdskfs_ns_rename(ctx, old_dir->i_ino,
			       (const u8 *)old_dentry->d_name.name,
			       old_dentry->d_name.len, new_dir->i_ino,
			       (const u8 *)new_dentry->d_name.name,
			       new_dentry->d_name.len);
	if (err)
		return (int)err;
	/* Mirror the reference implementation's VFS link bookkeeping. */
	if (target) {
		drop_nlink(target);
		if (moved_is_dir) {
			drop_nlink(target);
			drop_nlink(old_dir);
		}
	} else if (moved_is_dir) {
		drop_nlink(old_dir);
		inc_nlink(new_dir);
	}
	simple_rename_timestamp(old_dir, old_dentry, new_dir, new_dentry);
	return 0;
}

static int tmpdskfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	u32 ctx = tmpdskfs_ctx(dir->i_sb);
	s64 err = tmpdskfs_ns_unlink(ctx, dir->i_ino,
				  (const u8 *)dentry->d_name.name,
				  dentry->d_name.len, true);

	if (err)
		return (int)err;
	__simple_rmdir(dir, dentry);
	return 0;
}

static bool tmpdskfs_dir_emit(void *ctx, u64 slot, u64 ino, u32 kind,
			    const u8 *name, size_t len)
{
	struct dir_context *dctx = ctx;
	u64 pos = 2 + slot;
	unsigned char dtype = kind == TMPDSKFS_KIND_DIR ? DT_DIR :
			      kind == TMPDSKFS_KIND_LNK ? DT_LNK : DT_REG;

	if (pos < dctx->pos)
		return true; /* already returned */
	dctx->pos = pos;
	if (!dir_emit(dctx, (const char *)name, len, ino, dtype))
		return false;
	dctx->pos = pos + 1;
	return true;
}

static int tmpdskfs_iterate_shared(struct file *file, struct dir_context *ctx)
{
	struct inode *inode = file_inode(file);
	u64 start;
	s64 err;

	if (ctx->pos == 0) {
		if (!dir_emit_dot(file, ctx))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		if (!dir_emit_dotdot(file, ctx))
			return 0;
		ctx->pos = 2;
	}
	/* dctx->pos = 2 + slot + 1 after an entry, or 2 + slot while an
	 * entry did not fit. Resume at that slot instead of rescanning 0. */
	start = ctx->pos > 2 ? ctx->pos - 2 : 0;
	err = tmpdskfs_ns_readdir(tmpdskfs_ctx(inode->i_sb), inode->i_ino, start,
				ctx, tmpdskfs_dir_emit);
	return err < 0 ? (int)err : 0;
}

/*
 * Directory entries live in the namespace, which is checkpointed when the
 * mount is cleared; the backing data file holds file contents only. So
 * fsync(dir) cannot make a create/rename durable, and flushing the backing
 * file here would only write back unrelated file data (ext4's directory
 * fsync does not flush file data either). Succeed without doing work, like
 * tmpfs. Without this op vfs_fsync_range() returns EINVAL.
 */
static int tmpdskfs_dir_fsync(struct file *file, loff_t start, loff_t end,
			     int datasync)
{
	(void)file;
	(void)start;
	(void)end;
	(void)datasync;
	return 0;
}

static const struct file_operations tmpdskfs_dir_operations = {
	.iterate_shared = tmpdskfs_iterate_shared,
	.llseek = generic_file_llseek,
	.fsync = tmpdskfs_dir_fsync,
};

/*
 * simple_setattr truncates the page cache but would leave the Rust extent map
 * and the namespace size behind, so an eviction or a later extend could
 * resurrect old data. ftruncate is part of the writable-mmap workflow
 * (linkers size the output before mapping it).
 */
static int tmpdskfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			  struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	u32 ctx = tmpdskfs_ctx(inode->i_sb);
	int err;

	err = setattr_prepare(idmap, dentry, iattr);
	if (err)
		return err;
	if (iattr->ia_valid & ATTR_SIZE) {
		loff_t size = iattr->ia_size;
		loff_t old_size = i_size_read(inode);

		truncate_setsize(inode, size);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		if (S_ISREG(inode->i_mode)) {
			if (tmpdskfs_has_handle(inode))
				tmpdskfs_truncate_file(ctx,
					tmpdskfs_handle(inode),
					inode->i_ino, (u64)size);
			else
				tmpdskfs_ns_set_size(ctx, inode->i_ino, (u64)size);
			if (old_size > size)
				unmap_mapping_range(inode->i_mapping,
						    size & PAGE_MASK, 0, 1);
		}
	}
	setattr_copy(idmap, inode, iattr);
	if (iattr->ia_valid & ATTR_MODE)
		tmpdskfs_ns_set_mode(ctx, inode->i_ino, inode->i_mode & 07777);
	mark_inode_dirty(inode);
	return 0;
}

static const struct inode_operations tmpdskfs_dir_inode_operations = {
	.lookup = tmpdskfs_lookup,
	.create = tmpdskfs_create,
	.tmpfile = tmpdskfs_tmpfile,
	.atomic_open = tmpdskfs_atomic_open,
	.mkdir = tmpdskfs_mkdir,
	.link = tmpdskfs_link,
	.symlink = tmpdskfs_symlink,
	.unlink = tmpdskfs_unlink,
	.rmdir = tmpdskfs_rmdir,
	.rename = tmpdskfs_rename,
	.setattr = simple_setattr,
	.listxattr = tmpdskfs_listxattr,
};

static const struct inode_operations tmpdskfs_file_inode_operations = {
	.setattr = tmpdskfs_setattr,
	.listxattr = tmpdskfs_listxattr,
};

static const struct inode_operations tmpdskfs_symlink_inode_operations = {
	.get_link = tmpdskfs_get_link,
	.listxattr = tmpdskfs_listxattr,
};

/* ---------------- direct image generation ---------------- */

/*
 * Ingest a tar stream straight into the namespace and data path, without
 * creating a VFS inode or dentry per entry. `mount -o build=<tar>` turns an
 * existing directory (`tar -cf - dir`) or a tar artifact into the normal
 * checkpoint image, which is written on unmount. The engine calls are the
 * same ones the VFS bridge uses; only the per-entry VFS layer is skipped.
 */

static u64 tmpdskfs_tar_number(const u8 *p, size_t n)
{
	u64 v = 0;
	size_t i = 0;

	if (n && (p[0] & 0x80)) {	/* GNU base-256 */
		v = p[0] & 0x7f;
		for (i = 1; i < n; i++)
			v = (v << 8) | p[i];
		return v;
	}
	while (i < n && (p[i] == ' ' || p[i] == 0))
		i++;
	for (; i < n && p[i] >= '0' && p[i] <= '7'; i++)
		v = (v << 3) + (p[i] - '0');
	return v;
}

static void tmpdskfs_tar_string(char *dst, size_t cap, const u8 *src, size_t n)
{
	size_t len = strnlen((const char *)src, n);

	if (len >= cap)
		len = cap - 1;
	memcpy(dst, src, len);
	dst[len] = 0;
}

/* Resolve `path` from the root, optionally creating missing directories. */
static u64 tmpdskfs_tar_walk(u32 ctx, const char *path, bool create, u32 mode)
{
	u64 cur = tmpdskfs_ns_root(ctx);
	const char *p = path;

	while (*p == '/')
		p++;
	while (*p) {
		const char *s = p;
		size_t len;
		u64 ino;

		while (*p && *p != '/')
			p++;
		len = p - s;
		while (*p == '/')
			p++;
		if (!len || (len == 1 && s[0] == '.'))
			continue;
		if (len > 255)
			return 0;
		ino = tmpdskfs_ns_lookup(ctx, cur, (const u8 *)s, len);
		if (!ino) {
			s64 r;

			if (!create)
				return 0;
			r = tmpdskfs_ns_create(ctx, cur, (const u8 *)s, len, true,
					     mode);
			if (r < 0)
				return 0;
			ino = (u64)r;
		}
		cur = ino;
	}
	return cur;
}

static int tmpdskfs_tar_split(const char *path, char *parent, size_t pcap,
			    const char **name, size_t *nlen)
{
	const char *slash = strrchr(path, '/');
	size_t plen;

	if (!slash) {
		parent[0] = 0;
		*name = path;
	} else {
		plen = slash - path;
		if (plen >= pcap)
			return -ENAMETOOLONG;
		memcpy(parent, path, plen);
		parent[plen] = 0;
		*name = slash + 1;
	}
	*nlen = strlen(*name);
	return *nlen ? 0 : -EINVAL;
}

#define TMPDSKFS_TAR_BYTES 65536

/* The mount is private until ingest succeeds. Reuse its input buffer to
 * assemble adjacent payloads, keeping the existing per-file disk offsets. */
struct tmpdskfs_tar_batch {
	u8 *buf;
	u64 start;
	size_t used;
};

static int tmpdskfs_tar_flush(u32 ctx, struct tmpdskfs_tar_batch *b)
{
	ssize_t n;

	if (!b->used)
		return 0;
	n = tmpdskfs_backing_write_kbuf(tmpdskfs_mount_of(ctx), b->start,
				       b->buf, b->used);
	if (n != (ssize_t)b->used)
		return n < 0 ? (int)n : -EIO;
	b->used = 0;
	return 0;
}

static int tmpdskfs_tar_file(u32 ctx, const char *path, u32 mode, u64 size,
			   struct file *f, loff_t *pos, struct tmpdskfs_tar_batch *b)
{
	char parent[512];
	const char *name;
	size_t nlen;
	u64 dir, ino, done = 0;
	s64 r;
	u32 h;

	r = tmpdskfs_tar_split(path, parent, sizeof(parent), &name, &nlen);
	if (r)
		return r;
	dir = tmpdskfs_tar_walk(ctx, parent, true, 0755);
	if (!dir)
		return -ENOENT;
	r = tmpdskfs_ns_create(ctx, dir, (const u8 *)name, nlen, false, mode);
	if (r < 0)
		return (int)r;
	ino = (u64)r;
	h = tmpdskfs_new_file(ctx);
	if (h == TMPDSKFS_NO_HANDLE)
		return -ENOMEM;
	r = tmpdskfs_ns_set_aux(ctx, ino, (u64)h + 1);
	if (r)
		return (int)r;
	if (size && size <= TMPDSKFS_TAR_BYTES) {
		u64 off, len;
		u32 count = 0;
		u8 fresh;
		size_t at = ALIGN(b->used, 8);

		/* A newly created handle has no extents. No other writer is
		 * visible. At most seven padding bytes separate packed runs. */
		r = tmpdskfs_write_prepare(ctx, h, 0, size, &off, &len, &fresh,
					   1, &count, NULL);
		if (r < 0)
			return (int)r;
		if (count != 1 || !fresh || len != size)
			return -EIO;
		if (b->used && (off != b->start + at ||
				at + size > TMPDSKFS_TAR_BYTES)) {
			r = tmpdskfs_tar_flush(ctx, b);
			if (r)
				return (int)r;
			at = 0;
		}
		if (!b->used)
			b->start = off;
		memset(b->buf + b->used, 0, at - b->used);
		while (done < size) {
			ssize_t n = kernel_read(f, b->buf + at + done, size - done, pos);

			if (n <= 0)
				return -EIO;
			done += n;
		}
		b->used = at + size;
		*pos += (512 - size % 512) % 512;
		/* This also sets the file size. A failed flush cancels mount
		 * and destroys the entire private context before publication. */
		return (int)tmpdskfs_write_commit(ctx, h, ino, 0, off, size);
	}
	if (size) {
		r = tmpdskfs_tar_flush(ctx, b);
		if (r)
			return (int)r;
	}
	while (done < size) {
		size_t want = min_t(u64, size - done, TMPDSKFS_TAR_BYTES);
		ssize_t got = kernel_read(f, b->buf, want, pos);
		ssize_t w;

		if (got <= 0)
			return -EIO;
		w = tmpdskfs_write_kbuf_direct(tmpdskfs_mount_of(ctx), ctx, h, ino,
					     done, b->buf, got);
		if (w != got)
			return -EIO;
		done += got;
	}
	*pos += (loff_t)((512 - size % 512) % 512);
	tmpdskfs_ns_set_size(ctx, ino, size);
	return 0;
}

static int tmpdskfs_tar_symlink(u32 ctx, const char *path, u32 mode,
			      const char *target)
{
	char parent[512];
	const char *name;
	size_t nlen, tlen = strlen(target);
	u64 dir, ino;
	s64 r;
	u32 h;

	r = tmpdskfs_tar_split(path, parent, sizeof(parent), &name, &nlen);
	if (r)
		return r;
	dir = tmpdskfs_tar_walk(ctx, parent, true, 0755);
	if (!dir)
		return -ENOENT;
	r = tmpdskfs_ns_symlink(ctx, dir, (const u8 *)name, nlen);
	if (r < 0)
		return (int)r;
	ino = (u64)r;
	tmpdskfs_ns_set_mode(ctx, ino, mode ? mode : 0777);
	h = tmpdskfs_new_file(ctx);
	if (h == TMPDSKFS_NO_HANDLE)
		return -ENOMEM;
	r = tmpdskfs_ns_set_aux(ctx, ino, (u64)h + 1);
	if (r)
		return (int)r;
	if (tmpdskfs_write_kbuf_direct(tmpdskfs_mount_of(ctx), ctx, h, ino, 0,
				     target, tlen) != (ssize_t)tlen)
		return -EIO;
	tmpdskfs_ns_set_size(ctx, ino, tlen);
	return 0;
}

static int tmpdskfs_tar_hardlink(u32 ctx, const char *path, const char *target)
{
	char parent[512];
	const char *name;
	size_t nlen;
	u64 dir, ino;
	s64 r;

	r = tmpdskfs_tar_split(path, parent, sizeof(parent), &name, &nlen);
	if (r)
		return r;
	dir = tmpdskfs_tar_walk(ctx, parent, true, 0755);
	if (!dir)
		return -ENOENT;
	ino = tmpdskfs_tar_walk(ctx, target, false, 0);
	if (!ino)
		return -ENOENT;
	return (int)tmpdskfs_ns_link(ctx, dir, (const u8 *)name, nlen, ino);
}

static int tmpdskfs_ingest_tar(u32 ctx, const char *tar_path)
{
	struct file *f;
	struct tmpdskfs_tar_batch batch = {};
	u8 *hdr;
	char *longname = NULL, *longlink = NULL;
	loff_t pos = 0;
	int err = 0;

	f = filp_open(tar_path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	hdr = kmalloc(512, GFP_KERNEL);
	batch.buf = kmalloc(TMPDSKFS_TAR_BYTES, GFP_KERNEL);
	if (!hdr || !batch.buf) {
		err = -ENOMEM;
		goto out;
	}
	for (;;) {
		char path[512], link[512], *p;
		u64 size, mode, pad;
		char type;
		ssize_t n = kernel_read(f, hdr, 512, &pos);

		if (n != 512 || hdr[0] == 0)
			break;
		size = tmpdskfs_tar_number(hdr + 124, 12);
		pad = (512 - size % 512) % 512;
		type = (char)hdr[156];
		if (type == 'L' || type == 'K') {
			char **slot = type == 'L' ? &longname : &longlink;

			err = tmpdskfs_tar_flush(ctx, &batch);
			if (err)
				break;
			kfree(*slot);
			*slot = NULL;
			if (size && size < TMPDSKFS_TAR_BYTES) {
				if (kernel_read(f, batch.buf, size, &pos) != (ssize_t)size) {
					err = -EIO;
					break;
				}
				*slot = kstrndup((char *)batch.buf, size, GFP_KERNEL);
				if (!*slot) {
					err = -ENOMEM;
					break;
				}
			} else {
				pos += size;
			}
			pos += pad;
			continue;
		}
		if (type == 'x' || type == 'g' || type == 'X') {
			pos += size + pad;
			continue;
		}
		if (longname) {
			tmpdskfs_tar_string(path, sizeof(path), (const u8 *)longname,
					  strlen(longname));
		} else if (hdr[345]) {
			scnprintf(path, sizeof(path), "%s/%s", hdr + 345, hdr);
		} else {
			tmpdskfs_tar_string(path, sizeof(path), hdr, 100);
		}
		if (longlink)
			tmpdskfs_tar_string(link, sizeof(link), (const u8 *)longlink,
					  strlen(longlink));
		else
			tmpdskfs_tar_string(link, sizeof(link), hdr + 157, 100);
		kfree(longname);
		longname = NULL;
		kfree(longlink);
		longlink = NULL;

		p = path;
		while (p[0] == '.' && p[1] == '/')
			p += 2;
		while (p[0] == '/')
			p++;
		if (!p[0]) {
			pos += size + pad;
			continue;
		}
		mode = tmpdskfs_tar_number(hdr + 100, 8) & 07777;
		if (type == '5' || (type == '0' && p[strlen(p) - 1] == '/')) {
			tmpdskfs_tar_walk(ctx, p, true, mode);
			pos += size + pad;
		} else if (type == '0' || type == 0 || type == '7') {
			err = tmpdskfs_tar_file(ctx, p, mode, size, f, &pos, &batch);
			if (err)
				break;
		} else if (type == '2') {
			err = tmpdskfs_tar_flush(ctx, &batch);
			if (err)
				break;
			err = tmpdskfs_tar_symlink(ctx, p, mode, link);
			if (err)
				break;
			pos += size + pad;
		} else if (type == '1') {
			err = tmpdskfs_tar_hardlink(ctx, p, link);
			if (err)
				break;
			pos += size + pad;
		} else {
			pos += size + pad;
		}
	}
	if (!err)
		err = tmpdskfs_tar_flush(ctx, &batch);
out:
	kfree(hdr);
	kfree(batch.buf);
	kfree(longname);
	kfree(longlink);
	filp_close(f, NULL);
	return err;
}

/* ---------------- mount ---------------- */

static void tmpdskfs_remove_private(struct tmpdskfs_mount *m)
{
	struct tmpdskfs_backend *be = m ? m->be : NULL;
	struct path path;

	if (!be)
		return;
	if (be->priv) {
		filp_close(be->priv, NULL);
		be->priv = NULL;
	}
	if (!be->priv_path)
		return;
	if (!kern_path(be->priv_path, 0, &path)) {
		struct inode *dir = d_inode(path.dentry->d_parent);

		inode_lock_nested(dir, I_MUTEX_PARENT);
		if (d_really_is_positive(path.dentry))
			vfs_unlink(mnt_idmap(path.mnt), dir, path.dentry, NULL);
		inode_unlock(dir);
		path_put(&path);
	}
	kfree(be->priv_path);
	be->priv_path = NULL;
}

/*
 * Workspace lifecycle: Allocate/Restore/Clone are mounts; Clear is the
 * logical detach in put_super; Release is the physical teardown. With
 * tmpdskfs_defer_release, Clear only moves the mount to a retired list (O(1))
 * and a kthread does the file-proportional or chunk-proportional work later.
 */
static LIST_HEAD(tmpdskfs_retired);
static DEFINE_MUTEX(tmpdskfs_retired_lock);
static DECLARE_WAIT_QUEUE_HEAD(tmpdskfs_release_wait);
static struct task_struct *tmpdskfs_release_task;

static unsigned int tmpdskfs_defer_release;
module_param(tmpdskfs_defer_release, uint, 0644);
MODULE_PARM_DESC(tmpdskfs_defer_release, "defer physical workspace release");
static unsigned int tmpdskfs_release_delay_ms;
module_param(tmpdskfs_release_delay_ms, uint, 0644);
MODULE_PARM_DESC(tmpdskfs_release_delay_ms, "delay before deferred release");
static unsigned long tmpdskfs_release_pending;
module_param(tmpdskfs_release_pending, ulong, 0444);
static unsigned long long tmpdskfs_release_total_ns;
module_param(tmpdskfs_release_total_ns, ullong, 0444);
static unsigned long long tmpdskfs_release_last_ns;
module_param(tmpdskfs_release_last_ns, ullong, 0444);
static unsigned long long tmpdskfs_clear_total_ns;
module_param(tmpdskfs_clear_total_ns, ullong, 0444);
static unsigned long long tmpdskfs_clear_last_ns;
module_param(tmpdskfs_clear_last_ns, ullong, 0444);

static int tmpdskfs_live_ctx_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE, "%u\n", tmpdskfs_ctx_live());
}

static const struct kernel_param_ops tmpdskfs_live_ctx_ops = {
	.get = tmpdskfs_live_ctx_get,
};

module_param_cb(tmpdskfs_live_ctx, &tmpdskfs_live_ctx_ops, NULL, 0444);
MODULE_PARM_DESC(tmpdskfs_live_ctx, "live mount contexts in the fixed table");

static void tmpdskfs_release_one(struct tmpdskfs_mount *m)
{
	u64 t0 = ktime_get_ns();
	u64 dur;

	tmpdskfs_ctx_destroy(m->ctx);
	tmpdskfs_remove_private(m);
	tmpdskfs_be_destroy(m);
	tmpdskfs_detach_image(m->clone);
	mutex_lock(&tmpdskfs_global_lock);
	tmpdskfs_reserved[m->ctx] = false;
	mutex_unlock(&tmpdskfs_global_lock);
	kfree(m);
	dur = ktime_get_ns() - t0;
	mutex_lock(&tmpdskfs_retired_lock);
	WRITE_ONCE(tmpdskfs_release_pending, tmpdskfs_release_pending - 1);
	WRITE_ONCE(tmpdskfs_release_last_ns, dur);
	WRITE_ONCE(tmpdskfs_release_total_ns, tmpdskfs_release_total_ns + dur);
	mutex_unlock(&tmpdskfs_retired_lock);
}

static int tmpdskfs_ensure_release_thread(void);

static int tmpdskfs_release_thread(void *unused)
{
	(void)unused;
	while (!kthread_should_stop()) {
		struct tmpdskfs_mount *m;
		bool empty;

		wait_event(tmpdskfs_release_wait,
			   kthread_should_stop() ||
				   !list_empty(&tmpdskfs_retired));
		if (kthread_should_stop() && list_empty(&tmpdskfs_retired))
			break;
		if (tmpdskfs_release_delay_ms)
			msleep(tmpdskfs_release_delay_ms);
		mutex_lock(&tmpdskfs_retired_lock);
		empty = list_empty(&tmpdskfs_retired);
		m = empty ? NULL : list_first_entry(&tmpdskfs_retired,
						    struct tmpdskfs_mount, node);
		if (m)
			list_del(&m->node);
		mutex_unlock(&tmpdskfs_retired_lock);
		if (m)
			tmpdskfs_release_one(m);
	}
	return 0;
}

static void tmpdskfs_put_super(struct super_block *sb)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;
	u64 t0 = ktime_get_ns();

	if (!m)
		return;
	/* All upper inodes have been evicted; no new hints can be queued. */
	if (m->pipeline)
		disable_work_sync(&m->submit_work);
	if (!m->clone)
		tmpdskfs_save_checkpoint(m->ctx);
	if (tmpdskfs_defer_release) {
		if (!tmpdskfs_ensure_release_thread()) {
			sb->s_fs_info = NULL;
			mutex_lock(&tmpdskfs_global_lock);
			tmpdskfs_mounts[m->ctx] = NULL;
			tmpdskfs_reserved[m->ctx] = true;
			mutex_unlock(&tmpdskfs_global_lock);
			mutex_lock(&tmpdskfs_retired_lock);
			list_add_tail(&m->node, &tmpdskfs_retired);
			WRITE_ONCE(tmpdskfs_release_pending,
				   tmpdskfs_release_pending + 1);
			{
				u64 dur = ktime_get_ns() - t0;

				WRITE_ONCE(tmpdskfs_clear_last_ns, dur);
				WRITE_ONCE(tmpdskfs_clear_total_ns,
					   tmpdskfs_clear_total_ns + dur);
				pr_info("tmpdskfs: cleared ctx=%d in %llu ns (release deferred)\n",
					m->ctx, dur);
			}
			mutex_unlock(&tmpdskfs_retired_lock);
			wake_up(&tmpdskfs_release_wait);
			return;
		}
		pr_warn("tmpdskfs: deferred release worker unavailable; releasing synchronously\n");
	}
	tmpdskfs_ctx_destroy(m->ctx);
	mutex_lock(&tmpdskfs_global_lock);
	tmpdskfs_mounts[m->ctx] = NULL;
	mutex_unlock(&tmpdskfs_global_lock);
	tmpdskfs_remove_private(m);
	tmpdskfs_be_destroy(m);
	tmpdskfs_detach_image(m->clone);
	sb->s_fs_info = NULL;
	kfree(m);
	{
		u64 dur = ktime_get_ns() - t0;

		mutex_lock(&tmpdskfs_retired_lock);
		WRITE_ONCE(tmpdskfs_clear_last_ns, dur);
		WRITE_ONCE(tmpdskfs_clear_total_ns, tmpdskfs_clear_total_ns + dur);
		mutex_unlock(&tmpdskfs_retired_lock);
	}
}

/*
 * All workspace bytes live in one backing file, so capacity and free space
 * are the writable backing file's host filesystem. simple_statfs reported
 * zero blocks, which made df say 0 used / 0 available and could make tools
 * that check free space refuse to run. Only the block size is rescaled to
 * this superblock's PAGE_SIZE.
 */
static int tmpdskfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct tmpdskfs_mount *m = sb->s_fs_info;
	struct file *f = tmpdskfs_file_for(m, m ? m->clone : false);
	struct kstatfs st;
	int err;

	if (!f)
		return -EIO;
	err = vfs_statfs(&f->f_path, &st);
	if (err)
		return err;
	memset(buf, 0, sizeof(*buf));
	buf->f_type = sb->s_magic;
	buf->f_bsize = sb->s_blocksize;
	buf->f_frsize = sb->s_blocksize;
	if (m->raw_limit) {
		buf->f_blocks = m->raw_limit >> PAGE_SHIFT;
		buf->f_bfree = tmpdskfs_raw_free(m->ctx) >> PAGE_SHIFT;
		buf->f_bavail = buf->f_bfree;
	} else if ((unsigned long)st.f_bsize == sb->s_blocksize) {
		buf->f_blocks = st.f_blocks;
		buf->f_bfree = st.f_bfree;
		buf->f_bavail = st.f_bavail;
	} else {
		buf->f_blocks = mul_u64_u32_div(st.f_blocks, (u32)st.f_bsize,
					       (u32)sb->s_blocksize);
		buf->f_bfree = mul_u64_u32_div(st.f_bfree, (u32)st.f_bsize,
					      (u32)sb->s_blocksize);
		buf->f_bavail = mul_u64_u32_div(st.f_bavail, (u32)st.f_bsize,
					       (u32)sb->s_blocksize);
	}
	buf->f_files = st.f_files;
	buf->f_ffree = st.f_ffree;
	buf->f_fsid = st.f_fsid;
	buf->f_namelen = 255;
	return 0;
}

/* On final disposable detach, shrink_dcache_for_umount() drops most last
 * references. Evict there instead of caching the inode for the following
 * sync and eviction passes. A lazy detach with open files is still active. */
static int tmpdskfs_drop_inode(struct inode *inode)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;

	return inode_generic_drop(inode) || (m && READ_ONCE(m->disposing));
}

static const struct super_operations tmpdskfs_super_operations = {
	.statfs = tmpdskfs_statfs,
	.drop_inode = tmpdskfs_drop_inode,
	.evict_inode = tmpdskfs_evict_inode,
	.put_super = tmpdskfs_put_super,
};

static int tmpdskfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct tmpdskfs_fs_context *fctx = fc->fs_private;
	const char *build = fctx ? fctx->build_path : NULL;
	struct tmpdskfs_mount *m;
	struct inode *inode;
	bool clone = false;
	int err, ctx = -1;

	if (!fc->source)
		return -EINVAL;
	/*
	 * A nodev superblock starts with s_blocksize_bits = 0, so
	 * i_blkbits (and thus st_blksize from generic_fillattr) would be 1.
	 * Callers that size their I/O by st_blksize then issue tiny reads.
	 */
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	/* alloc_super defaults to MAX_NON_LFS (2 GiB); the data path is u64 and
	 * the backing file is sparse, so only actual allocation is bounded. */
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_magic = TMPDSKFS_MAGIC;
	sb->s_xattr = tmpdskfs_xattr_handlers;
	/* alloc_super defaults to 1 s; keep full nanosecond timestamps. */
	sb->s_time_gran = 1;
	/*
	 * A nodev superblock otherwise gets noop_backing_dev_info, whose
	 * capabilities lack BDI_CAP_WRITEBACK. mapping_can_writeback() would
	 * then be false and the kernel would never call a_ops->writepages:
	 * dirty mmap pages would never reach the data path.
	 */
	err = super_setup_bdi(sb);
	if (err)
		return err;
	sb->s_op = &tmpdskfs_super_operations;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->fsync_noop = fctx && fctx->fsync_noop;
	m->large_folios = fctx && fctx->large_folios;
	m->fsync_full = fctx && fctx->fsync_full;
	mutex_init(&m->direct_lock);
	sb->s_fs_info = m;

	err = tmpdskfs_attach_image(&clone);
	if (err)
		goto fail_mount;
	m->clone = clone;

	if (clone && build) {
		pr_info("tmpdskfs: build= needs a mount without a checkpoint\n");
		err = -EINVAL;
		goto fail_image;
	}

	err = tmpdskfs_be_open(m, fc, clone);
	if (err) {
		pr_info("tmpdskfs: backend open failed: %d\n", err);
		goto fail_image;
	}

	if (!tmpdskfs_ckpt && !clone && S_ISREG(file_inode(m->be->base)->i_mode)) {
		m->fsync_writeback = !m->fsync_full;
		m->disposable = fctx && fctx->disposable;
		m->pipeline = m->disposable && fctx->pipeline;
		if (m->pipeline)
			INIT_WORK(&m->submit_work, tmpdskfs_submit_work);
	}

	mutex_lock(&tmpdskfs_global_lock);
	for (ctx = 0; ctx < TMPDSKFS_MAX_CTX; ctx++)
		if (!tmpdskfs_mounts[ctx] && !tmpdskfs_reserved[ctx])
			break;
	if (ctx < TMPDSKFS_MAX_CTX) {
		m->ctx = ctx;
		WRITE_ONCE(tmpdskfs_mounts[ctx], m);
	}
	mutex_unlock(&tmpdskfs_global_lock);
	if (ctx >= TMPDSKFS_MAX_CTX) {
		pr_info("tmpdskfs: context table full (%d)\n", TMPDSKFS_MAX_CTX);
		err = -ENOMEM;
		goto fail_backend;
	}

	if (!tmpdskfs_ctx_create(m->ctx, clone, m->raw_limit)) {
		err = -ENOMEM;
		goto fail_ctx;
	}
	if (clone) {
		u32 code = tmpdskfs_restore(m->ctx, tmpdskfs_image, tmpdskfs_image_len);

		if (code) {
			pr_info("tmpdskfs: checkpoint restore failed: %u\n", code);
			err = -EINVAL;
			goto fail_created;
		}
	}
	if (build) {
		err = tmpdskfs_ingest_tar(m->ctx, build);
		if (err) {
			pr_info("tmpdskfs: tar ingest failed: %d\n", err);
			goto fail_created;
		}
	}
	inode = tmpdskfs_iget(sb, tmpdskfs_ns_root(m->ctx));
	if (IS_ERR(inode)) {
		err = PTR_ERR(inode);
		goto fail_created;
	}
	sb->s_root = d_make_root(inode);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto fail_created;
	}
	pr_info("tmpdskfs: mounted ctx=%d clone=%d image=%zu\n",
		m->ctx, clone, tmpdskfs_image_len);
	return 0;

fail_created:
	tmpdskfs_ctx_destroy(m->ctx);
fail_ctx:
	mutex_lock(&tmpdskfs_global_lock);
	tmpdskfs_mounts[m->ctx] = NULL;
	mutex_unlock(&tmpdskfs_global_lock);
fail_backend:
	tmpdskfs_remove_private(m);
	tmpdskfs_be_destroy(m);
fail_image:
	tmpdskfs_detach_image(clone);
fail_mount:
	sb->s_fs_info = NULL;
	kfree(m);
	return err;
}

static int tmpdskfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, tmpdskfs_fill_super);
}

static int tmpdskfs_parse_monolithic(struct fs_context *fc, void *data)
{
	struct tmpdskfs_fs_context *fctx = fc->fs_private;
	char *opts, *p, *next;

	if (!data || !fctx)
		return 0;
	opts = kstrdup(data, GFP_KERNEL);
	if (!opts)
		return -ENOMEM;
	for (p = opts; p && *p; p = next) {
		next = strchr(p, ',');
		if (next)
			*next++ = 0;
		if (!strncmp(p, "build=", 6) || !strncmp(p, "build_tar=", 10)) {
			char *v = kstrdup(strchr(p, '=') + 1, GFP_KERNEL);

			if (!v) {
				kfree(opts);
				return -ENOMEM;
			}
			kfree(fctx->build_path);
			fctx->build_path = v;
		} else if (!strcmp(p, "overwrite") || !strcmp(p, "force")) {
			fctx->overwrite = true;
		} else if (!strcmp(p, "disposable")) {
			fctx->disposable = true;
		} else if (!strcmp(p, "pipeline")) {
			fctx->pipeline = true;
		} else if (!strcmp(p, "large_folios")) {
			fctx->large_folios = true;
		} else if (!strcmp(p, "fsync_noop") || !strcmp(p, "no_sync")) {
			fctx->fsync_noop = true;
		} else if (!strcmp(p, "fsync_full")) {
			fctx->fsync_full = true;
		} else if (strchr(p, '=')) {
			pr_info("tmpdskfs: ignoring unsupported option '%s'\n", p);
		}
	}
	kfree(opts);
	return fctx->fsync_noop && fctx->fsync_full ? -EINVAL : 0;
}

static void tmpdskfs_free_fs_context(struct fs_context *fc)
{
	struct tmpdskfs_fs_context *fctx = fc->fs_private;

	if (!fctx)
		return;
	kfree(fctx->build_path);
	kfree(fctx);
	fc->fs_private = NULL;
}

static const struct fs_context_operations tmpdskfs_context_ops = {
	.parse_monolithic = tmpdskfs_parse_monolithic,
	.get_tree = tmpdskfs_get_tree,
	.free = tmpdskfs_free_fs_context,
};

static int tmpdskfs_init_fs_context(struct fs_context *fc)
{
	struct tmpdskfs_fs_context *fctx = kzalloc(sizeof(*fctx), GFP_KERNEL);

	if (!fctx)
		return -ENOMEM;
	fc->fs_private = fctx;
	fc->ops = &tmpdskfs_context_ops;
	return 0;
}

static void tmpdskfs_kill_sb(struct super_block *sb)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;

	/* Last active reference only, including after a lazy unmount. */
	if (sb->s_root && m && m->disposable)
		WRITE_ONCE(m->disposing, true);
	kill_anon_super(sb);
}

static struct file_system_type tmpdskfs_fs_type = {
	.owner = THIS_MODULE,
	.name = "tmpdskfs",
	.init_fs_context = tmpdskfs_init_fs_context,
	.kill_sb = tmpdskfs_kill_sb,
};

/* Start the deferred-release worker only when a mount actually defers
 * Clear. Normal CI/Agent mounts release synchronously and do not need a
 * module-lifetime kthread. */
static int tmpdskfs_ensure_release_thread(void)
{
	int err = 0;

	mutex_lock(&tmpdskfs_retired_lock);
	if (!tmpdskfs_release_task) {
		struct task_struct *t = kthread_run(tmpdskfs_release_thread, NULL,
						    "tmpdskfs-release");

		if (IS_ERR(t)) {
			err = PTR_ERR(t);
		} else {
			tmpdskfs_release_task = t;
		}
	}
	mutex_unlock(&tmpdskfs_retired_lock);
	return err;
}

static int __init tmpdskfs_module_init(void)
{
	int ret, i;
	u64 ctx_size = tmpdskfs_ctx_size();
	u64 ctx_max = tmpdskfs_ctx_max();

	for (i = 0; i < TMPDSKFS_MAX_CTX; i++)
		mutex_init(&tmpdskfs_ctx_locks[i]);
	ret = register_filesystem(&tmpdskfs_fs_type);
	if (ret)
		return ret;
	pr_info("tmpdskfs: registered ctx_size=%llu max=%llu prealloc_bytes=%llu\n",
		ctx_size, ctx_max, ctx_size * ctx_max);
	return 0;
}

static void __exit tmpdskfs_module_exit(void)
{
	unregister_filesystem(&tmpdskfs_fs_type);
	if (tmpdskfs_release_task) {
		kthread_stop(tmpdskfs_release_task);
		tmpdskfs_release_task = NULL;
	}
	/*
	 * The worker exits on kthread_stop before draining a backlog, and
	 * retired mounts no longer hold a module reference. Release whatever
	 * is left so rmmod does not leak contexts, private backing files or
	 * image references.
	 */
	for (;;) {
		struct tmpdskfs_mount *m;

		mutex_lock(&tmpdskfs_retired_lock);
		m = list_first_entry_or_null(&tmpdskfs_retired,
					     struct tmpdskfs_mount, node);
		if (m)
			list_del(&m->node);
		mutex_unlock(&tmpdskfs_retired_lock);
		if (!m)
			break;
		tmpdskfs_release_one(m);
	}
	tmpdskfs_exit();
	mutex_lock(&tmpdskfs_global_lock);
	if (tmpdskfs_image) {
		vfree(tmpdskfs_image);
		tmpdskfs_image = NULL;
		tmpdskfs_image_len = 0;
	}
	mutex_unlock(&tmpdskfs_global_lock);
	WARN_ON_ONCE(atomic_read(&tmpdskfs_live_chunks));
	pr_info("tmpdskfs: unregistered\n");
}

module_init(tmpdskfs_module_init);
module_exit(tmpdskfs_module_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("minimal VFS shim over a freestanding Rust namespace and data path");
MODULE_INFO(tmpdskfs_fs_rev, "1");
