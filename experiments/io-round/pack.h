/* Research only. One explicit pass on a quiescent private mount before syncfs.
 * No queue survives the ioctl. Trylocks only; skipped files use normal sync.
 * A bounded snapshot is sufficient for the 10k tests. */
#define SNAP 16384
#define GROUP 256
#define CAP 65536
#ifndef TINY_PACK
#define lean false
#endif
#ifndef RANGE_ONLY
static unsigned long scan_ns, collect_ns, put_ns, alloc_ns;
module_param(scan_ns, ulong, 0444);
module_param(collect_ns, ulong, 0444);
module_param(put_ns, ulong, 0444);
module_param(alloc_ns, ulong, 0444);
#endif
struct piece { u32 h, len, at; int rc; };
extern s64 pack_reserve(u32, const struct piece *, size_t);
extern void pack_commit(u32, struct piece *, size_t, u64, size_t);
#ifdef RANGE_ONLY
static bool many = true;
#else
static bool many;
#endif
module_param(many, bool, 0444);
static unsigned int width = GROUP;
module_param(width, uint, 0444);
static unsigned long groups, members, submitted;
module_param(groups, ulong, 0444);
module_param(members, ulong, 0444);
module_param(submitted, ulong, 0444);
struct pack_entry {
	struct inode *inode;
	struct folio *folio;
	size_t at, len;
};
struct pack {
	unsigned int started;
	struct piece pieces[GROUP];
	struct pack_entry e[GROUP];
	u64 start;
	size_t used, nr;
	u8 buf[CAP];
};

static int drain_pack(struct tmpdskfs_mount *m, struct pack *p)
{
	size_t i, done = 0;
	int err = 0;
	if (!p->nr)
		return 0;
	if (many) {
		s64 off = pack_reserve(m->ctx, p->pieces, p->nr);
		if (off < 0) {
			err = off;
			goto finish;
		}
		p->start = off;
	}
	if (tmpdskfs_stats_enabled) {
		groups++;
		members += p->nr;
		submitted += p->used;
	}
	while (done < p->used) {
		ssize_t n = tmpdskfs_backing_write_kbuf(m, p->start + done,
						p->buf + done, p->used - done);
		if (n <= 0) {
			err = n ? n : -EIO;
			break;
		}
		done += n;
	}
	if (many)
		pack_commit(m->ctx, p->pieces, p->nr, p->start, done);
finish:
	for (i = 0; i < p->nr; i++) {
		struct pack_entry *e = &p->e[i];
		struct inode *in = e->inode;
		struct address_space *map = in->i_mapping;
		int rc = done < e->at + e->len ? err : many ? p->pieces[i].rc :
			tmpdskfs_write_commit(m->ctx, tmpdskfs_handle(in),
					in->i_ino, 0, p->start + e->at, e->len);
		if (rc) {
			if (rc != -EAGAIN)
				mapping_set_error(map, rc);
			if (!err)
				err = rc;
		}
		if (e->folio) {
			if (rc)
				folio_mark_dirty(e->folio);
			folio_end_writeback(e->folio);
			folio_unlock(e->folio);
			folio_put(e->folio);
		}
#ifdef TINY_PACK
		else {
			if (!rc) {
				tiny_free(map->i_private_data);
				WRITE_ONCE(map->i_private_data, NULL);
			} else
				mark_inode_dirty(in);
			filemap_invalidate_unlock(map);
		}
#endif
		if (!lean)
			inode_unlock(in);
	}
	p->nr = p->used = 0;
	return err == -EAGAIN ? 0 : err;
}

