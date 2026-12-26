// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/device.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-array.h>
#include <linux/dma-fence-chain.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/pmp.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_render.h"
#include "agx_uapi.h"

#define AGX_POLL_MS		50
#define AGX_DESTROY_TIMEOUT_MS	1000
#define AGX_DESTROY_TRIES	3
#define AGX_MAX_COMMANDS	64
#define AGX_EVENT_DONE		1
#define AGX_EVENT_OPENING	13
#define AGX_RX_DUMP		0x40
#define AGX_RX_SHOW		0x200
#define AGX_RECOVERY_STOP_MS	2000
#define AGX_RECOVERY_DONE_MS	2000
#define AGX_RECOVERY_SHOWN	8
#define AGX_RECOVERY_ROUNDS	4096
#define AGX_QUIESCE_MS		2000
#define AGX_SETTLE_MS		500
#define AGX_SETTLE_TRIES	100
#define AGX_KICKS_MS		20

static unsigned int job_timeout_ms = 10000;
module_param(job_timeout_ms, uint, 0644);
MODULE_PARM_DESC(job_timeout_ms, "a job counts as hung when no job of its kind, render or compute, finished for this many ms (default 10000), or after six times as long; for queues created afterwards");

static unsigned int settle_us = 150;
module_param(settle_us, uint, 0644);
MODULE_PARM_DESC(settle_us, "microseconds after its end that a render's data needs to reach memory; its fence waits for them and for all jobs that other programs had on the GPU by then, only in the ten minutes after a stop (default 150)");

static unsigned int settle_near_us = 20000;
module_param(settle_near_us, uint, 0644);
MODULE_PARM_DESC(settle_near_us, "longest wait for the jobs of other programs in the ten seconds after a stop, in microseconds (default 20000); later it is 1000");

bool agx_dump_on_timeout;
module_param_named(dump_on_timeout, agx_dump_on_timeout, bool, 0644);
MODULE_PARM_DESC(dump_on_timeout, "dump firmware and work state when a job times out (default off)");

static unsigned int queue_depth = 8;
module_param(queue_depth, uint, 0644);
MODULE_PARM_DESC(queue_depth, "jobs in flight per queue for queues created afterwards (8 default, at most 8)");

#define AGX_FLIGHT_MAX	120
#define AGX_FLIGHT_FAIR	60
#define AGX_EVENTS_USER	23
#define AGX_FLIGHT_USER	90
#define AGX_EVENTS_FAIR	15
#define AGX_POOR_MS	100
#define AGX_QUEUE_PENDING	1024
#define AGX_QUEUE_ROOM	SZ_2M
#define AGX_TIMEOUT_MAX	6
#define AGX_QUEUED_MAX	30
#define AGX_STRIKES_MAX	3
#define AGX_STRIKES_AGE	(600 * HZ)
#define AGX_SETTLE_AGE	(600 * HZ)
#define AGX_SETTLE_NEAR	(10 * HZ)
#define AGX_SETTLE_FAR_US	1000
#define AGX_TRIAL_MS	500
#define AGX_TRIAL_RENDER_MS	3000
#define AGX_TRIAL_USER	(20 * HZ)
#define AGX_LONG	HZ
#define AGX_HANG_RETRY	(HZ / 10)

static bool hang_recovery = true;
module_param(hang_recovery, bool, 0644);
MODULE_PARM_DESC(hang_recovery, "stop and reset the GPU when a job times out instead of keeping it down (default on)");

static bool agx_queue_lost(const struct agx_queue *q)
{
	return READ_ONCE(q->lost) || READ_ONCE(q->usage->banned);
}

static const char *agx_fence_driver(struct dma_fence *f)
{
	return "asahi";
}

static const char *agx_fence_timeline(struct dma_fence *f)
{
	return "compute";
}

static const struct dma_fence_ops agx_fence_ops = {
	.get_driver_name = agx_fence_driver,
	.get_timeline_name = agx_fence_timeline,
};

static void agx_vm_release_busy(struct agx_vm *vm)
{
	if (atomic_dec_and_test(&vm->busy)) {
		WRITE_ONCE(vm->idle_since, jiffies);
		wake_up_all(&vm->idle);
	}
}

static void agx_job_count(struct agx_job *job)
{
	struct agx_vm *vm = job->q->vm;

	atomic_inc(&vm->busy);
	job->counted = true;
	spin_lock(&vm->jobs_lock);
	job->vm_seq = ++vm->job_seq;
	list_add_tail(&job->vm_node, &vm->jobs);
	spin_unlock(&vm->jobs_lock);
}

static void agx_job_uncount(struct agx_job *job)
{
	struct agx_vm *vm = job->q->vm;
	bool oldest;

	if (!job->counted)
		return;
	job->counted = false;
	spin_lock(&vm->jobs_lock);
	oldest = list_is_first(&job->vm_node, &vm->jobs);
	list_del(&job->vm_node);
	spin_unlock(&vm->jobs_lock);
	if (oldest)
		wake_up_all(&vm->oldest);
	agx_vm_release_busy(vm);
}

static void agx_flight_note(struct agx_device *adev)
{
	bool busy = !list_empty(&adev->flight);

	if (busy != adev->flight_busy) {
		adev->flight_busy = busy;
		apple_pmp_gpu_busy(busy);
	}
}

static void agx_queue_events(struct agx_queue *q)
{
	q->lane.event = AGX_LANE_EVENT(q->event);
	if (q->rlanes)
		agx_rlanes_events(q->rlanes, q->event);
}

static void agx_lease_wake(struct agx_device *adev)
{
	lockdep_assert_held(&adev->flight_lock);
	if (adev->lease_fence) {
		dma_fence_signal(adev->lease_fence);
		dma_fence_put(adev->lease_fence);
		adev->lease_fence = NULL;
	}
}

static void agx_lease_drop(struct agx_queue *q)
{
	struct agx_device *adev = q->adev;

	lockdep_assert_held(&adev->flight_lock);
	if (!q->event || q->holders)
		return;
	clear_bit(q->event, &adev->queue_events);
	q->event = 0;
	q->usage->nr_events--;
	if (q->usage->user)
		q->usage->user->nr_events--;
}

static void agx_lease_put(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;

	lockdep_assert_held(&adev->flight_lock);
	if (!job->leased)
		return;
	job->leased = false;
	q->usage->nr_leased--;
	if (q->usage->user)
		q->usage->user->nr_leased--;
	if (job->render)
		q->rlanes->rctx->nr_leased--;
	if (adev->nr_leased-- == AGX_FLIGHT_MAX)
		agx_lease_wake(adev);
	if (--q->holders)
		return;
	agx_lease_drop(q);
	agx_lease_wake(adev);
	wake_up(&adev->flight_wq);
}

static void agx_job_account(struct agx_job *job)
{
	struct agx_usage *u = job->q->usage;

	if (job->render) {
		atomic64_add(agx_render_busy(&job->rticket, 0), &u->busy_ns[AGX_ENGINE_VERTEX]);
		atomic64_add(agx_render_busy(&job->rticket, 1), &u->busy_ns[AGX_ENGINE_FRAGMENT]);
	} else {
		atomic64_add(agx_cdm_busy(&job->args), &u->busy_ns[AGX_ENGINE_COMPUTE]);
	}
}

static void agx_job_span(struct agx_job *job, u64 *start, u64 *end)
{
	if (job->render)
		agx_render_span(&job->rticket, start, end);
	else
		agx_cdm_span(&job->args, start, end);
}

static void agx_job_stamp(struct agx_ts *ts, u64 va, u64 ns)
{
	if (ts)
		WRITE_ONCE(*(u64 *)(ts->cpu + (va - ts->va)), ns);
}

static void agx_job_times(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	u64 now = agx_now_ns(), start, end, next_start, next_end;
	struct agx_job *next = job;

	agx_job_span(job, &start, &end);
	if (end || job->render) {
		q->done_ns = max(q->done_ns, end);
		return;
	}
	start = max(job->published_ns, q->done_ns);
	end = now;
	list_for_each_entry_continue(next, &q->adev->flight, flight) {
		if (next->q != q)
			continue;
		agx_job_span(next, &next_start, &next_end);
		if (next_start)
			end = min(end, next_start);
	}
	end = max(start, end);
	agx_job_stamp(job->ts[0], job->args.time_start, start);
	agx_job_stamp(job->ts[1], job->args.time_end, end);
	q->done_ns = end;
}

static bool agx_job_long(const struct agx_job *job)
{
	return time_after_eq(jiffies, job->since + AGX_LONG);
}

static void agx_note_long(struct agx_device *adev, const struct agx_usage *u)
{
	if (adev->long_user != u) {
		adev->long_other = adev->long_end;
		adev->long_user = u;
	}
	adev->long_end = jiffies;
}

static void agx_note_finished(const struct agx_job *job)
{
	struct agx_device *adev = job->q->adev;

	WRITE_ONCE(adev->finished_at[job->render], jiffies);
	if (job->render && !job->tiled)
		adev->tiled_at = jiffies;
}

static bool agx_job_behind(const struct agx_job *job, const struct agx_job *before)
{
	if (job->q != before->q)
		return false;
	if (!job->render && !before->render)
		return true;
	if (job->render && before->render && (job->tiled || !before->tiled))
		return true;
	if (job->barrier[!before->render] == DRM_ASAHI_BARRIER_NONE)
		return false;
	return !job->render || !before->render ||
	       !(job->rargs.cmd.flags & DRM_ASAHI_RENDER_VDM_BARRIER_FRAGMENT);
}

static bool agx_job_blocked(const struct agx_job *job)
{
	const struct agx_job *before = job;

	list_for_each_entry_continue_reverse(before, &job->q->adev->flight, flight)
		if (agx_job_behind(job, before))
			return true;
	return false;
}

static void agx_job_passes(struct agx_job *job)
{
	struct list_head *flight = &job->q->adev->flight;
	struct agx_job *other = job;

	list_for_each_entry_continue(other, flight, flight) {
		if (!agx_job_behind(other, job))
			continue;
		other->since = jiffies;
		other->passed = false;
	}
	other = job;
	list_for_each_entry_continue_reverse(other, flight, flight) {
		if (other->q == job->q || other->render != job->render || other->passed ||
		    agx_job_blocked(other))
			continue;
		other->since = jiffies;
		other->passed = true;
	}
}

static void agx_job_finish(struct agx_job *job, int error)
{
	struct dma_fence *done = job->done;

	if (!list_empty(&job->flight)) {
		if (!error) {
			agx_note_finished(job);
			if (agx_job_long(job))
				agx_note_long(job->q->adev, job->q->usage);
			agx_job_account(job);
			agx_job_times(job);
			agx_job_passes(job);
		}
		list_del_init(&job->flight);
		job->q->adev->nr_flight--;
		wake_up(&job->q->adev->flight_wq);
	}
	if (job->render)
		agx_render_put(&job->rargs, &job->rticket);
	agx_flight_note(job->q->adev);
	agx_job_uncount(job);
	agx_lease_put(job);
	if (error)
		dma_fence_set_error(done, error);
	dma_fence_signal(done);
}

static const char * const agx_rx_names[AGX_NR_RX] = {
	[AGX_RX_EVENT] = "event",
	[AGX_RX_LOG] = "log",
	[AGX_RX_TRACE] = "trace",
	[AGX_RX_STATS] = "stats",
};

static void agx_rx_report(struct agx_device *adev)
{
	unsigned int i;

	for (i = 0; i < AGX_NR_RX; i++) {
		char prefix[32];

		snprintf(prefix, sizeof(prefix), "agx %s state: ", agx_rx_names[i]);
		print_hex_dump(KERN_INFO, prefix, DUMP_PREFIX_OFFSET, 16, 4, adev->rx_state[i],
			       AGX_RX_DUMP, false);
	}
}

