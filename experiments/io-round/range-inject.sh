set -eu
src=experiments/rust-freestanding/vfs_probe/vfs_probe_main.c
cat experiments/io-round/many.rs >> "${src%/*}/vfs_probe_rust.rs"
sed -i '
  /^struct tmpdskfs_mount {$/a\	struct inode **hints; unsigned int tail; spinlock_t hints_lock; struct mutex batching;
  /mutex_init(&m->direct_lock);/a\	spin_lock_init(\&m->hints_lock); mutex_init(\&m->batching); if (active) m->hints = kvcalloc(RANGE_MAX, sizeof(struct inode *), GFP_KERNEL_ACCOUNT);
  /kfree(m);/i\	kvfree(m->hints);
  /^static int tmpdskfs_write_end(/i#include "../../io-round/range.h"
  /^\t\tif (end > i_size_read(inode))$/i\		if (active \&\& !pos \&\& end <= 4088 \&\& !i_size_read(inode)) range_hint(inode);
  /truncate_inode_pages_final(inode->i_mapping);/i\	if (active \&\& m \&\& S_ISREG(inode->i_mode)) range_forget(m, inode);
  /inode->i_mapping->a_ops = &tmpdskfs_aops;/a\	inode->i_mapping->i_private_data = NULL;
  /while ((folio = writeback_iter(mapping, wbc, folio, &err))) {/i\	if (!force \&\& active \&\& wbc->tagged_writepages \&\& wbc->sync_mode == WB_SYNC_NONE \&\& !wbc->for_background \&\& !wbc->for_kupdate \&\& !wbc->range_start \&\& wbc->range_end == LLONG_MAX) range_batch(m, inode, wbc);
' "$src"