static int collect_one(struct tmpdskfs_mount *m, struct pack *p, struct inode *in)
{
	struct address_space *map = in->i_mapping;
	struct folio *f = NULL;
	void *src;
	u64 off, len;
	u32 cnt = 0;
	u8 fresh;
	size_t size, at;
	int err = 0;
	s64 r;
	if (!lean && !inode_trylock(in))
		return 0;
	size = i_size_read(in);
	if (!in->i_nlink || !size || size > PAGE_SIZE || (many && size > 4088) || mapping_mapped(map))
		goto skip;
#ifdef TINY_PACK
	if (READ_ONCE(map->i_private_data)) {
		if (!down_write_trylock(&map->invalidate_lock))
			goto skip;
		src = map->i_private_data;
		if (!src || size != i_size_read(in))
			goto release;
	} else
#endif
	{
		if (lean)
			goto skip;
		f = __filemap_get_folio(map, 0, FGP_LOCK | FGP_NOWAIT, 0);
		if (IS_ERR(f))
			goto skip;
		if (!folio_test_dirty(f) || !folio_test_uptodate(f) ||
		    folio_test_writeback(f) || folio_mapped(f) || folio_order(f))
			goto release;
		src = folio_address(f);
	}
	off = 0;
	if (!many) {
		r = tmpdskfs_write_prepare(m->ctx, tmpdskfs_handle(in), 0, size,
					&off, &len, &fresh, 1, &cnt);
		if (r != size || cnt != 1 || !fresh || len != size)
			goto release;
	}
	at = ALIGN(p->used, 8);
	if (p->nr && (p->nr >= min_t(unsigned int, width, GROUP) ||
		      (!many && p->start + at != off) || at + size > CAP)) {
		err = drain_pack(m, p);
		if (err)
			goto release;
		at = 0;
	}
	if (f) {
		if (!folio_clear_dirty_for_io(f))
			goto release;
		folio_start_writeback(f);
		p->started++;
	}
	if (!p->nr)
		p->start = off;
	memset(p->buf + p->used, 0, at - p->used);
	memcpy(p->buf + at, src, size);
	p->used = at + size;
	if (many)
		p->pieces[p->nr] = (struct piece){tmpdskfs_handle(in), size, at, -EIO};
	p->e[p->nr++] = (struct pack_entry){in, f, at, size};
	return 0;
release:
	if (f) {
		folio_unlock(f);
		folio_put(f);
	} else
		filemap_invalidate_unlock(map);
skip:
	if (!lean)
		inode_unlock(in);
	return err;
}

#ifndef RANGE_ONLY
static int do_pass(struct super_block *sb, bool queue)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;
	struct inode *in, **list;
	struct pack *p;
	int i, nr = 0, err = 0;
	u64 t = ktime_get_ns();
	p = kvzalloc(sizeof(*p), GFP_KERNEL_ACCOUNT);
	list = kvmalloc_array(SNAP, sizeof(*list), GFP_KERNEL_ACCOUNT);
	if (!p || !list) {
		err = -ENOMEM;
		goto out;
	}
	if (tmpdskfs_stats_enabled)
		alloc_ns += ktime_get_ns() - t;
	t = ktime_get_ns();
#ifdef TINY_PACK
	if (queue) {
		spin_lock(&m->pending_lock);
		nr = m->count;
		memcpy(list, m->pending, nr * sizeof(*list));
		m->count = 0;
		spin_unlock(&m->pending_lock);
	} else
#endif
	{
	spin_lock(&sb->s_inode_list_lock);
	list_for_each_entry(in, &sb->s_inodes, i_sb_list) {
		if (S_ISREG(in->i_mode) && i_size_read(in) <= PAGE_SIZE &&
		    tmpdskfs_has_handle(in) && igrab(in)) {
			list[nr++] = in;
			if (nr == SNAP)
				break;
		}
	}
	spin_unlock(&sb->s_inode_list_lock);
	}
	if (tmpdskfs_stats_enabled)
		scan_ns += ktime_get_ns() - t;
	t = ktime_get_ns();
	for (i = 0; i < nr && !err; i++)
		err = collect_one(m, p, list[queue ? i : nr - i - 1]);
	if (!err)
		err = drain_pack(m, p);
	if (tmpdskfs_stats_enabled)
		collect_ns += ktime_get_ns() - t;
	t = ktime_get_ns();
	for (i = 0; i < nr; i++) {
		if (queue && list[i]->i_nlink &&
		    READ_ONCE(list[i]->i_mapping->i_private_data))
			mark_inode_dirty(list[i]);
		iput(list[i]);
	}
	if (tmpdskfs_stats_enabled)
		put_ns += ktime_get_ns() - t;
out:
	kvfree(list);
	kvfree(p);
	return err;
}

#ifdef TINY_PACK
static int drain_pending(struct super_block *sb)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;
	int err = 0;
	mutex_lock(&m->drain_lock);
	if (READ_ONCE(m->count))
		err = do_pass(sb, true);
	if (err == -ENOMEM) {
		for (;;) {
			struct inode *in;
			spin_lock(&m->pending_lock);
			in = m->count ? m->pending[--m->count] : NULL;
			spin_unlock(&m->pending_lock);
			if (!in)
				break;
			if (in->i_nlink)
				mark_inode_dirty(in);
			iput(in);
		}
	}
	mutex_unlock(&m->drain_lock);
	return err;
}
static int drain_sync(struct super_block *sb, int wait)
{
	struct tmpdskfs_mount *m = sb->s_fs_info;
	if (!m || !m->pending || !wait)
		return 0;
	return drain_pending(sb);
}
#endif
static long pack_pass(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct tmpdskfs_mount *m = sb->s_fs_info;
	if (cmd != 0xB701 || !capable(CAP_SYS_ADMIN) || m->clone || tmpdskfs_ckpt)
		return -ENOTTY;
#ifdef TINY_PACK
	if (m->pending)
		return drain_pending(sb);
#endif
	return do_pass(sb, false);
}
#endif