static int agx_rx_show(struct seq_file *m, void *unused)
{
	struct agx_device *adev = m->private;
	unsigned int i;

	for (i = 0; i < AGX_NR_RX; i++) {
		seq_printf(m, "%s state:\n", agx_rx_names[i]);
		seq_hex_dump(m, "  ", DUMP_PREFIX_OFFSET, 16, 4, adev->rx_state[i], AGX_RX_SHOW, false);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(agx_rx);

static int agx_objects_show(struct seq_file *m, void *unused)
{
	struct agx_device *adev = m->private;

	mutex_lock(&adev->arena_lock);
	seq_printf(m, "works %u, render works %u\n", adev->nr_works, adev->nr_rworks);
	seq_printf(m, "free lanes %zu, works %zu, render work pairs %zu\n",
		   list_count_nodes(&adev->free_lanes), list_count_nodes(&adev->free_works),
		   list_count_nodes(&adev->free_rworks));
	seq_printf(m, "vm slots %#lx, pool ids %*pb\n", adev->vm_slots,
		   AGX_NR_POOL_IDS, adev->pool_ids);
	seq_printf(m, "contexts destroyed %d, never bound %d\n", atomic_read(&adev->contexts_destroyed),
		   atomic_read(&adev->contexts_unbound));
	mutex_unlock(&adev->arena_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(agx_objects);

static int agx_subpipes_show(struct seq_file *m, void *unused)
{
	return agx_render_subpipes(m, m->private);
}
DEFINE_SHOW_ATTRIBUTE(agx_subpipes);

static int agx_tvb_show(struct seq_file *m, void *unused)
{
	return agx_render_tvb(m, m->private);
}
DEFINE_SHOW_ATTRIBUTE(agx_tvb);

static int agx_channels_debug_show(struct seq_file *m, void *unused)
{
	static const u32 stages[] = { AGX_STAGE_TA, AGX_STAGE_FRAGMENT, AGX_STAGE_COMPUTE };
	struct agx_device *adev = m->private;
	u32 size = adev->fw->sizes->channel_msg;
	unsigned int i;
	int k;

	for (i = 0; i < ARRAY_SIZE(stages); i++) {
		u32 off = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY, stages[i]);
		u32 read = readl(adev->sgx + off), done = readl(adev->sgx + off + 8);
		u32 tail = readl(adev->sgx + AGX_CURSOR_TAIL_MMIO +
				 agx_cursor_tail(AGX_LANE_PRIORITY, stages[i]));
		const u8 *ring = adev->work_ring[AGX_LANE_PRIORITY * AGX_NR_STAGES + stages[i]];

		seq_printf(m, "stage %u: read %u done %u tail %u\n", stages[i], read, done, tail);
		for (k = -4; k <= 2; k++) {
			u32 slot = (read + AGX_CHANNEL_ENTRIES + k) % AGX_CHANNEL_ENTRIES;
			const u8 *msg = ring + slot * size;

			seq_printf(m, "  slot %3u: lane %#llx head %u event %u first %u tag %llu\n", slot,
				   get_unaligned_le64(msg + 8), get_unaligned_le16(msg + 20), msg[22],
				   msg[23], get_unaligned_le64(msg));
		}
	}
	seq_printf(m, "host epochs: compute %u, ta %u, fragment %u\n", adev->cdm_epoch,
		   adev->render_epochs[0], adev->render_epochs[1]);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(agx_channels_debug);

static int agx_recovery_show(struct seq_file *m, void *unused)
{
	struct agx_device *adev = m->private;
	const struct agx_fw_ops *ops = adev->fw->ops;

	seq_printf(m, "recoveries %u, firmware count %llu, state %u, last reason %u, wedged %d, crashed %d\n",
		   adev->recoveries, ops->recovery_count(adev->status_b),
		   ops->recovery_state(adev->status_b), ops->recovery_reason(adev->status_b),
		   READ_ONCE(adev->wedged), READ_ONCE(adev->crashed));
	return 0;
}

static int agx_recovery_open(struct inode *inode, struct file *file)
{
	return single_open(file, agx_recovery_show, inode->i_private);
}

static void agx_drain_rx(struct agx_device *adev);

static ssize_t agx_recovery_write(struct file *file, const char __user *ubuf, size_t len,
				  loff_t *pos)
{
	struct agx_device *adev = ((struct seq_file *)file->private_data)->private;
	char buf[16] = {};
	int ret = 0;

	if (copy_from_user(buf, ubuf, min(len, sizeof(buf) - 1)))
		return -EFAULT;
	if (!strncmp(buf, "unwedge", 7)) {
		WRITE_ONCE(adev->wedged, false);
	} else if (!strncmp(buf, "dump", 4)) {
		spin_lock(&adev->flight_lock);
		agx_drain_rx(adev);
		spin_unlock(&adev->flight_lock);
		agx_render_trace(adev, -1);
	} else if (!strncmp(buf, "reset", 5)) {
		spin_lock(&adev->flight_lock);
		adev->recovery_forced = true;
		spin_unlock(&adev->flight_lock);
		queue_work(system_highpri_wq, &adev->recovery_work);
	} else {
		ret = -EINVAL;
	}
	return ret ?: len;
}

static const struct file_operations agx_recovery_fops = {
	.owner = THIS_MODULE,
	.open = agx_recovery_open,
	.read = seq_read,
	.write = agx_recovery_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static void agx_queue_grow(struct agx_device *adev, struct agx_grow_req *r)
{
	if (adev->grow_tail - adev->grow_head >= AGX_GROW_QUEUE) {
		dev_err_ratelimited(adev->dev, "tiler growth request for slot %u dropped\n", r->slot);
		return;
	}
	r->resets = READ_ONCE(adev->render_resets);
	adev->grows[adev->grow_tail++ % AGX_GROW_QUEUE] = *r;
	queue_work(adev->grow_wq, &adev->grow_work);
}

static bool agx_drain_events(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	void *state = adev->rx_state[AGX_RX_EVENT];
	u32 size = adev->fw->sizes->event_msg;
	u32 read = ops->rx_read(state), write = ops->rx_write(state);
	bool ok = true;

	if (read >= AGX_EVENT_ENTRIES || write >= AGX_EVENT_ENTRIES) {
		dev_err(adev->dev, "event ring cursors %u/%u out of range\n", read, write);
		return false;
	}
	while (read != write) {
		void *event = adev->event_ring + read * size;
		u32 kind = ops->event_kind(event);
		struct agx_grow_req r;
		u32 culprit;
		u64 count;

		if (ops->recovery_event(event, &count, &culprit)) {
			if (count + 1 > adev->recovery_handled) {
				adev->recovery_event = count + 1;
				adev->recovery_culprit = culprit;
				queue_work(system_highpri_wq, &adev->recovery_work);
				wake_up(&adev->flight_wq);
			}
		} else if (ops->grow_request(event, &r)) {
			agx_queue_grow(adev, &r);
		} else if (kind != AGX_EVENT_DONE && kind != AGX_EVENT_OPENING) {
			dev_warn_ratelimited(adev->dev, "unknown firmware event %u at %u, ignored\n",
					     kind, read);
			if (agx_dump_on_timeout)
				print_hex_dump(KERN_WARNING, "agx event: ", DUMP_PREFIX_OFFSET, 16, 4,
					       event, size, false);
		}
		read = (read + 1) % AGX_EVENT_ENTRIES;
	}
	ops->rx_consume(state, read);
	return ok;
}

static u32 agx_rd32(const void *p)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)p));
}

static u64 agx_rd64(const void *p)
{
	return le64_to_cpu(READ_ONCE(*(const __le64 *)p));
}

static bool agx_trace_partial(const void *e)
{
	return agx_rd32(e) == 5 && (agx_rd32(e + 0x2c) & 0xffff) == 4 && !agx_rd64(e + 0x30) &&
	       agx_rd64(e + 0x14);
}

static bool agx_trace_noise(const void *e, u32 id)
{
	u64 a2 = agx_rd64(e + 0xc);

	switch (id) {
	case 0x105: case 0x106:
	case 0x20a: case 0x20d: case 0x20e: case 0x20f: case 0x213: case 0x215: case 0x217:
	case 0x21d: case 0x228: case 0x230: case 0x231: case 0x232: case 0x233: case 0x236:
	case 0x237: case 0x249:
		return true;
	case 0x20b: case 0x20c:
		return a2 == 6;
	case 0x208:
		return a2 == 0x3e8;
	default:
		return false;
	}
}

static void agx_scan_trace(struct agx_device *adev, u32 read, u32 write)
{
	if (read >= AGX_TRACE_ENTRIES || write >= AGX_TRACE_ENTRIES)
		return;
	for (; read != write; read = (read + 1) % AGX_TRACE_ENTRIES) {
		const void *e = adev->trace_ring + read * AGX_TRACE_ENTRY;
		u32 id = agx_rd32(e + 0x2c) & 0xffff;

		if (adev->trace_hist && !agx_trace_noise(e, id))
			memcpy(adev->trace_hist + (adev->trace_kept++ % AGX_TRACE_HIST) * AGX_TRACE_ENTRY,
			       e, AGX_TRACE_ENTRY);
		if (!agx_trace_partial(e))
			continue;
		if (adev->partial_renders++ < 8)
			dev_info_ratelimited(adev->dev, "firmware partial render, queue %#llx\n", agx_rd64(e + 0x24));
	}
}

static void agx_grow_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(work, struct agx_device, grow_work);
	struct agx_grow_req r;

	for (;;) {
		spin_lock(&adev->flight_lock);
		if (adev->grow_head == adev->grow_tail) {
			spin_unlock(&adev->flight_lock);
			return;
		}
		r = adev->grows[adev->grow_head++ % AGX_GROW_QUEUE];
		spin_unlock(&adev->flight_lock);
		if (agx_render_grow(adev, &r))
			dev_err_ratelimited(adev->dev, "cannot answer a tiler growth request; the render will time out\n");
	}
}

static void agx_drain_rx(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	unsigned int i;

	for (i = AGX_RX_EVENT + 1; i < AGX_NR_RX; i++) {
		u32 read = ops->rx_read(adev->rx_state[i]);
		u32 write = ops->rx_write(adev->rx_state[i]);

		if (read == write)
			continue;
		if (i == AGX_RX_TRACE)
			agx_scan_trace(adev, read, write);
		ops->rx_consume(adev->rx_state[i], write);
	}
}

static bool agx_job_complete(struct agx_device *adev, struct agx_job *job)
{
	struct agx_cdm_state s;
	struct agx_rstate r;

	if (job->render)
		return agx_render_released(adev, &job->rargs, &job->rticket, &r);
	return agx_cdm_released(adev, &job->args, &job->ticket, &s);
}

static unsigned long agx_job_deadline(const struct agx_job *job)
{
	const struct agx_device *adev = job->q->adev;
	unsigned long idle = job->render && !job->tiled ? adev->tiled_at :
							  READ_ONCE(adev->finished_at[job->render]);
	unsigned long timeout = job->q->sched.timeout;
	unsigned long last = job->since + (job->passed ? AGX_TIMEOUT_MAX : AGX_QUEUED_MAX) * timeout;

	if (agx_job_blocked(job))
		return last;
	if (time_before(idle, job->since))
		idle = job->since;
	return time_before(idle + timeout, last) ? idle + timeout : last;
}

static bool agx_job_waits(const struct agx_job *job)
{
	return time_before(jiffies, agx_job_deadline(job));
}

static bool agx_stop_begun(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;

	return ops->recovery_state(adev->status_b) ||
	       ops->recovery_count(adev->status_b) != READ_ONCE(adev->recovery_handled);
}

static void agx_see_finished(struct agx_device *adev)
{
	struct agx_job *job;
	u64 start, end, now;

	lockdep_assert_held(&adev->flight_lock);
	list_for_each_entry_reverse(job, &adev->flight, flight) {
		if (job->seen_ns || job->victim || !agx_job_complete(adev, job))
			continue;
		agx_job_span(job, &start, &end);
		now = agx_now_ns();
		job->seen_ns = now;
		job->end_ns = end && end < now ? end : now;
	}
}

static bool agx_others_run(struct agx_device *adev, const struct agx_usage *own, u64 since)
{
	struct agx_job *job = adev->publishing;

	if (job && job->q->usage != own && job->published_ns < since)
		return true;
	list_for_each_entry(job, &adev->flight, flight)
		if (!job->seen_ns && job->q->usage != own && job->published_ns < since)
			return true;
	return false;
}

static u64 agx_settle_left(struct agx_job *render, u64 now)
{
	struct agx_device *adev = render->q->adev;
	u64 safe = render->end_ns + READ_ONCE(settle_us) * NSEC_PER_USEC, last = render->seen_ns;
	unsigned long stopped;

	if (!READ_ONCE(adev->recoveries))
		return 0;
	smp_rmb();
	stopped = READ_ONCE(adev->stopped_at);
	if (time_after_eq(jiffies, stopped + AGX_SETTLE_AGE))
		return 0;
	if (now < safe)
		return safe - now;
	if (!agx_others_run(adev, render->q->usage, safe))
		return 0;
	if (time_before(jiffies, stopped + AGX_SETTLE_NEAR))
		last += READ_ONCE(settle_near_us) * NSEC_PER_USEC;
	else
		last += AGX_SETTLE_FAR_US * NSEC_PER_USEC;
	return now < last ? last - now : 0;
}

