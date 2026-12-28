set -eu
src=experiments/rust-freestanding/vfs_probe/vfs_probe_main.c
cat experiments/io-round/many.rs >> "${src%/*}/vfs_probe_rust.rs"
git apply experiments/io-round/bounded.patch
sed -i '
  /^struct tmpdskfs_mount {$/a\	struct inode **pending; unsigned int count, charged; spinlock_t pending_lock; struct mutex drain_lock;
  /m->disposable = fctx && fctx->disposable;/a\		if (m->disposable \&\& !m->large_folios \&\& !m->fsync_full \&\& !tmpdskfs_skip_sync(m) \&\& slots \&\& slots <= 131072) { spin_lock_init(\&m->pending_lock); mutex_init(\&m->drain_lock); m->pending = kvcalloc(slots, sizeof(struct inode *), GFP_KERNEL_ACCOUNT); }
  /kfree(m);/i\	kvfree(m->pending);
  /^static const struct super_operations tmpdskfs_super_operations = {/i#include "../../io-round/ci-sync.h"
  /^static const struct super_operations tmpdskfs_super_operations = {/a\	.sync_fs = ci_sync,
  /if (READ_ONCE(mapping->i_private_data)) {/a\		if (!force \&\& ci_defer(inode)) return 0;
  /kill_anon_super(sb);/i\	if (sb->s_root \&\& m \&\& m->disposing \&\& m->pending) ci_discard(m);
' "$src"
