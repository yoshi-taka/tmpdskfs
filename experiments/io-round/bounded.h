/* Only disposable regular-file mounts of this benchmark binary can opt in.
 * A slot is charged before allocating, including pending copies and drains.
 * Overflow uses the unmodified folio path, not an unbounded private store. */
static unsigned int slots;
module_param(slots, uint, 0444);
static bool hold;
module_param(hold, bool, 0444);
static unsigned long early, deferred;
module_param(early, ulong, 0444);
module_param(deferred, ulong, 0444);
static bool ci_defer(struct inode *in)
{
	if (!in->i_nlink)
		return true;
	if (tmpdskfs_stats_enabled) {
		if (hold)
			deferred++;
		else
			early++;
	}
	return hold;
}
static unsigned long accepted, overflow, drops, retries;
module_param(accepted, ulong, 0444);
module_param(overflow, ulong, 0444);
module_param(drops, ulong, 0444);
module_param(retries, ulong, 0444);
static bool ci_claim(struct inode *in)
{
	struct tmpdskfs_mount *m = in->i_sb->s_fs_info;
	bool ok;
	if (!m->pending || !in->i_nlink)
		return false;
	spin_lock(&m->pending_lock);
	ok = m->charged < slots;
	if (ok)
		m->charged++;
	else if (tmpdskfs_stats_enabled)
		overflow++;
	spin_unlock(&m->pending_lock);
	return ok;
}
static void ci_cancel(struct inode *in, void *bytes)
{
	struct tmpdskfs_mount *m = in->i_sb->s_fs_info;
	kfree(bytes);
	spin_lock(&m->pending_lock);
	m->charged--;
	spin_unlock(&m->pending_lock);
}
static void ci_enqueue(struct inode *in)
{
	struct tmpdskfs_mount *m = in->i_sb->s_fs_info;
	ihold(in);
	spin_lock(&m->pending_lock);
	m->pending[m->count++] = in;
	if (tmpdskfs_stats_enabled)
		accepted++;
	spin_unlock(&m->pending_lock);
}