static bool agx_job_accept(struct agx_device *adev, struct agx_job *job, u64 now)
{
	struct agx_job *prev;
	u64 left;

	lockdep_assert_held(&adev->flight_lock);
	if (job->victim || !job->seen_ns)
		return false;
	job->hung = false;
	list_for_each_entry(prev, &adev->flight, flight) {
		if (prev == job)
			break;
		if (prev->q == job->q && ((prev->render && (prev->seen_ns || job->render)) ||
					  agx_job_behind(job, prev)))
			return false;
	}
	if (!job->render)
		return true;
	left = agx_settle_left(job, now);
	rmb();
	if (agx_stop_begun(adev))
		return false;
	if (left)
		adev->settle_ns = min(adev->settle_ns, left);
	return !left;
}

static enum hrtimer_restart agx_settle_fn(struct hrtimer *timer)
{
	agx_uapi_kick(container_of(timer, struct agx_device, settle_timer));
	return HRTIMER_NORESTART;
}

static struct agx_job *agx_first_hung(struct agx_device *adev)
{
	struct agx_job *job;

	list_for_each_entry(job, &adev->flight, flight)
		if (job->hung)
			return job;
	return NULL;
}

static void agx_note_user(struct agx_device *adev, struct agx_usage *u)
{
	lockdep_assert_held(&adev->flight_lock);
	if (u->trial_gen == adev->trial_gen)
		return;
	u->trial_gen = adev->trial_gen;
	adev->trial_users++;
}

static void agx_queues_wake(struct agx_device *adev);

static void agx_done_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(to_delayed_work(work), struct agx_device,
					       done_work);
	struct agx_job *job, *tmp;
	bool crashed;
	u64 now;

	spin_lock(&adev->flight_lock);
	if (!agx_drain_events(adev))
		WRITE_ONCE(adev->wedged, true);
	agx_drain_rx(adev);
	crashed = READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged);
	if (adev->publishing)
		adev->publish_missed = true;
	adev->settle_ns = U64_MAX;
	agx_see_finished(adev);
	now = agx_now_ns();
	list_for_each_entry_safe(job, tmp, &adev->flight, flight) {
		if (crashed)
			agx_job_finish(job, -EIO);
		else if (agx_job_accept(adev, job, now))
			agx_job_finish(job, 0);
	}
	if (crashed)
		agx_lease_wake(adev);
	if (adev->settle_ns != U64_MAX)
		hrtimer_start(&adev->settle_timer, ns_to_ktime(adev->settle_ns), HRTIMER_MODE_REL);
	if (!list_empty(&adev->flight))
		queue_delayed_work(adev->done_wq, &adev->done_work, msecs_to_jiffies(AGX_POLL_MS));
	spin_unlock(&adev->flight_lock);
	if (crashed)
		agx_queues_wake(adev);
}

static bool agx_victim_of(struct agx_device *adev, const struct agx_lane *l, u32 stamp,
			  bool *guilty)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_victim v;
	unsigned int i;

	for (i = 0; i < adev->fw->sizes->nr_victims; i++) {
		if (!ops->recovery_victim(adev->status_b, i, &v) || v.slot != l->event ||
		    v.stamp != stamp)
			continue;
		*guilty = v.guilty;
		return true;
	}
	return false;
}

static bool agx_job_fetched(struct agx_device *adev, const struct agx_job *job)
{
	return job->render ? agx_render_fetched(adev, &job->rargs, &job->rticket) :
			     agx_cdm_fetched(adev, &job->args, &job->ticket);
}

static bool agx_job_victim(struct agx_device *adev, struct agx_job *job, u32 culprit, bool *guilty)
{
	bool listed, ta = false, fragment = false;

	if (!job->render) {
		listed = agx_victim_of(adev, &job->q->lane, job->ticket.stamp, guilty);
		*guilty |= culprit == job->q->lane.event;
	} else {
		listed = agx_victim_of(adev, &job->q->rlanes->ta, job->rticket.stamps[0], &ta);
		listed |= agx_victim_of(adev, &job->q->rlanes->fragment, job->rticket.stamps[1],
					&fragment);
		*guilty = ta || fragment || culprit == job->q->rlanes->ta.event ||
			  culprit == job->q->rlanes->fragment.event;
	}
	return listed || agx_job_fetched(adev, job);
}

static void agx_show_victims(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	unsigned int i, shown = 0;
	struct agx_victim v;

	for (i = 0; i < adev->fw->sizes->nr_victims && shown < AGX_RECOVERY_SHOWN; i++) {
		if (!ops->recovery_victim(adev->status_b, i, &v))
			continue;
		dev_info_ratelimited(adev->dev, "recovery victim %u: event slot %u, stamp %#x%s\n", i, v.slot,
			 v.stamp, v.guilty ? ", guilty" : "");
		shown++;
	}
}

static int agx_recovery_wait(struct agx_device *adev, u32 state, unsigned int ms)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 now;

	return read_poll_timeout(ops->recovery_state, now, now == state || READ_ONCE(adev->crashed),
				 50, ms * USEC_PER_MSEC, false, adev->status_b) ?:
	       (READ_ONCE(adev->crashed) ? -EIO : 0);
}

static bool agx_hang_pending(struct agx_device *adev)
{
	return agx_first_hung(adev);
}

static void agx_strike(struct agx_device *adev, struct agx_usage *u, const char *what)
{
	lockdep_assert_held(&adev->flight_lock);
	if (u->strikes && time_after(jiffies, u->strike_at + AGX_STRIKES_AGE))
		u->strikes = 0;
	u->strike_at = jiffies;
	if (++u->strikes >= AGX_STRIKES_MAX)
		WRITE_ONCE(u->banned, true);
	dev_warn_ratelimited(adev->dev, "%s[%d] %s (%u of %u)%s\n", u->comm, u->pid, what,
			     u->strikes, AGX_STRIKES_MAX,
			     u->banned ? "; no more GPU for this program" : "");
}

static void agx_trials_clear(struct agx_device *adev)
{
	if (adev->trial_only && adev->trial_users == 1 && !adev->trial_guilty)
		agx_strike(adev, adev->trial_only, "stopped the GPU, but not when run again");
	if (adev->trial_only)
		agx_usage_put(adev->trial_only);
	adev->trial_only = NULL;
	adev->trial_guilty = false;
	adev->trial_users = 0;
	adev->trial_stuck = 0;
	adev->trial_gen++;
	adev->trial_hang = false;
}

static enum agx_trial agx_trial_state(const struct agx_queue *q)
{
	return q->trial_gen == q->adev->trial_gen ? q->trial : AGX_TRIAL_NONE;
}

static void agx_trial_end(struct agx_device *adev)
{
	struct agx_user *user = adev->trial ? adev->trial->user : NULL;

	if (user) {
		if (user->trial_gen != adev->trial_gen)
			user->trial_spent = 0;
		user->trial_gen = adev->trial_gen;
		user->trial_spent += jiffies - adev->trial_start;
	}
	if (adev->trial)
		agx_usage_put(adev->trial);
	adev->trial = NULL;
	adev->trial_queue = NULL;
	adev->trial_over = false;
}

static bool agx_trial_poor(const struct agx_usage *u)
{
	return u->user && u->user->trial_gen == u->user->adev->trial_gen &&
	       u->user->trial_spent >= AGX_TRIAL_USER;
}

static bool agx_usage_gone(const struct agx_usage *u)
{
	return smp_load_acquire(&u->gone) && time_after_eq(jiffies, u->gone_at);
}

static void agx_condemn(struct agx_queue *q, int error)
{
	struct agx_device *adev = q->adev;
	struct agx_job *job;

	lockdep_assert_held(&adev->flight_lock);
	adev->trial_hang = false;
	adev->trial_guilty = true;
	if (q->lost)
		return;
	list_for_each_entry(job, &adev->flight, flight) {
		if (job->q == q) {
			job->error = error;
			goto lost;
		}
	}
	list_for_each_entry(job, &adev->parked, flight) {
		if (job->q == q) {
			job->error = error;
			break;
		}
	}
lost:
	WRITE_ONCE(q->lost, true);
	wake_up(&q->room);
	agx_strike(adev, q->usage, error == -ETIMEDOUT ? "hung the GPU" : "made the GPU fault");
}

static void agx_suspect(struct agx_queue *q, bool stuck)
{
	struct agx_device *adev = q->adev;

	if (agx_trial_state(q) == AGX_TRIAL_NONE) {
		q->trial = AGX_TRIAL_DUE;
		q->trial_gen = adev->trial_gen;
		q->stuck = false;
		agx_note_user(adev, q->usage);
		if (!adev->trial_only) {
			kref_get(&q->usage->ref);
			adev->trial_only = q->usage;
		}
	}
	if (stuck && !q->stuck) {
		q->stuck = true;
		adev->trial_stuck++;
	}
}

static void agx_reap_stopped(struct agx_device *adev, bool fault)
{
	struct agx_job *job, *tmp;
	u64 now;

	agx_see_finished(adev);
	now = agx_now_ns();
	list_for_each_entry_safe(job, tmp, &adev->flight, flight) {
		if (job->victim || !job->seen_ns)
			continue;
		if (fault)
			agx_note_user(adev, job->q->usage);
		else
			agx_note_finished(job);
		if (agx_job_accept(adev, job, now))
			agx_job_finish(job, 0);
	}
}

static bool agx_stopped_again(struct agx_device *adev)
{
	struct agx_job *job;

	lockdep_assert_held(&adev->flight_lock);
	list_for_each_entry(job, &adev->flight, flight) {
		if (job->victim)
			return true;
	}
	return false;
}

static unsigned int agx_mark_victims(struct agx_device *adev, u32 culprit, u32 reason)
{
	int error = reason == AGX_RECOVERY_TIMEOUT ? -ETIMEDOUT : -EIO;
	unsigned int victims = 0;
	bool named = false, late = false, again = false, guilty;
	struct agx_job *job;

	lockdep_assert_held(&adev->flight_lock);
	agx_show_victims(adev);
	agx_reap_stopped(adev, true);
	if (agx_stopped_again(adev)) {
		adev->recovery_forced = true;
		return 0;
	}
	list_for_each_entry(job, &adev->flight, flight) {
		guilty = false;
		job->suspect = agx_job_victim(adev, job, culprit, &guilty);
		if (!guilty && agx_job_complete(adev, job)) {
			job->suspect = !job->victim && job->late;
			late = true;
			again |= job->suspect;
			agx_note_user(adev, job->q->usage);
			continue;
		}
		if (!job->suspect)
			continue;
		victims++;
		if (guilty)
			agx_condemn(job->q, error);
		named |= guilty;
	}
	if (!victims && !late)
		return 0;
	if (!victims && again)
		adev->trial_users++;
	adev->recovery_forced = true;
	if (victims || adev->trial)
		adev->recovery_error = named ? 0 : error;
	list_for_each_entry(job, &adev->flight, flight) {
		if (!named && agx_job_complete(adev, job))
			job->late = true;
		if (job->suspect && !named && !adev->trial)
			agx_suspect(job->q, false);
		job->victim = true;
	}
	return victims;
}

static bool agx_flight_complete(struct agx_device *adev)
{
	struct agx_job *job;

	list_for_each_entry(job, &adev->flight, flight)
		if (job->victim || !agx_job_complete(adev, job))
			return false;
	return true;
}

static void agx_judge(struct agx_device *adev)
{
	struct agx_job *job, *hung = agx_first_hung(adev);
	int error = hung ? -ETIMEDOUT : adev->recovery_error;
	unsigned long other;

	lockdep_assert_held(&adev->flight_lock);
	adev->recovery_error = 0;
	if (adev->trial) {
		job = list_first_entry_or_null(&adev->flight, struct agx_job, flight);
		if (job && error && !(adev->trial_over && agx_flight_complete(adev)))
			agx_condemn(job->q, error);
		else if (job && adev->trial_over)
			job->q->trial = AGX_TRIAL_SLOW;
		else if (!job && adev->trial_over && adev->trial_queue)
			adev->trial_queue->trial = AGX_TRIAL_NONE;
		agx_trial_end(adev);
		return;
	}
	if (!hung || agx_job_waits(hung))
		return;
	other = adev->long_user == hung->q->usage ? adev->long_other : adev->long_end;
	if (time_after_eq(other, hung->since))
		adev->trial_users++;
	if (time_after_eq(adev->long_end, hung->since))
		adev->trial_stuck++;
	list_for_each_entry(job, &adev->flight, flight) {
		if (agx_job_complete(adev, job)) {
			if (agx_job_long(job)) {
				agx_note_user(adev, job->q->usage);
				adev->trial_stuck++;
			}
		} else if (job->hung || agx_job_fetched(adev, job)) {
			agx_suspect(job->q, agx_job_long(job));
		}
	}
	adev->trial_hang = true;
}

