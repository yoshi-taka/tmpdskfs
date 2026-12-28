#define RANGE_ONLY
#define TINY_PACK
#define tiny_free kfree
static const bool lean;
#include "pack.h"
/* Only the data stored in small buffers should be collected. After
 * promotion/early fsync the slot is harmless and released at this barrier.
 * Test contract: syncfs after writers stop, no concurrent same-file edits. */
static int ci_sync(struct super_block *sb, int wait)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;
	struct inode **v;
	struct pack *p;
	unsigned int i, n, left = 0;
	int err = 0;
	if (!wait || !m || !m->pending || !READ_ONCE(m->count) || m->disposing)
		return 0;
	mutex_lock(&m->drain_lock);
	p = kvzalloc(sizeof(*p), GFP_KERNEL_ACCOUNT);
	v = kvmalloc_array(slots, sizeof(*v), GFP_KERNEL_ACCOUNT);
	if (!p || !v) {
		err = -ENOMEM;
		goto out;
	}
	spin_lock(&m->pending_lock);
	n = m->count;
	memcpy(v, m->pending, n * sizeof(*v));
	m->count = 0;
	spin_unlock(&m->pending_lock);
	for (i = 0; i < n && !err; i++)
		if (READ_ONCE(v[i]->i_mapping->i_private_data))
			err = collect_one(m, p, v[i]);
	if (!err)
		err = drain_pack(m, p);
	for (i = 0; i < n; i++) {
		struct inode *in = v[i];
		if (in->i_nlink && READ_ONCE(in->i_mapping->i_private_data)) {
			if (!err)
				err = tiny_flush(in);
			if (err) {
				v[left++] = in;
				continue;
			}
		}
		iput(in);
	}
	spin_lock(&m->pending_lock);
	m->charged -= n - left;
	memcpy(m->pending + m->count, v, left * sizeof(*v));
	m->count += left;
	if (tmpdskfs_stats_enabled)
		retries += left;
	spin_unlock(&m->pending_lock);
out:
	kvfree(v);
	kvfree(p);
	mutex_unlock(&m->drain_lock);
	return err;
}

/* The disposable mount has no remaining users; never force data to disk
 * just to release a pin. Linux evicts the unpinned inodes on shutdown. */
static void ci_discard(struct tmpdskfs_mount *m)
{
	while (m->count) {
		struct inode *in = m->pending[--m->count];
		if (tmpdskfs_stats_enabled && in->i_mapping->i_private_data)
			drops++;
		iput(in);
	}
}
