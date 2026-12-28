/* Test binary only. Step is a power of two in bytes. Submit the previous
 * complete window after releasing upper folios. Final fsync is unchanged. */
static unsigned int step;
static unsigned long kicks, failed;
module_param(step,uint,0444);
module_param(kicks,ulong,0444);
module_param(failed,ulong,0444);
static void lifetime_flush(struct tmpdskfs_mount *m, u64 end)
{
	struct address_space *map = m->be->base->f_mapping;
	int err = filemap_flush_range(map, end - step, end - 1);

	if (tmpdskfs_stats_enabled)
		kicks++;
	if (err) {
		mapping_set_error(map, err);
		failed++;
	}
}