static unsigned int agx_take_failed(struct agx_device *adev, struct list_head *failed)
{
	struct agx_job *job, *tmp;
	unsigned int left = 0;

	lockdep_assert_held(&adev->flight_lock);
	list_for_each_entry_safe(job, tmp, &adev->parked, flight) {
		if (!agx_queue_lost(job->q)) {
			left++;
			continue;
		}
		if (!job->error)
			job->error = -ECANCELED;
		list_move_tail(&job->flight, failed);
	}
	return left;
}

static unsigned int agx_park_jobs(struct agx_device *adev, struct list_head *failed)
{
	struct agx_job *job;

	lockdep_assert_held(&adev->flight_lock);
	agx_reap_stopped(adev, false);
	agx_judge(adev);
	list_for_each_entry(job, &adev->flight, flight) {
		job->hung = false;
		job->parked = true;
		job->rticket.held = false;
	}
	list_splice_init(&adev->flight, &adev->parked);
	agx_flight_note(adev);
	return agx_take_failed(adev, failed);
}

static unsigned int agx_finish_failed(struct agx_device *adev, struct list_head *failed)
{
	struct agx_job *job, *tmp;
	unsigned int n = 0;

	spin_lock(&adev->flight_lock);
	list_for_each_entry_safe(job, tmp, failed, flight) {
		agx_job_finish(job, job->error);
		n++;
	}
	spin_unlock(&adev->flight_lock);
	return n;
}

static void agx_reset_lanes(struct agx_device *adev)
{
	struct agx_queue *q;
	unsigned int i;

	memset(adev->slot_lane, 0, sizeof(adev->slot_lane));
	mutex_lock(&adev->queues_lock);
	list_for_each_entry(q, &adev->queues, node) {
		struct agx_rlanes *l;

		spin_lock(&adev->flight_lock);
		l = q->rlanes;
		spin_unlock(&adev->flight_lock);
		agx_lane_reset(adev, &q->lane);
		for (i = 0; i < AGX_QUEUE_WORKS; i++)
			agx_work_reset(&q->work[i]);
		if (l)
			agx_rlanes_reset(adev, l);
	}
	mutex_unlock(&adev->queues_lock);
}

static void agx_channels_show(struct agx_device *adev)
{
	static const u32 stages[] = { AGX_STAGE_TA, AGX_STAGE_FRAGMENT, AGX_STAGE_COMPUTE };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(stages); i++) {
		u32 off = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY, stages[i]);
		u32 read = readl(adev->sgx + off), done = readl(adev->sgx + off + 8);
		u32 tail = readl(adev->sgx + AGX_CURSOR_TAIL_MMIO +
				 agx_cursor_tail(AGX_LANE_PRIORITY, stages[i]));

		if (read != tail || done != tail)
			dev_info_ratelimited(adev->dev, "host reset with stage %u kicks queued: read %u done %u tail %u\n",
				 stages[i], read, done, tail);
	}
}

static bool agx_kicks_read(struct agx_device *adev)
{
	static const u32 stages[] = { AGX_STAGE_TA, AGX_STAGE_FRAGMENT, AGX_STAGE_COMPUTE };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(stages); i++) {
		u32 off = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY, stages[i]);
		u32 tail = readl(adev->sgx + AGX_CURSOR_TAIL_MMIO +
				 agx_cursor_tail(AGX_LANE_PRIORITY, stages[i]));

		if (readl(adev->sgx + off) != tail || readl(adev->sgx + off + 8) != tail)
			return false;
	}
	return true;
}

static int agx_stop_firmware(struct agx_device *adev, bool *took)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	unsigned long end = jiffies + msecs_to_jiffies(AGX_SETTLE_MS);
	unsigned long kicks = jiffies + msecs_to_jiffies(AGX_KICKS_MS);
	unsigned int late = 0;
	bool forced;
	u64 count;
	int ret;

	lockdep_assert_held(&adev->control_lock);
	spin_lock(&adev->flight_lock);
	forced = adev->recovery_forced;
	adev->recovery_forced = false;
	spin_unlock(&adev->flight_lock);
	agx_control_rekick(adev);
	for (;;) {
		count = ops->recovery_count(adev->status_b);
		rmb();
		if (ops->recovery_state(adev->status_b) == AGX_RECOVERY_STOPPED) {
			spin_lock(&adev->flight_lock);
			adev->recovery_forced |= forced;
			spin_unlock(&adev->flight_lock);
			return 0;
		}
		ret = -EAGAIN;
		if (agx_kicks_read(adev) || time_after(jiffies, kicks))
			ret = agx_control_stop(adev, ops->recovery_stop(count));
		if (!ret)
			break;
		if (ret != -EAGAIN || READ_ONCE(adev->crashed) ||
		    (time_after(jiffies, end) && ++late > AGX_SETTLE_TRIES)) {
			if (ops->recovery_state(adev->status_b) == AGX_RECOVERY_STOPPED)
				continue;
			dev_info_ratelimited(adev->dev, "the GPU's firmware does not take its messages (%d); resetting the GPU anyway\n",
					     ret);
			ret = agx_doorbell(adev, ops->recovery_stop(count));
			break;
		}
		usleep_range(50, 100);
	}
	*took = true;
	return ret ?: agx_recovery_wait(adev, AGX_RECOVERY_STOPPED, AGX_RECOVERY_STOP_MS);
}

static int agx_stop(struct agx_device *adev, bool *took)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	bool hang, forced;
	u64 event;
	int ret;

	*took = false;
	spin_lock(&adev->flight_lock);
	event = adev->recovery_event;
	adev->recovery_event = 0;
	hang = agx_hang_pending(adev);
	forced = adev->recovery_forced;
	spin_unlock(&adev->flight_lock);

	if (ops->recovery_state(adev->status_b) == AGX_RECOVERY_STOPPED)
		return 0;
	if (event && event > adev->recovery_handled)
		return agx_recovery_wait(adev, AGX_RECOVERY_STOPPED, AGX_RECOVERY_STOP_MS);
	if (!hang && !forced)
		return -EAGAIN;
	mutex_lock(&adev->control_lock);
	ret = agx_stop_firmware(adev, took);
	mutex_unlock(&adev->control_lock);
	return ret;
}

static void agx_reset_state(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;

	agx_channels_show(adev);
	if (agx_reset_work_cursors(adev))
		dev_warn(adev->dev, "work channel cursors did not reset\n");
	adev->cdm_epoch = 0;
	adev->render_epochs[0] = 0;
	adev->render_epochs[1] = 0;
	ops->recovery_clear(adev->subpipe);
	ops->recovery_rebuild(adev->status_b);
}

static void agx_reset_memory(struct agx_device *adev)
{
	agx_reset_lanes(adev);
	agx_render_reset(adev);
	agx_cdm_pools_reset(adev);
}

static int agx_resume(struct agx_device *adev, bool reset)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	int ret;

	if (reset)
		agx_reset_state(adev);
	wmb();
	ops->recovery_set_state(adev->status_b, AGX_RECOVERY_RESUME);
	wmb();
	ret = agx_recovery_wait(adev, AGX_RECOVERY_RECOVERED, AGX_RECOVERY_DONE_MS);
	if (ret)
		return ret;
	if (reset)
		agx_reset_memory(adev);
	WRITE_ONCE(adev->stopped_at, jiffies);
	smp_wmb();
	WRITE_ONCE(adev->recoveries, adev->recoveries + 1);
	wmb();
	ops->recovery_set_state(adev->status_b, AGX_RECOVERY_RUNNING);
	wmb();
	return 0;
}

static int agx_recover_once(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	unsigned int parked = 0, victims = 0, failed;
	u32 reason, culprit, fault;
	LIST_HEAD(failures);
	bool took, host;
	int ret;

	ret = agx_stop(adev, &took);
	if (ret == -EAGAIN)
		return ret;
	host = !ret && ops->recovery_host(adev->status_b);
	reason = ops->recovery_reason(adev->status_b);
	fault = ops->recovery_fault(adev->status_b);
	spin_lock(&adev->flight_lock);
	if (!ret && host)
		ops->rx_consume(adev->rx_state[AGX_RX_EVENT], ops->rx_write(adev->rx_state[AGX_RX_EVENT]));
	else if (!ret && !agx_drain_events(adev))
		WRITE_ONCE(adev->wedged, true);
	culprit = adev->recovery_culprit;
	adev->recovery_culprit = U32_MAX;
	adev->recovery_event = 0;
	if (!ret && host) {
		parked = agx_park_jobs(adev, &failures);
	} else if (!ret) {
		victims = agx_mark_victims(adev, culprit, reason);
		adev->recovery_forced |= took;
	}
	if (!ret)
		WRITE_ONCE(adev->recovery_handled, ops->recovery_count(adev->status_b));
	spin_unlock(&adev->flight_lock);
	if (!ret)
		ret = agx_resume(adev, host) ?: agx_control_rekick(adev);
	if (ret)
		dev_err(adev->dev, "GPU recovery failed (%d, %s stop, count %llu, state %u); the GPU stays down until reboot\n",
			ret, took ? "host" : "firmware", ops->recovery_count(adev->status_b),
			ops->recovery_state(adev->status_b));
	failed = agx_finish_failed(adev, &failures);
	if (ret)
		return ret;
	if (host)
		dev_warn_ratelimited(adev->dev, "GPU reset: %u jobs failed, %u run again (recovery %u)\n",
				     failed, parked, adev->recoveries);
	else
		dev_warn_ratelimited(adev->dev, "GPU stopped by its firmware (%s, culprit event slot %d, fault record %#x, %u jobs hit, recovery %u)\n",
				     reason == AGX_RECOVERY_FAULT ? "page fault" :
				     reason == AGX_RECOVERY_TIMEOUT ? "timeout" : "other",
				     (int)culprit, fault, victims, adev->recoveries);
	return 0;
}

static bool agx_recovery_due(struct agx_device *adev)
{
	bool due;

	spin_lock(&adev->flight_lock);
	due = adev->recovery_event || adev->recovery_forced || agx_hang_pending(adev) ||
	      READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged);
	spin_unlock(&adev->flight_lock);
	return due;
}

static bool agx_flight_settle(struct agx_device *adev)
{
	unsigned int left = READ_ONCE(adev->nr_flight), now;

	while (!list_empty_careful(&adev->flight) && !agx_recovery_due(adev) &&
	       time_before(jiffies, adev->trial_end)) {
		agx_uapi_kick(adev);
		wait_event_timeout(adev->flight_wq, list_empty_careful(&adev->flight) ||
						    READ_ONCE(adev->recovery_event), 1);
		now = READ_ONCE(adev->nr_flight);
		if (adev->trial_slow && now != left)
			adev->trial_end = jiffies + adev->trial_window;
		left = now;
	}
	return list_empty_careful(&adev->flight) && !agx_recovery_due(adev);
}

static struct agx_job *agx_next_parked(struct agx_device *adev, const struct agx_queue *q)
{
	struct agx_job *job, *next = NULL;

	spin_lock(&adev->flight_lock);
	list_for_each_entry(job, &adev->parked, flight) {
		if (!q || (job->q == q && (job->tried || !adev->trial_slow))) {
			next = job;
			break;
		}
	}
	spin_unlock(&adev->flight_lock);
	return next;
}

static int agx_job_publish(struct agx_job *job);

static bool agx_publish_parked(struct agx_device *adev, const struct agx_queue *q)
{
	struct agx_job *job;
	int ret;

	WRITE_ONCE(adev->finished_at[0], jiffies);
	WRITE_ONCE(adev->finished_at[1], jiffies);
	adev->tiled_at = jiffies;
	while (!agx_recovery_due(adev) && (job = agx_next_parked(adev, q))) {
		ret = agx_queue_lost(job->q) ? -ECANCELED : agx_job_publish(job);
		if (!ret)
			continue;
		spin_lock(&adev->flight_lock);
		agx_job_finish(job, ret);
		spin_unlock(&adev->flight_lock);
		if (ret != -EINVAL && ret != -ECANCELED)
			return false;
	}
	return true;
}

static unsigned long agx_slow_window(struct agx_device *adev, const struct agx_queue *q, bool whole)
{
	unsigned long full = q->sched.timeout;

	if (whole || !adev->trial_hang || q->usage->strikes + 1 >= AGX_STRIKES_MAX)
		return full;
	return min(full, msecs_to_jiffies(AGX_TRIAL_RENDER_MS));
}

