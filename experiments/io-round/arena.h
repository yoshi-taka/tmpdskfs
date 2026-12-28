#define TINY_PACK
static bool indexed, quiet, lean;
module_param(indexed, bool, 0444);
module_param(quiet, bool, 0444);
module_param(lean, bool, 0444);
#define SLOTS 16384
/* Dedicated private test mount. A pin protects each queued inode until
 * sync, including an unlinked inode. Overflow retains normal writeback. */
static void note_tiny(struct inode *in)
{
	struct tmpdskfs_mount *m = in->i_sb->s_fs_info;
	bool queued = false;
	if (m->pending) {
		spin_lock(&m->pending_lock);
		if (m->count < SLOTS) {
			ihold(in);
			m->pending[m->count++] = in;
			queued = true;
		}
		spin_unlock(&m->pending_lock);
	}
	if (!quiet || !queued)
		mark_inode_dirty(in);
}
static bool arena;
module_param(arena, bool, 0444);
static void tiny_free(void *ptr)
{
	if (!arena)
		kfree(ptr);
	else if (ptr)
		put_page(virt_to_head_page(ptr));
}
static void *tiny_alloc(struct inode *inode, size_t len)
{
	struct tmpdskfs_mount *m = inode->i_sb->s_fs_info;
	struct page *page, *old;
	void *ptr;
	if (!arena)
		return kmalloc(page_bytes ? PAGE_SIZE : len, GFP_NOFS | __GFP_ACCOUNT);
	len = ALIGN(len, 8);
	spin_lock(&m->pool_lock);
	if (m->remaining < len) {
		spin_unlock(&m->pool_lock);
		page = alloc_pages(GFP_NOFS | __GFP_ACCOUNT | __GFP_COMP |
				   __GFP_NORETRY | __GFP_NOWARN, 3);
		if (!page)
			return NULL;
		spin_lock(&m->pool_lock);
		old = m->pool;
		m->pool = page;
		m->remaining = PAGE_SIZE << 3;
		if (old)
			put_page(old);
	}
	get_page(m->pool);
	ptr = page_address(m->pool) + (PAGE_SIZE << 3) - m->remaining;
	m->remaining -= len;
	spin_unlock(&m->pool_lock);
	return ptr;
}
