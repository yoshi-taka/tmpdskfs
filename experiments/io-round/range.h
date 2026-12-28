/* Private research module, regular upper folios throughout. The hints
 * are dispensable: eviction cancels a weak pointer and no hint pins data. */
#define RANGE_MAX 16384
static bool active = true;
module_param(active, bool, 0444);
static unsigned int threshold = 32;
module_param(threshold, uint, 0444);
static unsigned long passes, visits, canceled;
module_param(passes, ulong, 0444);
module_param(visits, ulong, 0444);
module_param(canceled, ulong, 0444);

static void range_hint(struct inode *in)
{
	struct tmpdskfs_mount *m = in->i_sb->s_fs_info;
	struct address_space *map = in->i_mapping;
	if (!m->hints || m->clone || tmpdskfs_ckpt || m->large_folios ||
	    tmpdskfs_skip_sync(m) || !S_ISREG(file_inode(m->be->base)->i_mode))
		return;
	spin_lock(&m->hints_lock);
	if (!map->i_private_data && m->tail < RANGE_MAX) {
		m->hints[m->tail++] = in;
		map->i_private_data = (void *)(unsigned long)m->tail;
	}
	spin_unlock(&m->hints_lock);
}

static void range_forget(struct tmpdskfs_mount *m, struct inode *in)
{
	unsigned long slot;
	if (!m->hints)
		return;
	spin_lock(&m->hints_lock);
	slot = (unsigned long)in->i_mapping->i_private_data;
	if (slot && slot <= m->tail && m->hints[slot-1] == in) {
		m->hints[slot-1] = NULL;
		if (tmpdskfs_stats_enabled)
			canceled++;
		while (m->tail && !m->hints[m->tail-1])
			m->tail--;
	}
	in->i_mapping->i_private_data = NULL;
	spin_unlock(&m->hints_lock);
}

#define RANGE_ONLY
#include "pack.h"

/* Called before writeback_iter. No wbc iterator or state crosses mappings.
 * The current inode is already pinned by I_SYNC; never iput it here. */
static void range_batch(struct tmpdskfs_mount *m, struct inode *owner,
			struct writeback_control *wbc)
{
	struct pack *p;
	struct inode **items;
	unsigned int i, n = 0, cap;
	int err = 0;
	if (!m->hints || READ_ONCE(m->tail) < max(2U, threshold) ||
	    !mutex_trylock(&m->batching))
		return;
	cap = min_t(long, RANGE_MAX, wbc->nr_to_write);
	if (cap < 2)
		goto unlock;
	p = kvzalloc(sizeof(*p), GFP_NOFS | __GFP_ACCOUNT);
	items = kvmalloc_array(cap, sizeof(*items), GFP_NOFS | __GFP_ACCOUNT);
	if (!p || !items)
		goto out;
	spin_lock(&m->hints_lock);
	while (m->tail && n < cap) {
		struct inode *in = m->hints[--m->tail];
		if (!in)
			continue;
		in->i_mapping->i_private_data = NULL;
		if (in == owner || igrab(in))
			items[n++] = in;
	}
	spin_unlock(&m->hints_lock);
	if (tmpdskfs_stats_enabled) {
		passes++;
		visits += n;
	}
	for (i = n; i && !err; i--)
		err = collect_one(m, p, items[i-1]);
	if (!err)
		drain_pack(m, p);
	/* Failures leave redirtied folios and errors on their own mappings.
	 * The ordinary callback still handles the caller's dirty pages. */
	wbc->nr_to_write -= p->started;
	for (i = 0; i < n; i++)
		if (items[i] != owner)
			iput(items[i]);
out:
	kvfree(items);
	kvfree(p);
unlock:
	mutex_unlock(&m->batching);
}