static void agx_drop_suspects(struct agx_device *adev, struct list_head *failed)
{
	bool dropped = false;
	struct agx_job *job;

	list_for_each_entry(job, &adev->parked, flight) {
		struct agx_usage *u = job->q->usage;
		bool gone = agx_usage_gone(u);

		if (agx_trial_state(job->q) == AGX_TRIAL_NONE || agx_queue_lost(job->q) ||
		    (!gone && !agx_trial_poor(u)))
			continue;
		if (!gone)
			dev_info_ratelimited(adev->dev, "%s[%d]: dropped, not run alone; its user's programs took %u s of that already\n",
					     u->comm, u->pid, jiffies_to_msecs(u->user->trial_spent) / 1000);
		job->error = gone ? -ECANCELED : -ETIMEDOUT;
		WRITE_ONCE(job->q->lost, true);
		wake_up(&job->q->room);
		dropped = true;
		if (gone || u->dropped_gen == adev->trial_gen)
			continue;
		u->dropped_gen = adev->trial_gen;
		agx_strike(adev, u, "was dropped after a hang");
	}
	if (!dropped)
		return;
	adev->trial_hang = false;
	adev->trial_guilty = true;
	agx_take_failed(adev, failed);
}

static void agx_mark_tried(struct agx_device *adev, const struct agx_queue *q)
{
	unsigned int count[2] = {};
	bool skipped[2] = {};
	struct agx_job *job;

	list_for_each_entry(job, &adev->parked, flight) {
		unsigned int kind = job->render;

		if (job->q != q)
			continue;
		job->tried = !skipped[kind] && count[kind]++ <= kind &&
			     !(skipped[!kind] && job->barrier[kind] != DRM_ASAHI_BARRIER_NONE);
		skipped[kind] |= !job->tried;
	}
}

static struct agx_queue *agx_next_trial(struct agx_device *adev, struct list_head *failed)
{
	struct agx_job *job, *slow = NULL;
	struct agx_queue *next = NULL;
	bool several = false, compute = false;

	lockdep_assert_held(&adev->flight_lock);
	agx_drop_suspects(adev, failed);
	list_for_each_entry(job, &adev->parked, flight) {
		enum agx_trial state = agx_trial_state(job->q);

		if (state == AGX_TRIAL_DUE) {
			next = job->q;
			break;
		}
		if (state != AGX_TRIAL_SLOW)
			continue;
		slow = slow ?: job;
		several |= slow->q != job->q;
		compute |= slow->q == job->q && !job->render;
	}
	if (!next && slow && slow->q->stuck && adev->trial_hang && adev->trial_stuck == 1) {
		agx_condemn(slow->q, -ETIMEDOUT);
		agx_take_failed(adev, failed);
		return NULL;
	}
	adev->trial_slow = !next;
	if (!next && slow)
		next = slow->q;
	if (next) {
		kref_get(&next->usage->ref);
		adev->trial = next->usage;
		adev->trial_over = false;
		adev->trial_window = adev->trial_slow ? agx_slow_window(adev, slow->q, several || compute) :
							msecs_to_jiffies(AGX_TRIAL_MS);
		adev->trial_start = jiffies;
		adev->trial_end = jiffies + adev->trial_window;
		adev->trial_queue = next;
		agx_mark_tried(adev, next);
	}
	return next;
}

static bool agx_trial_wait(struct agx_device *adev)
{
	bool passed = agx_flight_settle(adev);

	if (!passed && agx_recovery_due(adev)) {
		spin_lock(&adev->flight_lock);
		adev->trial_over |= agx_hang_pending(adev);
		spin_unlock(&adev->flight_lock);
		return false;
	}
	spin_lock(&adev->flight_lock);
	if (passed) {
		if (adev->trial_queue)
			adev->trial_queue->trial = AGX_TRIAL_NONE;
		agx_trial_end(adev);
	} else {
		if (adev->trial_slow)
			adev->recovery_error = -ETIMEDOUT;
		adev->trial_over = true;
		adev->recovery_forced = true;
	}
	spin_unlock(&adev->flight_lock);
	return passed;
}

static bool agx_run_parked(struct agx_device *adev)
{
	LIST_HEAD(failures);

	while (!agx_recovery_due(adev)) {
		if (!adev->trial) {
			struct agx_queue *q;

			spin_lock(&adev->flight_lock);
			q = agx_next_trial(adev, &failures);
			if (!q)
				agx_trials_clear(adev);
			spin_unlock(&adev->flight_lock);
			agx_finish_failed(adev, &failures);
			if (!q)
				return agx_publish_parked(adev, NULL) && !agx_recovery_due(adev);
			if (!agx_publish_parked(adev, q))
				return false;
		}
		if (!agx_trial_wait(adev))
			return false;
	}
	return false;
}

static void agx_quiesce(struct agx_device *adev)
{
	unsigned long end = jiffies + msecs_to_jiffies(AGX_QUIESCE_MS);
	bool idle, stopped;

	for (;;) {
		spin_lock(&adev->flight_lock);
		idle = list_empty(&adev->flight);
		stopped = adev->recovery_event;
		spin_unlock(&adev->flight_lock);
		if (stopped)
			return;
		if (idle || time_after(jiffies, end))
			break;
		agx_uapi_kick(adev);
		usleep_range(1000, 2000);
	}
	if (!idle)
		dev_info_ratelimited(adev->dev, "jobs still in flight after %u ms; resetting the GPU anyway\n",
			 AGX_QUIESCE_MS);
}

static void agx_queues_wake(struct agx_device *adev)
{
	struct agx_queue *q;

	mutex_lock(&adev->queues_lock);
	list_for_each_entry(q, &adev->queues, node)
		wake_up(&q->room);
	mutex_unlock(&adev->queues_lock);
}

static void agx_recovery_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(work, struct agx_device, recovery_work);
	unsigned int round;
	bool quiesce;
	int ret = 0;

	down_write(&adev->publish_sem);
	spin_lock(&adev->flight_lock);
	quiesce = adev->recovery_forced;
	spin_unlock(&adev->flight_lock);
	if (quiesce)
		agx_quiesce(adev);
	for (round = 0; round < AGX_RECOVERY_ROUNDS; round++) {
		if (READ_ONCE(adev->wedged) || READ_ONCE(adev->crashed))
			break;
		ret = agx_recover_once(adev);
		if (ret && ret != -EAGAIN)
			break;
		if (agx_run_parked(adev) && ret == -EAGAIN)
			break;
	}
	if ((ret && ret != -EAGAIN) || round == AGX_RECOVERY_ROUNDS)
		WRITE_ONCE(adev->wedged, true);
	if (READ_ONCE(adev->wedged) || READ_ONCE(adev->crashed)) {
		struct agx_job *job, *tmp;

		spin_lock(&adev->flight_lock);
		list_for_each_entry_safe(job, tmp, &adev->parked, flight)
			agx_job_finish(job, -EIO);
		adev->trial_guilty = true;
		agx_trial_end(adev);
		agx_trials_clear(adev);
		spin_unlock(&adev->flight_lock);
	}
	up_write(&adev->publish_sem);
	agx_queues_wake(adev);
	agx_uapi_kick(adev);
}

void agx_uapi_kick(struct agx_device *adev)
{
	if (adev->done_wq)
		mod_delayed_work(adev->done_wq, &adev->done_work, 0);
}

static bool agx_slot_ok(struct agx_device *adev, const struct agx_lane *l, u32 slot, bool used)
{
	return !used || READ_ONCE(adev->slot_lane[slot]) != l->queue_va || l->last_slot == slot;
}

static bool agx_event_ok(struct agx_device *adev, const struct agx_queue *q, unsigned int i)
{
	const struct agx_rlanes *r = q->rlanes;

	return agx_slot_ok(adev, &q->lane, AGX_LANE_EVENT(i), q->lane.published) &&
	       (!r || (agx_slot_ok(adev, &r->ta, AGX_LANE_EVENT_TA(i), r->published) &&
		       agx_slot_ok(adev, &r->fragment, AGX_LANE_EVENT_FRAGMENT(i), r->published)));
}

static bool agx_lease_get(struct agx_device *adev, struct agx_queue *q)
{
	struct agx_usage *u = q->usage;
	bool rich = u->nr_events >= AGX_EVENTS_FAIR || u->nr_leased >= AGX_FLIGHT_FAIR ||
		    (u->user && (u->user->nr_events >= AGX_EVENTS_USER ||
				 u->user->nr_leased >= AGX_FLIGHT_USER));
	unsigned int i = 1;

	lockdep_assert_held(&adev->flight_lock);
	if (rich && adev->lease_poor &&
	    time_before(jiffies, adev->lease_poor + msecs_to_jiffies(AGX_POOR_MS)))
		return false;
	if (adev->nr_leased >= AGX_FLIGHT_MAX)
		goto full;
	if (q->holders)
		return !adev->lease_fence;
	for_each_clear_bit_from(i, &adev->queue_events, AGX_QUEUE_EVENTS)
		if (agx_event_ok(adev, q, i))
			break;
	if (i >= AGX_QUEUE_EVENTS)
		goto full;
	set_bit(i, &adev->queue_events);
	q->event = i;
	u->nr_events++;
	if (u->user)
		u->user->nr_events++;
	agx_queue_events(q);
	if (!rich)
		adev->lease_poor = 0;
	return true;

full:
	if (!rich)
		adev->lease_poor = jiffies | 1;
	return false;
}

static struct dma_fence *agx_timed_job(struct agx_job *job)
{
	struct agx_queue *q = job->q;

	if (!q->timed || (job->render && job->barrier[1] == DRM_ASAHI_BARRIER_NONE))
		return NULL;
	if (!dma_fence_is_signaled(q->timed))
		return dma_fence_get(q->timed);
	dma_fence_put(q->timed);
	q->timed = NULL;
	return NULL;
}

static bool agx_scenes_full(const struct agx_job *job)
{
	return job->render && job->q->rlanes->rctx->nr_leased >= AGX_NR_SCENES;
}

static struct dma_fence *agx_scene_job(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;
	struct list_head *lists[] = { &adev->flight, &adev->parked };
	struct agx_job *other;
	unsigned int i;

	lockdep_assert_held(&adev->flight_lock);
	if (!agx_scenes_full(job))
		return NULL;
	for (i = 0; i < ARRAY_SIZE(lists); i++)
		list_for_each_entry(other, lists[i], flight)
			if (other->render && other->q->rlanes->rctx == q->rlanes->rctx)
				return dma_fence_get(other->done);
	return NULL;
}

static struct dma_fence *agx_prepare_job(struct drm_sched_job *sj, struct drm_sched_entity *e)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;
	struct dma_fence *f = NULL, *wait;

	if (job->leased || sj->s_fence->finished.error || agx_queue_lost(q) ||
	    READ_ONCE(adev->wedged) || READ_ONCE(adev->crashed))
		return NULL;
	wait = agx_timed_job(job);
	if (wait)
		return wait;
	for (;;) {
		spin_lock(&adev->flight_lock);
		wait = agx_scene_job(job);
		if (wait) {
			spin_unlock(&adev->flight_lock);
			kfree(f);
			return wait;
		}
		if (!agx_scenes_full(job) && agx_lease_get(adev, q)) {
			q->holders++;
			q->usage->nr_leased++;
			if (q->usage->user)
				q->usage->user->nr_leased++;
			if (job->render)
				q->rlanes->rctx->nr_leased++;
			adev->nr_leased++;
			job->leased = true;
			spin_unlock(&adev->flight_lock);
			kfree(f);
			return NULL;
		}
		if (!adev->lease_fence && f) {
			dma_fence_init(f, &agx_fence_ops, NULL, adev->lease_context,
				       ++adev->lease_seqno);
			adev->lease_fence = f;
			f = NULL;
		}
		wait = adev->lease_fence ? dma_fence_get(adev->lease_fence) : NULL;
		spin_unlock(&adev->flight_lock);
		if (wait) {
			kfree(f);
			return wait;
		}
		f = kzalloc(sizeof(*f), GFP_KERNEL);
		if (!f) {
			msleep(1);
			return dma_fence_get_stub();
		}
	}
}

static void agx_job_deps(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	struct agx_wait w;

	if (!job->render) {
		job->args.nr_deps = 0;
		if (job->barrier[0] != DRM_ASAHI_BARRIER_NONE && q->rlanes &&
		    agx_lane_target(&q->rlanes->fragment, 1, &w))
			job->args.deps[job->args.nr_deps++] = w;
		return;
	}
	job->rargs.nr_deps[0] = 0;
	job->rargs.nr_deps[1] = 0;
	if (job->barrier[0] != DRM_ASAHI_BARRIER_NONE &&
	    agx_lane_target(&q->rlanes->fragment, 0, &w)) {
		int s = job->rargs.cmd.flags & DRM_ASAHI_RENDER_VDM_BARRIER_FRAGMENT ? 1 : 0;

		job->rargs.deps[s][job->rargs.nr_deps[s]++] = w;
	}
	if (job->barrier[1] != DRM_ASAHI_BARRIER_NONE && agx_lane_target(&q->lane, 1, &w))
		job->rargs.deps[0][job->rargs.nr_deps[0]++] = w;
}

