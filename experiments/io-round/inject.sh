set -eu
src=experiments/rust-freestanding/vfs_probe/vfs_probe_main.c
cat experiments/io-round/many.rs >> "${src%/*}/vfs_probe_rust.rs"
if [[ $1 == tiny ]]; then
  git apply experiments/io-round/revise.patch
  sed -i '
    /^struct tmpdskfs_mount {$/a\	struct page *pool; size_t remaining; spinlock_t pool_lock; struct inode **pending; unsigned int count; spinlock_t pending_lock; struct mutex drain_lock;
    /tmpdskfs_ns_set_size(tmpdskfs_ctx(inode->i_sb), inode->i_ino, left);/{n;s/mark_inode_dirty(inode);/note_tiny(inode);/;}
    /iocb->ki_pos += left;/{n;s/mark_inode_dirty(inode);/if (!quiet) mark_inode_dirty(inode);/;}
    /mutex_init(&m->direct_lock);/a\	spin_lock_init(\&m->pending_lock); mutex_init(\&m->drain_lock); if (indexed) m->pending = kvcalloc(SLOTS, sizeof(struct inode *), GFP_KERNEL_ACCOUNT);
    /kfree(m);/i\	kvfree(m->pending);
    /^static const struct super_operations tmpdskfs_super_operations = {/a\	.sync_fs = drain_sync,
    /^static const struct inode_operations tmpdskfs_file_inode_operations = {/a\	.update_time = research_update_time,
    /if (READ_ONCE(mapping->i_private_data)) {/a\		if (skip_pending_inode(inode)) return 0;
    /kill_anon_super(sb);/i\	if (sb->s_root \&\& m \&\& m->pending) drain_pending(sb);
    /mutex_init(&m->direct_lock);/a\	spin_lock_init(\&m->pool_lock);
    /kfree(m);/i\	if (m->pool) put_page(m->pool);
    /module_param(page_bytes, bool, 0444);/a#include "../../io-round/arena.h"
    s/kmalloc(page_bytes ? PAGE_SIZE : left, GFP_NOFS | __GFP_ACCOUNT)/tiny_alloc(inode, left)/
    s/kfree(v.iov_base);/tiny_free(v.iov_base);/
    s/kfree(map->i_private_data);/tiny_free(map->i_private_data);/
    s/kfree(inode->i_mapping->i_private_data);/tiny_free(inode->i_mapping->i_private_data);/
    s/kfree(bytes);/tiny_free(bytes);/
  ' "$src"
fi
sed -i '
  /^static const struct file_operations tmpdskfs_dir_operations = {/i#include "../../io-round/pack.h"
  /^static const struct file_operations tmpdskfs_dir_operations = {/a\	.unlocked_ioctl = pack_pass,
' "$src"
