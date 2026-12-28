set -eu
src=experiments/rust-freestanding/vfs_probe/vfs_probe_main.c
sed -i '
  /^static int tmpdskfs_write_range_direct(/i#include "../../io-round/lifetime.h"
  /^static int tmpdskfs_write_range_direct(/,/^}/ {
    s/size_t \*written)/size_t *written, u64 *kick)/
    /done += (size_t)n;/i\			if (step && is_new[i] && ((doffs[i] - 1) ^ (doffs[i] + n - 1)) >= step) *kick = round_down(doffs[i] + n - 1, (u64)step);
  }
  /^static void tmpdskfs_wp_flush(/,/^}/ {
    /struct bio_vec bvec/i\	u64 kick = 0;
    s/\&written);/\&written, \&kick);/
    /b->nr = 0;/a\	if (kick && m->disposable && wbc->tagged_writepages && !wbc->for_background && !wbc->for_kupdate) lifetime_flush(m, kick);
  }
' "$src"
grep -q 'lifetime_flush(m, kick)' "$src"