static int agx_job_repark(struct agx_job *job)
{
	struct agx_device *adev = job->q->adev;

	spin_lock(&adev->flight_lock);
	if (list_empty(&job->flight)) {
		adev->nr_flight++;
		list_add_tail(&job->flight, &adev->parked);
	}
	job->parked = true;
	adev->recovery_forced = true;
	queue_work(system_highpri_wq, &adev->recovery_work);
	spin_unlock(&adev->flight_lock);
	return 0;
}

static void agx_published(struct agx_device *adev)
{
	lockdep_assert_held(&adev->flight_lock);
	adev->publishing = NULL;
	if (adev->publish_missed)
		agx_uapi_kick(adev);
	adev->publish_missed = false;
}

static int agx_job_publish(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;
	int ret;

	spin_lock(&adev->flight_lock);
	job->published_ns = agx_now_ns();
	adev->publishing = job;
	spin_unlock(&adev->flight_lock);
	agx_job_deps(job);
	if (job->render) {
		ret = agx_render_publish(adev, &job->rargs, &job->rticket);
	} else {
		job->args.work = &q->work[q->next_work++ % AGX_QUEUE_WORKS];
		ret = agx_cdm_publish(adev, &job->args, &job->ticket);
	}
	if (ret) {
		if (ret != -EINVAL && ret != -EBUSY)
			WRITE_ONCE(adev->wedged, true);
		spin_lock(&adev->flight_lock);
		agx_published(adev);
		spin_unlock(&adev->flight_lock);
		dev_err_ratelimited(adev->dev, "cannot publish a %s job: %d%s\n",
				    job->render ? "render" : "compute", ret,
				    ret == -EINVAL ? "" : ret == -EBUSY ? "; resetting the GPU" :
				    "; the GPU stays down");
		return ret == -EBUSY ? agx_job_repark(job) : ret;
	}
	job->since = jiffies;
	job->seen_ns = 0;
	job->passed = false;
	job->tiled = false;
	spin_lock(&adev->flight_lock);
	if (list_empty(&job->flight))
		adev->nr_flight++;
	job->parked = false;
	job->victim = false;
	list_move_tail(&job->flight, &adev->flight);
	agx_published(adev);
	agx_flight_note(adev);
	spin_unlock(&adev->flight_lock);
	queue_delayed_work(adev->done_wq, &adev->done_work, msecs_to_jiffies(AGX_POLL_MS));
	queue_delayed_work(system_dfl_wq, &adev->hang_work, q->sched.timeout);
	return 0;
}

static struct dma_fence *agx_run_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;
	int error = sj->s_fence->finished.error;

	dma_fence_init(job->done, &agx_fence_ops, NULL, dma_fence_context_alloc(1), 1);
	job->done_init = true;
	down_read(&adev->publish_sem);
	if (!error && (READ_ONCE(adev->wedged) || READ_ONCE(adev->crashed)))
		error = -ENODEV;
	if (!error && agx_queue_lost(q))
		error = -ECANCELED;
	if (!error && WARN_ON_ONCE(!job->leased))
		error = -ECANCELED;
	if (!error) {
		bool behind;

		spin_lock(&adev->flight_lock);
		behind = adev->recovery_forced || !list_empty(&adev->parked);
		spin_unlock(&adev->flight_lock);
		error = behind ? agx_job_repark(job) : agx_job_publish(job);
	}
	up_read(&adev->publish_sem);
	if (error) {
		agx_job_uncount(job);
		spin_lock(&adev->flight_lock);
		agx_lease_put(job);
		spin_unlock(&adev->flight_lock);
		dma_fence_set_error(job->done, error);
		dma_fence_signal(job->done);
		return dma_fence_get(job->done);
	}
	if (!job->render && (job->ts[0] || job->ts[1])) {
		dma_fence_put(q->timed);
		q->timed = dma_fence_get(job->done);
	}
	return dma_fence_get(job->done);
}

static void agx_note_tiled(struct agx_device *adev)
{
	struct agx_job *job;

	list_for_each_entry(job, &adev->flight, flight) {
		if (!job->render || job->tiled || !agx_render_tiled(&job->rargs, &job->rticket))
			continue;
		job->tiled = true;
		job->since = jiffies;
		job->passed = false;
		adev->tiled_at = jiffies;
	}
}

static void agx_hang_arm(struct agx_device *adev)
{
	unsigned long now = jiffies, at = 0, end;
	struct agx_job *job;
	bool any = false;

	lockdep_assert_held(&adev->flight_lock);
	list_for_each_entry(job, &adev->flight, flight) {
		if (job->hung || job->victim)
			continue;
		end = agx_job_deadline(job);
		if (time_after(end, now + job->q->sched.timeout))
			end = now + job->q->sched.timeout;
		if (!any || time_before(end, at))
			at = end;
		any = true;
	}
	if (any)
		mod_delayed_work(system_dfl_wq, &adev->hang_work,
				 time_before(now, at) ? at - now : AGX_HANG_RETRY);
}

static void agx_hang_report(struct agx_device *adev, struct agx_job *job)
{
	struct agx_cdm_state s;
	struct agx_rstate r;

	if (job->render) {
		agx_render_released(adev, &job->rargs, &job->rticket, &r);
		agx_render_report(adev, &job->rargs, &job->rticket, &r, "timed out");
	} else {
		agx_cdm_released(adev, &job->args, &job->ticket, &s);
		agx_cdm_report(adev, &job->args, &s, "timed out");
	}
	if (agx_dump_on_timeout) {
		agx_rx_report(adev);
		agx_drain_rx(adev);
	}
}

static void agx_hang_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(to_delayed_work(work), struct agx_device, hang_work);
	struct agx_job *job, *tmp;
	bool found = false;
	int slot = -1;

	spin_lock(&adev->flight_lock);
	if (list_empty(&adev->flight)) {
		spin_unlock(&adev->flight_lock);
		return;
	}
	if (agx_stop_begun(adev) || (hang_recovery && agx_hang_pending(adev))) {
		queue_work(system_highpri_wq, &adev->recovery_work);
		mod_delayed_work(system_dfl_wq, &adev->hang_work, AGX_HANG_RETRY);
		spin_unlock(&adev->flight_lock);
		return;
	}
	agx_note_tiled(adev);
	list_for_each_entry_safe(job, tmp, &adev->flight, flight) {
		if (job->hung || job->victim || agx_job_waits(job))
			continue;
		if (agx_job_complete(adev, job)) {
			agx_uapi_kick(adev);
			continue;
		}
		agx_hang_report(adev, job);
		if (job->render)
			slot = job->rargs.lanes->rctx->tvb.slot;
		found = true;
		if (hang_recovery) {
			job->hung = true;
			queue_work(system_highpri_wq, &adev->recovery_work);
			wake_up(&adev->flight_wq);
		} else {
			dev_err(adev->dev, "%s job timed out; the GPU stays down until reboot\n",
				job->render ? "render" : "compute");
			WRITE_ONCE(adev->wedged, true);
			agx_job_finish(job, -ETIMEDOUT);
		}
		break;
	}
	agx_hang_arm(adev);
	spin_unlock(&adev->flight_lock);
	if (found && agx_dump_on_timeout)
		agx_render_trace(adev, slot);
}

static enum drm_gpu_sched_stat agx_timedout_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);

	mod_delayed_work(system_dfl_wq, &job->q->adev->hang_work, 0);
	return DRM_GPU_SCHED_STAT_NO_HANG;
}

static void agx_queue_free(struct kref *ref)
{
	struct agx_queue *q = container_of(ref, struct agx_queue, mem);
	struct agx_device *adev = q->adev;

	spin_lock(&adev->flight_lock);
	if (adev->trial_queue == q)
		adev->trial_queue = NULL;
	spin_unlock(&adev->flight_lock);
	agx_vm_put(q->vm);
	agx_uncharge(q->usage, AGX_RES_QUEUES, 1);
	wake_up(&adev->flight_wq);
	agx_usage_put(q->usage);
	dma_fence_put(q->timed);
	kfree(q->rlanes);
	kfree(q);
}

static void agx_free_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_queue *q = job->q;
	unsigned int i;

	drm_sched_job_cleanup(sj);
	agx_job_uncount(job);
	if (job->leased) {
		spin_lock(&q->adev->flight_lock);
		agx_lease_put(job);
		spin_unlock(&q->adev->flight_lock);
	}
	for (i = 0; i < ARRAY_SIZE(job->ts); i++)
		agx_ts_put_later(job->ts[i]);
	if (job->done_init)
		dma_fence_put(job->done);
	else
		kfree(job->done);
	kfree(job);
	if (atomic_dec_return(&q->pending) < AGX_QUEUE_PENDING)
		wake_up(&q->room);
	kref_put(&q->mem, agx_queue_free);
}

static void agx_cancel_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_device *adev = job->q->adev;

	spin_lock(&adev->flight_lock);
	if (!list_empty(&job->flight))
		agx_job_finish(job, -ECANCELED);
	agx_lease_put(job);
	spin_unlock(&adev->flight_lock);
	if (job->done_init && !dma_fence_is_signaled(job->done)) {
		dma_fence_set_error(job->done, -ECANCELED);
		dma_fence_signal(job->done);
	}
}

static const struct drm_sched_backend_ops agx_sched_ops = {
	.prepare_job = agx_prepare_job,
	.run_job = agx_run_job,
	.timedout_job = agx_timedout_job,
	.free_job = agx_free_job,
	.cancel_job = agx_cancel_job,
};

static void agx_queue_release_work(struct work_struct *work);

static struct agx_queue *agx_queue_new(struct agx_device *adev, struct agx_vm *vm,
				       struct agx_usage *usage)
{
	struct drm_sched_init_args args = {
		.ops = &agx_sched_ops,
		.submit_wq = adev->submit_wq,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = clamp(READ_ONCE(queue_depth), 1U, min(AGX_QUEUE_WORKS, AGX_RENDER_WORKS)),
		.timeout = msecs_to_jiffies(READ_ONCE(job_timeout_ms)),
		.name = "agx-compute",
		.dev = adev->dev,
	};
	struct drm_gpu_scheduler *sched;
	struct agx_queue *q;
	unsigned int i;
	u32 uuid;
	int ret;

	if (READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged))
		return ERR_PTR(-ENODEV);
	if (READ_ONCE(usage->banned))
		return ERR_PTR(-EACCES);
	ret = agx_charge(usage, AGX_RES_QUEUES, 1);
	if (ret)
		return ERR_PTR(ret);
	q = kzalloc(sizeof(*q), GFP_KERNEL_ACCOUNT);
	if (!q) {
		agx_uncharge(usage, AGX_RES_QUEUES, 1);
		return ERR_PTR(-ENOMEM);
	}
	init_waitqueue_head(&q->room);
	q->adev = adev;
	kref_init(&q->ref);
	kref_init(&q->mem);
	mutex_init(&q->submit_lock);
	kref_get(&usage->ref);
	q->usage = usage;

	mutex_lock(&adev->arena_lock);
	uuid = adev->next_uuid++;
	mutex_unlock(&adev->arena_lock);

	mutex_lock(&vm->lock);
	ret = agx_vm_activate(vm);
	mutex_unlock(&vm->lock);
	if (!ret)
		ret = agx_lane_init(adev, &q->lane, uuid, AGX_LANE_EVENT(0));
	for (i = 0; !ret && i < AGX_QUEUE_WORKS; i++) {
		u64 va;

		mutex_lock(&vm->lock);
		ret = agx_vm_client(vm, &va);
		if (!ret) {
			q->work[i].save_va = va;
			ret = agx_work_init(adev, &q->work[i], agx_vm_alloc, vm, va);
		}
		mutex_unlock(&vm->lock);
	}
	if (!ret)
		ret = drm_sched_init(&q->sched, &args);
	if (ret)
		goto err;
	sched = &q->sched;
	ret = drm_sched_entity_init(&q->entity, DRM_SCHED_PRIORITY_NORMAL, &sched, 1, NULL);
	if (ret) {
		drm_sched_fini(&q->sched);
		goto err;
	}
	INIT_WORK(&q->release, agx_queue_release_work);
	q->compute_context = dma_fence_context_alloc(1);
	kref_get(&vm->ref);
	q->vm = vm;
	mutex_lock(&adev->queues_lock);
	list_add_tail(&q->node, &adev->queues);
	mutex_unlock(&adev->queues_lock);
	return q;

