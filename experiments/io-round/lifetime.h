/* Test binary only. Step is a power of two in bytes. Submit the previous
 * complete window after releasing upper folios. Final fsync is unchanged. */
static unsigned int step;
static bool offload;
module_param(offload,bool,0444);
static unsigned long kicks, failed;
module_param(step,uint,0444);
module_param(kicks,ulong,0444);
module_param(failed,ulong,0444);
static void lifetime_submit(struct tmpdskfs_mount *m, u64 start, u64 end)
{
	struct address_space *map = m->be->base->f_mapping;
	int err = filemap_flush_range(map, start, end - 1);

	if (tmpdskfs_stats_enabled)
		kicks++;
	if (err) {
		mapping_set_error(map, err);
		failed++;
	}
}
static void lifetime_worker(struct work_struct *work)
{
	struct tmpdskfs_mount *m = container_of(work, struct tmpdskfs_mount, io_work);
	u64 end = atomic64_read(&m->submit_end);
	u64 start = max(m->submitted_end, end - min_t(u64, end, 32ULL << 20));

	if (start < end) {
		lifetime_submit(m, start, end);
		m->submitted_end = end;
	}
}
static void lifetime_flush(struct tmpdskfs_mount *m, u64 end)
{
	if (offload) {
		atomic64_set(&m->submit_end, end);
		queue_work(system_unbound_wq, &m->io_work);
	} else {
		lifetime_submit(m, end - step, end);
	}
}