err:
	if (q->lane.store)
		agx_lane_retire(adev, &q->lane);
	for (i = 0; i < AGX_QUEUE_WORKS; i++)
		if (q->work[i].store)
			agx_work_retire(adev, &q->work[i]);
	mutex_lock(&vm->lock);
	for (i = 0; i < AGX_QUEUE_WORKS; i++)
		if (q->work[i].save_va)
			agx_vm_client_put(vm, q->work[i].save_va);
	mutex_unlock(&vm->lock);
	agx_uncharge(usage, AGX_RES_QUEUES, 1);
	agx_usage_put(usage);
	kfree(q);
	return ERR_PTR(ret);
}

struct agx_queue *agx_queue_create(struct agx_device *adev, struct agx_vm *vm,
				   struct agx_usage *usage)
{
	struct agx_queue *q;

	if (!agx_room_take(usage, AGX_QUEUE_ROOM))
		return ERR_PTR(-ENOMEM);
	q = agx_queue_new(adev, vm, usage);
	agx_room_give(usage, AGX_QUEUE_ROOM);
	return q;
}

static bool agx_queue_leave(struct agx_device *adev, struct agx_queue *q)
{
	const struct agx_lane *owners[] = { &q->lane, q->rlanes ? &q->rlanes->ta : NULL };
	unsigned int next = 0, tries = 0;
	bool posted = false;
	u32 target = 0;
	int ret;

	down_read(&adev->publish_sem);
	for (;;) {
		ret = -ENODEV;
		if (READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged))
			break;
		ret = 0;
		while (next < ARRAY_SIZE(owners)) {
			ret = owners[next] ? agx_lane_destroy_context(adev, owners[next], &target) : 0;
			posted |= ret > 0;
			if (ret < 0)
				break;
			next++;
		}
		if (ret >= 0)
			ret = posted ? agx_control_wait(adev, target, AGX_DESTROY_TIMEOUT_MS) : 0;
		if (!ret || tries++ == AGX_DESTROY_TRIES)
			break;
		up_read(&adev->publish_sem);
		if (ret != -EAGAIN) {
			spin_lock(&adev->flight_lock);
			adev->recovery_forced = true;
			spin_unlock(&adev->flight_lock);
		}
		queue_work(system_highpri_wq, &adev->recovery_work);
		flush_work(&adev->recovery_work);
		down_read(&adev->publish_sem);
	}
	mutex_lock(&adev->queues_lock);
	list_del(&q->node);
	mutex_unlock(&adev->queues_lock);
	up_read(&adev->publish_sem);
	return !ret;
}

long agx_queue_drain(struct agx_queue *q, long left)
{
	return drm_sched_entity_flush(&q->entity, left);
}

void agx_queue_kill(struct agx_queue *q)
{
	drm_sched_entity_kill(&q->entity);
}

static void agx_sched_fini(struct drm_gpu_scheduler *sched)
{
	drm_sched_wqueue_stop(sched);
	cancel_delayed_work_sync(&sched->work_tdr);
	synchronize_rcu_expedited();
	drm_sched_fini(sched);
}

static void agx_queue_release_work(struct work_struct *work)
{
	struct agx_queue *q = container_of(work, struct agx_queue, release);
	struct agx_device *adev = q->adev;
	unsigned int k;
	bool destroyed;

	drm_sched_entity_fini(&q->entity);
	for (k = 0; k < ARRAY_SIZE(q->last); k++)
		if (q->last[k])
			dma_fence_wait(q->last[k], false);
	wait_event(adev->flight_wq, !READ_ONCE(q->holders));
	mutex_lock(&q->submit_lock);
	for (k = 0; k < ARRAY_SIZE(q->last); k++) {
		dma_fence_put(q->last[k]);
		q->last[k] = NULL;
	}
	mutex_unlock(&q->submit_lock);

	agx_sched_fini(&q->sched);
	destroyed = agx_queue_leave(adev, q);
	if (destroyed) {
		unsigned int i;

		if (q->rlanes) {
			mutex_lock(&q->vm->lock);
			agx_rlanes_unmap(q->rlanes);
			mutex_unlock(&q->vm->lock);
		}
		agx_lane_retire(adev, &q->lane);
		for (i = 0; i < AGX_QUEUE_WORKS; i++)
			agx_work_retire(adev, &q->work[i]);
		if (q->rlanes)
			agx_rlanes_retire(adev, q->rlanes);
		mutex_lock(&q->vm->lock);
		for (i = 0; i < AGX_QUEUE_WORKS; i++)
			agx_vm_client_put(q->vm, q->work[i].save_va);
		mutex_unlock(&q->vm->lock);
	} else {
		kref_get(&q->vm->ref);
		dev_warn_ratelimited(adev->dev, "queue %u's firmware contexts were not destroyed; its memory is kept\n",
			 q->lane.uuid);
	}
	spin_lock(&adev->flight_lock);
	agx_lease_drop(q);
	agx_lease_wake(adev);
	spin_unlock(&adev->flight_lock);
	mutex_destroy(&q->submit_lock);
	kref_put(&q->mem, agx_queue_free);
}

static void agx_queue_release(struct kref *ref)
{
	struct agx_queue *q = container_of(ref, struct agx_queue, ref);

	queue_work(q->adev->release_wq, &q->release);
}

void agx_queue_put(struct agx_queue *q)
{
	kref_put(&q->ref, agx_queue_release);
}

struct agx_cmd {
	struct agx_cdm_args args;
	struct agx_rargs rargs;
	struct agx_ts *ts[4];
	bool render;
	u16 barrier[2];
};

static int agx_parse_time(struct agx_file *f, const struct drm_asahi_timestamp *t,
			  struct agx_ts **ts, u64 *va)
{
	struct agx_ts *o;

	if (!t->handle) {
		if (t->offset)
			return -EINVAL;
		return 0;
	}
	if (t->offset % sizeof(u64))
		return -EINVAL;
	xa_lock(&f->objects);
	o = xa_load(&f->objects, t->handle);
	if (o)
		kref_get(&o->ref);
	xa_unlock(&f->objects);
	if (!o)
		return -ENOENT;
	*ts = o;
	if (t->offset + sizeof(u64) > o->size)
		return -EINVAL;
	*va = o->va + t->offset;
	return 0;
}

static int agx_parse_compute(struct agx_queue *q, struct agx_file *f, const void *payload,
			     u32 size, struct agx_cmd *cmd)
{
	struct agx_cdm_args *a = &cmd->args;
	struct drm_asahi_cmd_compute c = {};
	const u8 *tail = payload;
	u32 i;
	int ret;

	for (i = sizeof(c); i < size; i++)
		if (tail[i])
			return -EINVAL;
	memcpy(&c, payload, min_t(u32, size, sizeof(c)));
	if (c.flags)
		return -EINVAL;
	if (c.helper.binary || c.helper.data)
		return -EOPNOTSUPP;
	if (!c.cdm_ctrl_stream_base || c.cdm_ctrl_stream_base & 3 ||
	    c.cdm_ctrl_stream_end <= c.cdm_ctrl_stream_base || c.cdm_ctrl_stream_end & 3 ||
	    !c.sampler_heap != !c.sampler_count || c.sampler_heap & 7 ||
	    c.sampler_count == U32_MAX)
		return -EINVAL;

	mutex_lock(&q->vm->lock);
	ret = agx_vm_compute(q->vm, c.helper.cfg);
	mutex_unlock(&q->vm->lock);
	if (ret)
		return ret;
	memset(a, 0, sizeof(*a));
	a->lane = &q->lane;
	a->pool = &q->vm->pool;
	a->context = q->vm->slot;
	a->stream = c.cdm_ctrl_stream_base;
	a->stream_end = c.cdm_ctrl_stream_end;
	a->samplers = c.sampler_heap;
	a->nr_samplers = c.sampler_count;
	ret = agx_parse_time(f, &c.ts.start, &cmd->ts[0], &a->time_start);
	if (!ret)
		ret = agx_parse_time(f, &c.ts.end, &cmd->ts[1], &a->time_end);
	return ret;
}

static int agx_queue_render(struct agx_queue *q, u64 scratch, bool exclusive, u32 frame)
{
	struct agx_device *adev = q->adev;
	struct agx_vm *vm = q->vm;
	struct agx_rlanes *l;
	unsigned int window;
	struct agx_rctx *c;
	u32 uuid;
	int ret;

	mutex_lock(&vm->lock);
	ret = agx_vm_render(vm, &c);
	if (ret)
		goto out;
	if (!q->rlanes) {
		l = kzalloc(sizeof(*l), GFP_KERNEL_ACCOUNT);
		if (!l) {
			ret = -ENOMEM;
			goto out;
		}
		window = find_first_zero_bit(c->windows, AGX_RP_NR_LANES);
		if (window >= AGX_RP_NR_LANES) {
			kfree(l);
			ret = -ENOSPC;
			goto out;
		}
		mutex_lock(&adev->arena_lock);
		uuid = adev->next_uuid;
		adev->next_uuid += 2;
		mutex_unlock(&adev->arena_lock);
		ret = -ENOMEM;
		if (agx_room_take(q->usage, AGX_QUEUE_ROOM)) {
			ret = agx_rlanes_init(adev, l, c, window, 0, uuid, uuid + 1);
			agx_room_give(q->usage, AGX_QUEUE_ROOM);
		}
		if (ret) {
			kfree(l);
			goto out;
		}
		set_bit(window, c->windows);
		spin_lock(&adev->flight_lock);
		agx_rlanes_events(l, q->event);
		q->rlanes = l;
		spin_unlock(&adev->flight_lock);
	}
	ret = agx_rlanes_reserve(adev, q->rlanes, scratch, exclusive);
	if (!ret)
		agx_vm_reserve(vm, frame);
out:
	mutex_unlock(&vm->lock);
	return ret;
}

static int agx_parse_render(struct agx_queue *q, struct agx_file *f, const void *payload,
			    u32 size, struct agx_cmd *cmd)
{
	struct agx_rargs *a = &cmd->rargs;
	struct drm_asahi_cmd_render *c = &a->cmd;
	const struct drm_asahi_timestamp *ts[4];
	const u8 *tail = payload;
	u64 scratch;
	u32 i;
	int ret;

	for (i = sizeof(*c); i < size; i++)
		if (tail[i])
			return -EINVAL;
	memset(a, 0, sizeof(*a));
	memcpy(c, payload, min_t(u32, size, sizeof(*c)));
	ret = agx_render_validate(c, &scratch);
	if (ret)
		return ret;
	ts[0] = &c->ts_vtx.start;
	ts[1] = &c->ts_vtx.end;
	ts[2] = &c->ts_frag.start;
	ts[3] = &c->ts_frag.end;
	for (i = 0; i < 4; i++) {
		ret = agx_parse_time(f, ts[i], &cmd->ts[i], &a->times[i]);
		if (ret)
			return ret;
	}
	a->exclusive = scratch > AGX_RDR_SCRATCH_SLOT;
	ret = agx_queue_render(q, scratch, a->exclusive,
			       max(c->vertex_helper.cfg, c->fragment_helper.cfg));
	if (ret)
		return ret;
	a->lanes = q->rlanes;
	cmd->render = true;
	return 0;
}

static int agx_parse(struct agx_queue *q, struct agx_file *f, const void *cmds, u32 size,
		     struct agx_cmd *out, unsigned int *n)
{
	u32 off = 0;
	int ret;

	*n = 0;
	while (off < size) {
		const struct drm_asahi_cmd_header *h = cmds + off;
		u32 payload;

		if (size - off < sizeof(*h))
			return -EINVAL;
		payload = h->size;
		if (payload > size - off - sizeof(*h))
			return -EINVAL;
		switch (h->cmd_type) {
		case DRM_ASAHI_CMD_COMPUTE:
			if (*n == AGX_MAX_COMMANDS)
				return -EINVAL;
			ret = agx_parse_compute(q, f, h + 1, payload, &out[*n]);
			out[*n].barrier[0] = h->vdm_barrier;
			out[*n].barrier[1] = h->cdm_barrier;
			(*n)++;
			if (ret)
				return ret;
			break;
		case DRM_ASAHI_SET_VERTEX_ATTACHMENTS:
		case DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS:
		case DRM_ASAHI_SET_COMPUTE_ATTACHMENTS:
			if (payload % sizeof(struct drm_asahi_attachment) ||
			    h->vdm_barrier != DRM_ASAHI_BARRIER_NONE ||
			    h->cdm_barrier != DRM_ASAHI_BARRIER_NONE)
				return -EINVAL;
			break;
		case DRM_ASAHI_CMD_RENDER:
			if (*n == AGX_MAX_COMMANDS)
				return -EINVAL;
			ret = agx_parse_render(q, f, h + 1, payload, &out[*n]);
			out[*n].barrier[0] = h->vdm_barrier;
			out[*n].barrier[1] = h->cdm_barrier;
			(*n)++;
			if (ret)
				return ret;
			break;
		default:
			return -EINVAL;
		}
		off += sizeof(*h) + payload;
	}
	return *n ? 0 : -EINVAL;
}

struct agx_out_sync {
	struct drm_syncobj *syncobj;
	struct dma_fence_chain *chain;
	u64 point;
};

static void agx_out_syncs_put(struct agx_out_sync *o, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++) {
		if (o[i].syncobj)
			drm_syncobj_put(o[i].syncobj);
		dma_fence_chain_free(o[i].chain);
	}
	kfree(o);
}

static void agx_free_unpushed(struct agx_job *job)
{
	struct agx_queue *q = job->q;
	unsigned int k;

	for (k = 0; k < ARRAY_SIZE(job->ts); k++)
		agx_ts_put(job->ts[k]);
	kfree(job->done);
	kfree(job);
	if (atomic_dec_return(&q->pending) < AGX_QUEUE_PENDING)
		wake_up(&q->room);
	kref_put(&q->mem, agx_queue_free);
}

static int agx_check_barriers(const struct agx_cmd *args, unsigned int n)
{
	unsigned int i, k, seen[2] = {};

	for (i = 0; i < n; i++) {
		for (k = 0; k < 2; k++)
			if (args[i].barrier[k] != DRM_ASAHI_BARRIER_NONE &&
			    args[i].barrier[k] > seen[k])
				return -EINVAL;
		seen[args[i].render ? 0 : 1]++;
	}
	return 0;
}

static void agx_follow_own_jobs(struct agx_job **jobs, unsigned int n)
{
	struct drm_sched_fence *s;
	unsigned long index;
	struct dma_fence *f;
	bool own = false;
	unsigned int i, k;

	xa_for_each(&jobs[0]->base.dependencies, index, f) {
		s = to_drm_sched_fence(f);
		own |= s && s->sched == &jobs[0]->q->sched;
	}
	for (i = 0; own && i < n; i++) {
		for (k = 0; k < ARRAY_SIZE(jobs[i]->barrier); k++)
			if (jobs[i]->barrier[k] == DRM_ASAHI_BARRIER_NONE)
				jobs[i]->barrier[k] = 0;
		if (jobs[i]->render)
			jobs[i]->rargs.cmd.flags &= ~DRM_ASAHI_RENDER_VDM_BARRIER_FRAGMENT;
	}
}

static int agx_submit(struct agx_queue *q, struct drm_file *file, const void *cmds, u32 size,
		      const void *syncs, u32 in, u32 out)
{
	const struct drm_asahi_sync *s = syncs;
	struct agx_job *jobs[AGX_MAX_COMMANDS] = {};
	struct dma_fence_array *array = NULL;
	struct dma_fence **fences = NULL;
	struct agx_cmd *args;
	struct agx_out_sync *o;
	struct dma_fence *last = NULL;
	unsigned int n, i, k;
	int ret;

	if (agx_queue_lost(q))
		return -ECANCELED;
	args = kcalloc(AGX_MAX_COMMANDS, sizeof(*args), GFP_KERNEL);
	o = kcalloc(out ?: 1, sizeof(*o), GFP_KERNEL);
	if (!args || !o) {
		kfree(args);
		kfree(o);
		return -ENOMEM;
	}
	ret = agx_parse(q, file->driver_priv, cmds, size, args, &n);
	if (ret)
		goto out_args;

	for (i = 0; i < in + out; i++) {
		if (s[i].sync_type > DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ ||
		    (s[i].sync_type == DRM_ASAHI_SYNC_SYNCOBJ && s[i].timeline_value)) {
			ret = -EINVAL;
			goto out_args;
		}
	}
	for (i = 0; i < out; i++) {
		const struct drm_asahi_sync *x = &s[in + i];

		o[i].syncobj = drm_syncobj_find(file, x->handle);
		if (!o[i].syncobj) {
			ret = -ENOENT;
			goto out_syncs;
		}
		o[i].point = x->timeline_value;
		if (x->sync_type == DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ) {
			o[i].chain = dma_fence_chain_alloc();
			if (!o[i].chain) {
				ret = -ENOMEM;
				goto out_syncs;
			}
		}
	}

	for (i = 0; i < n; i++) {
		jobs[i] = kzalloc(sizeof(*jobs[i]), GFP_KERNEL_ACCOUNT);
		if (jobs[i])
			jobs[i]->done = kzalloc(sizeof(*jobs[i]->done), GFP_KERNEL_ACCOUNT);
		if (!jobs[i] || !jobs[i]->done) {
			kfree(jobs[i]);
			jobs[i] = NULL;
			ret = -ENOMEM;
			goto out_jobs;
		}
		ret = drm_sched_job_init(&jobs[i]->base, &q->entity,
					 args[i].render && args[i].rargs.exclusive ?
					 q->sched.credit_limit : 1, q, file->client_id);
		if (ret) {
			kfree(jobs[i]->done);
			kfree(jobs[i]);
			jobs[i] = NULL;
			goto out_jobs;
		}
		INIT_LIST_HEAD(&jobs[i]->flight);
		jobs[i]->q = q;
		kref_get(&q->mem);
		atomic_inc(&q->pending);
		jobs[i]->render = args[i].render;
		jobs[i]->barrier[0] = args[i].barrier[0];
		jobs[i]->barrier[1] = args[i].barrier[1];
		if (args[i].render)
			jobs[i]->rargs = args[i].rargs;
		else
			jobs[i]->args = args[i].args;
		for (k = 0; k < ARRAY_SIZE(args[i].ts); k++) {
			jobs[i]->ts[k] = args[i].ts[k];
			args[i].ts[k] = NULL;
		}
	}
	for (i = 0; i < in; i++) {
		ret = drm_sched_job_add_syncobj_dependency(&jobs[0]->base, file, s[i].handle,
							   s[i].timeline_value);
		if (ret)
			goto out_jobs;
	}
	ret = agx_check_barriers(args, n);
	if (ret)
		goto out_jobs;
	agx_follow_own_jobs(jobs, n);
	if (n > 1) {
		fences = kmalloc_array(n, sizeof(*fences), GFP_KERNEL);
		array = dma_fence_array_alloc(n);
		if (!fences || !array) {
			ret = -ENOMEM;
			goto out_jobs;
		}
	}

	mutex_lock(&q->submit_lock);
	for (i = 0; i < n; i++) {
		struct dma_fence *f;

		agx_job_count(jobs[i]);
		drm_sched_job_arm(&jobs[i]->base);
		f = dma_fence_get(&jobs[i]->base.s_fence->finished);
		if (!jobs[i]->render)
			f->context = q->compute_context;
		if (n == 1)
			last = f;
		else
			fences[i] = f;
		dma_fence_put(q->last[jobs[i]->render]);
		q->last[jobs[i]->render] = dma_fence_get(f);
		drm_sched_entity_push_job(&jobs[i]->base);
	}
	if (n > 1) {
		dma_fence_array_init(array, n, fences, dma_fence_context_alloc(1), 1);
		last = &array->base;
	}
	array = NULL;
	fences = NULL;
	mutex_unlock(&q->submit_lock);

	for (i = 0; i < out; i++) {
		if (o[i].chain) {
			drm_syncobj_add_point(o[i].syncobj, o[i].chain, last, o[i].point);
			o[i].chain = NULL;
		} else {
			drm_syncobj_replace_fence(o[i].syncobj, last);
		}
	}
	dma_fence_put(last);
	agx_out_syncs_put(o, out);
	kfree(args);
	return 0;

out_jobs:
	for (i = 0; i < n; i++) {
		if (!jobs[i])
			continue;
		drm_sched_job_cleanup(&jobs[i]->base);
		agx_free_unpushed(jobs[i]);
	}
out_syncs:
	kfree(fences);
	kfree(array);
	agx_out_syncs_put(o, out);
	o = NULL;
out_args:
	for (i = 0; i < AGX_MAX_COMMANDS; i++)
		for (k = 0; k < ARRAY_SIZE(args[i].ts); k++)
			agx_ts_put(args[i].ts[k]);
	kfree(o);
	kfree(args);
	return ret;
}

int agx_queue_submit(struct agx_queue *q, struct drm_file *file, const void *cmds, u32 size,
		     const void *syncs, u32 in, u32 out)
{
	struct agx_device *adev = q->adev;
	int ret;

	ret = wait_event_interruptible(q->room, atomic_read(&q->pending) < AGX_QUEUE_PENDING ||
						agx_queue_lost(q) || READ_ONCE(adev->wedged) ||
						READ_ONCE(adev->crashed));
	if (ret)
		return ret;
	spin_lock(&adev->submit_lock);
	adev->fw->ops->submit_begin(adev->region_c);
	spin_unlock(&adev->submit_lock);
	atomic_inc(&q->vm->busy);
	ret = agx_submit(q, file, cmds, size, syncs, in, out);
	agx_vm_release_busy(q->vm);
	spin_lock(&adev->submit_lock);
	adev->fw->ops->submit_end(adev->region_c);
	spin_unlock(&adev->submit_lock);
	return ret;
}

int agx_uapi_queues_init(struct agx_device *adev)
{
	unsigned int i;

	spin_lock_init(&adev->flight_lock);
	spin_lock_init(&adev->submit_lock);
	INIT_LIST_HEAD(&adev->flight);
	adev->long_end = jiffies - 1;
	adev->long_other = adev->long_end;
	INIT_DELAYED_WORK(&adev->done_work, agx_done_work);
	INIT_DELAYED_WORK(&adev->hang_work, agx_hang_work);
	adev->submit_wq = alloc_ordered_workqueue("agx-submit", 0);
	adev->done_wq = alloc_ordered_workqueue("agx-done", WQ_HIGHPRI);
	adev->grow_wq = alloc_ordered_workqueue("agx-grow", WQ_HIGHPRI);
	adev->release_wq = alloc_workqueue("agx-release", WQ_UNBOUND, WQ_UNBOUND_MAX_ACTIVE);
	INIT_WORK(&adev->grow_work, agx_grow_work);
	agx_ts_init(adev);
	INIT_WORK(&adev->recovery_work, agx_recovery_work);
	INIT_LIST_HEAD(&adev->parked);
	INIT_LIST_HEAD(&adev->users);
	spin_lock_init(&adev->users_lock);
	adev->lease_context = dma_fence_context_alloc(1);
	INIT_LIST_HEAD(&adev->queues);
	hrtimer_setup(&adev->settle_timer, agx_settle_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	mutex_init(&adev->queues_lock);
	adev->recovery_culprit = U32_MAX;
	init_rwsem(&adev->publish_sem);
	init_waitqueue_head(&adev->flight_wq);
	if (!adev->submit_wq || !adev->done_wq || !adev->grow_wq || !adev->release_wq)
		return -ENOMEM;
	adev->next_uuid = AGX_FIRST_QUEUE_UUID;
	set_bit(AGX_FIRST_POOL_ID, adev->pool_ids);
	adev->debugfs = debugfs_create_dir("agx", NULL);
	debugfs_create_file("rx", 0400, adev->debugfs, adev, &agx_rx_fops);
	debugfs_create_file("objects", 0400, adev->debugfs, adev, &agx_objects_fops);
	debugfs_create_file("subpipes", 0400, adev->debugfs, adev, &agx_subpipes_fops);
	debugfs_create_file("tvb", 0400, adev->debugfs, adev, &agx_tvb_fops);
	debugfs_create_file("channels", 0400, adev->debugfs, adev, &agx_channels_debug_fops);
	debugfs_create_file("recovery", 0600, adev->debugfs, adev, &agx_recovery_fops);
	adev->status_blob.data = adev->status_b;
	adev->status_blob.size = adev->fw->sizes->status_b;
	debugfs_create_blob("status_b", 0400, adev->debugfs, &adev->status_blob);
	for (i = 0; i < ARRAY_SIZE(adev->subpipe); i++) {
		char name[16];

		snprintf(name, sizeof(name), "subpipe%u", i);
		adev->subpipe_blob[i].data = adev->subpipe[i];
		adev->subpipe_blob[i].size = 0x8000;
		debugfs_create_blob(name, 0400, adev->debugfs, &adev->subpipe_blob[i]);
	}
	adev->power_blob.data = adev->power;
	debugfs_create_blob("power", 0400, adev->debugfs, &adev->power_blob);
	adev->log_blob.data = adev->log_ring;
	adev->log_blob.size = AGX_LOG_RING_SIZE;
	debugfs_create_blob("log", 0400, adev->debugfs, &adev->log_blob);
	return 0;
}
