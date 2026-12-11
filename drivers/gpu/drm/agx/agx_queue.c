// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/device.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/jiffies.h>
#include <linux/printk.h>
#include <linux/sprintf.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <drm/drm_file.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_render.h"
#include "agx_uapi.h"

#define AGX_QUEUE_TIMEOUT_MS	10000
#define AGX_POLL_MS		50
#define AGX_DESTROY_TIMEOUT_MS	1000
#define AGX_MAX_COMMANDS	64
#define AGX_EVENT_DONE		1
#define AGX_EVENT_OPENING	13
#define AGX_RX_DUMP		0x40
#define AGX_RX_SHOW		0x200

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

static void agx_job_uncount(struct agx_job *job)
{
	struct agx_vm *vm = job->q->vm;

	if (!job->counted)
		return;
	job->counted = false;
	if (atomic_dec_and_test(&vm->busy)) {
		WRITE_ONCE(vm->idle_since, jiffies);
		wake_up_all(&vm->idle);
	}
}

static void agx_job_finish(struct agx_job *job, int error)
{
	struct dma_fence *done = job->done;

	list_del_init(&job->flight);
	agx_job_uncount(job);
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
	seq_printf(m, "vm slots %#lx, pool ids %#lx\n", adev->vm_slots, adev->pool_ids);
	seq_printf(m, "contexts destroyed %d, never bound %d\n", atomic_read(&adev->contexts_destroyed),
		   atomic_read(&adev->contexts_unbound));
	mutex_unlock(&adev->arena_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(agx_objects);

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

		if (ops->grow_request(event, &r)) {
			if (adev->grow_tail - adev->grow_head < AGX_GROW_QUEUE) {
				adev->grows[adev->grow_tail++ % AGX_GROW_QUEUE] = r;
				queue_work(adev->grow_wq, &adev->grow_work);
			} else {
				dev_err(adev->dev, "tiler growth requests overflow\n");
				ok = false;
			}
		} else if (kind != AGX_EVENT_DONE && kind != AGX_EVENT_OPENING) {
			dev_err(adev->dev, "firmware event %u at %u; the GPU stays down until reboot\n",
				kind, read);
			print_hex_dump(KERN_ERR, "agx event: ", DUMP_PREFIX_OFFSET, 16, 4, event, size,
				       false);
			ok = false;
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

static void agx_scan_trace(struct agx_device *adev, u32 read, u32 write)
{
	if (read >= AGX_TRACE_ENTRIES || write >= AGX_TRACE_ENTRIES)
		return;
	for (; read != write; read = (read + 1) % AGX_TRACE_ENTRIES) {
		const void *e = adev->trace_ring + read * AGX_TRACE_ENTRY;
		u32 id = agx_rd32(e + 0x2c) & 0xffff;

		if (adev->trace_hist && id != 0x105 && id != 0x106)
			memcpy(adev->trace_hist + (adev->trace_kept++ % AGX_TRACE_HIST) * AGX_TRACE_ENTRY,
			       e, AGX_TRACE_ENTRY);
		if (!agx_trace_partial(e))
			continue;
		if (adev->partial_renders++ < 8)
			dev_info(adev->dev, "firmware partial render, queue %#llx\n", agx_rd64(e + 0x24));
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
		if (agx_render_grow(adev, &r)) {
			dev_err(adev->dev, "cannot answer the tiler growth request; the GPU stays down until reboot\n");
			WRITE_ONCE(adev->wedged, true);
			agx_uapi_kick(adev);
		}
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

static bool agx_job_released(struct agx_device *adev, struct agx_job *job)
{
	struct agx_cdm_state s;
	struct agx_rstate r;

	if (job->render)
		return agx_render_released(adev, &job->rargs, &job->rticket, &r);
	return agx_cdm_released(adev, &job->args, &job->ticket, &s);
}

static void agx_done_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(to_delayed_work(work), struct agx_device,
					       done_work);
	struct agx_job *job, *tmp;
	bool crashed;

	spin_lock(&adev->flight_lock);
	if (!agx_drain_events(adev))
		WRITE_ONCE(adev->wedged, true);
	agx_drain_rx(adev);
	crashed = READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged);
	list_for_each_entry_safe(job, tmp, &adev->flight, flight) {
		if (crashed)
			agx_job_finish(job, -EIO);
		else if (agx_job_released(adev, job))
			agx_job_finish(job, 0);
	}
	if (!list_empty(&adev->flight))
		queue_delayed_work(adev->done_wq, &adev->done_work, msecs_to_jiffies(AGX_POLL_MS));
	spin_unlock(&adev->flight_lock);
}

void agx_uapi_kick(struct agx_device *adev)
{
	if (adev->done_wq)
		mod_delayed_work(adev->done_wq, &adev->done_work, 0);
}

static struct dma_fence *agx_run_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_queue *q = job->q;
	struct agx_device *adev = q->adev;
	int error = sj->s_fence->finished.error;
	int ret;

	dma_fence_init(job->done, &agx_fence_ops, &q->fence_lock, q->fence_context, ++q->seqno);
	job->done_init = true;
	if (!error && (READ_ONCE(adev->wedged) || READ_ONCE(adev->crashed)))
		error = -ENODEV;
	if (!error) {
		if (job->render) {
			ret = agx_render_publish(adev, &job->rargs, &job->rticket);
		} else {
			job->args.work = &q->work[q->next_work++ % AGX_QUEUE_WORKS];
			ret = agx_cdm_publish(adev, &job->args, &job->ticket);
		}
		if (ret) {
			dev_err(adev->dev, "cannot publish a %s job: %d; the GPU stays down\n",
				job->render ? "render" : "compute", ret);
			WRITE_ONCE(adev->wedged, true);
			error = ret;
		}
	}
	if (error) {
		agx_job_uncount(job);
		dma_fence_set_error(job->done, error);
		dma_fence_signal(job->done);
		return dma_fence_get(job->done);
	}
	job->published = jiffies;
	spin_lock(&adev->flight_lock);
	list_add_tail(&job->flight, &adev->flight);
	spin_unlock(&adev->flight_lock);
	mod_delayed_work(adev->done_wq, &adev->done_work, msecs_to_jiffies(AGX_POLL_MS));
	return dma_fence_get(job->done);
}

static enum drm_gpu_sched_stat agx_timedout_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	struct agx_device *adev = job->q->adev;
	struct agx_cdm_state s;
	struct agx_rstate r;

	spin_lock(&adev->flight_lock);
	if (!list_empty(&job->flight)) {
		if (agx_job_released(adev, job)) {
			agx_job_finish(job, 0);
		} else {
			if (job->render) {
				agx_render_released(adev, &job->rargs, &job->rticket, &r);
				agx_render_report(adev, &job->rargs, &job->rticket, &r, "timed out");
			} else {
				agx_cdm_released(adev, &job->args, &job->ticket, &s);
				agx_cdm_report(adev, &job->args, &s, "timed out");
			}
			agx_rx_report(adev);
			dev_err(adev->dev, "%s job timed out; the GPU stays down until reboot\n",
				job->render ? "render" : "compute");
			WRITE_ONCE(adev->wedged, true);
			agx_job_finish(job, -ETIMEDOUT);
		}
	}
	spin_unlock(&adev->flight_lock);
	return DRM_GPU_SCHED_STAT_NO_HANG;
}

static void agx_free_job(struct drm_sched_job *sj)
{
	struct agx_job *job = container_of(sj, struct agx_job, base);
	unsigned int i;

	drm_sched_job_cleanup(sj);
	agx_job_uncount(job);
	for (i = 0; i < ARRAY_SIZE(job->ts); i++)
		agx_ts_put(job->ts[i]);
	if (job->done_init)
		dma_fence_put(job->done);
	else
		kfree(job->done);
	kfree(job);
}

static const struct drm_sched_backend_ops agx_sched_ops = {
	.run_job = agx_run_job,
	.timedout_job = agx_timedout_job,
	.free_job = agx_free_job,
};

struct agx_queue *agx_queue_create(struct agx_device *adev, struct agx_vm *vm)
{
	struct drm_sched_init_args args = {
		.ops = &agx_sched_ops,
		.submit_wq = adev->submit_wq,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = 1,
		.timeout = msecs_to_jiffies(AGX_QUEUE_TIMEOUT_MS),
		.name = "agx-compute",
		.dev = adev->dev,
	};
	struct drm_gpu_scheduler *sched;
	struct agx_queue *q;
	unsigned int i, event;
	u32 uuid;
	int ret;

	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return ERR_PTR(-ENOMEM);
	q->adev = adev;
	kref_init(&q->ref);
	mutex_init(&q->submit_lock);
	spin_lock_init(&q->fence_lock);

	mutex_lock(&adev->arena_lock);
	event = find_next_zero_bit(&adev->queue_events, AGX_QUEUE_EVENTS, 1);
	if (event < AGX_QUEUE_EVENTS)
		set_bit(event, &adev->queue_events);
	uuid = adev->next_uuid++;
	mutex_unlock(&adev->arena_lock);
	if (event >= AGX_QUEUE_EVENTS) {
		kfree(q);
		return ERR_PTR(-ENOSPC);
	}
	q->event = event;

	ret = agx_lane_init(adev, &q->lane, uuid, AGX_LANE_EVENT(event));
	for (i = 0; !ret && i < AGX_QUEUE_WORKS; i++) {
		u64 va;

		mutex_lock(&vm->lock);
		ret = agx_vm_client(vm, &va) ?:
		      agx_work_init(adev, &q->work[i], agx_vm_alloc, vm, va);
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
	q->fence_context = dma_fence_context_alloc(1);
	kref_get(&vm->ref);
	q->vm = vm;
	return q;

err:
	mutex_lock(&adev->arena_lock);
	clear_bit(event, &adev->queue_events);
	mutex_unlock(&adev->arena_lock);
	kfree(q);
	return ERR_PTR(ret);
}

static bool agx_queue_destroy_contexts(struct agx_device *adev, struct agx_queue *q)
{
	const struct agx_lane *owners[2] = { &q->lane, q->rlanes ? &q->rlanes->ta : NULL };
	bool posted = false;
	unsigned int i;
	u32 target = 0;
	int ret;

	if (READ_ONCE(adev->crashed) || READ_ONCE(adev->wedged))
		return false;
	for (i = 0; i < ARRAY_SIZE(owners); i++) {
		if (!owners[i])
			continue;
		ret = agx_lane_destroy_context(adev, owners[i], &target);
		if (ret < 0)
			return false;
		posted |= ret > 0;
	}
	return !posted || !agx_control_wait(adev, target, AGX_DESTROY_TIMEOUT_MS);
}

static void agx_queue_release(struct kref *ref)
{
	struct agx_queue *q = container_of(ref, struct agx_queue, ref);
	struct agx_device *adev = q->adev;

	drm_sched_entity_destroy(&q->entity);
	if (q->last) {
		dma_fence_wait(q->last, false);
		dma_fence_put(q->last);
	}
	drm_sched_fini(&q->sched);
	if (agx_queue_destroy_contexts(adev, q)) {
		unsigned int i;

		agx_lane_retire(adev, &q->lane);
		for (i = 0; i < AGX_QUEUE_WORKS; i++)
			agx_work_retire(adev, &q->work[i]);
		if (q->rlanes)
			agx_rlanes_retire(adev, q->rlanes);
	} else {
		dev_warn(adev->dev, "queue %u's firmware contexts were not destroyed; its storage stays unused\n",
			 q->event);
	}
	mutex_lock(&adev->arena_lock);
	clear_bit(q->event, &adev->queue_events);
	mutex_unlock(&adev->arena_lock);
	agx_vm_put(q->vm);
	mutex_destroy(&q->submit_lock);
	kfree(q->rlanes);
	kfree(q);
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
	if (c.helper.binary || c.helper.cfg)
		return -EOPNOTSUPP;
	if (!c.cdm_ctrl_stream_base || c.cdm_ctrl_stream_base & 3 ||
	    c.cdm_ctrl_stream_end <= c.cdm_ctrl_stream_base || c.cdm_ctrl_stream_end & 3 ||
	    !c.sampler_heap != !c.sampler_count || c.sampler_heap & 7 ||
	    c.sampler_count == U32_MAX)
		return -EINVAL;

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

static int agx_queue_render(struct agx_queue *q, u64 scratch)
{
	struct agx_device *adev = q->adev;
	struct agx_vm *vm = q->vm;
	struct agx_rlanes *l;
	struct agx_rctx *c;
	u32 uuid;
	int ret;

	mutex_lock(&vm->lock);
	ret = agx_vm_render(vm, &c);
	if (ret)
		goto out;
	if (!q->rlanes) {
		l = kzalloc(sizeof(*l), GFP_KERNEL);
		if (!l) {
			ret = -ENOMEM;
			goto out;
		}
		mutex_lock(&adev->arena_lock);
		uuid = adev->next_uuid;
		adev->next_uuid += 2;
		mutex_unlock(&adev->arena_lock);
		ret = agx_rlanes_init(adev, l, c, q->event, uuid, uuid + 1);
		if (ret) {
			kfree(l);
			goto out;
		}
		q->rlanes = l;
	}
	ret = agx_rlanes_reserve(adev, q->rlanes, scratch);
	if (!ret) {
		agx_rctx_shrink(adev, c, &vm->busy, READ_ONCE(vm->idle_since));
		agx_rctx_reserve(adev, c);
	}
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
	ret = agx_queue_render(q, scratch);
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
			(*n)++;
			if (ret)
				return ret;
			break;
		case DRM_ASAHI_SET_VERTEX_ATTACHMENTS:
		case DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS:
		case DRM_ASAHI_SET_COMPUTE_ATTACHMENTS:
			if (payload % sizeof(struct drm_asahi_attachment))
				return -EINVAL;
			break;
		case DRM_ASAHI_CMD_RENDER:
			if (*n == AGX_MAX_COMMANDS)
				return -EINVAL;
			ret = agx_parse_render(q, f, h + 1, payload, &out[*n]);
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

int agx_queue_submit(struct agx_queue *q, struct drm_file *file, const void *cmds, u32 size,
		     const void *syncs, u32 in, u32 out)
{
	const struct drm_asahi_sync *s = syncs;
	struct agx_job *jobs[AGX_MAX_COMMANDS] = {};
	struct agx_cmd *args;
	struct agx_out_sync *o;
	struct dma_fence *last = NULL;
	unsigned int n, i, k;
	int ret;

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
		jobs[i] = kzalloc(sizeof(*jobs[i]), GFP_KERNEL);
		if (jobs[i])
			jobs[i]->done = kzalloc(sizeof(*jobs[i]->done), GFP_KERNEL);
		if (!jobs[i] || !jobs[i]->done) {
			ret = -ENOMEM;
			goto out_jobs;
		}
		ret = drm_sched_job_init(&jobs[i]->base, &q->entity, 1, q, file->client_id);
		if (ret) {
			kfree(jobs[i]->done);
			kfree(jobs[i]);
			jobs[i] = NULL;
			goto out_jobs;
		}
		INIT_LIST_HEAD(&jobs[i]->flight);
		jobs[i]->q = q;
		jobs[i]->render = args[i].render;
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

	mutex_lock(&q->submit_lock);
	for (i = 0; i < n; i++) {
		atomic_inc(&q->vm->busy);
		jobs[i]->counted = true;
		drm_sched_job_arm(&jobs[i]->base);
		if (i == n - 1)
			last = dma_fence_get(&jobs[i]->base.s_fence->finished);
		drm_sched_entity_push_job(&jobs[i]->base);
	}
	if (q->last)
		dma_fence_put(q->last);
	q->last = dma_fence_get(last);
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
		for (k = 0; k < ARRAY_SIZE(jobs[i]->ts); k++)
			agx_ts_put(jobs[i]->ts[k]);
		kfree(jobs[i]->done);
		kfree(jobs[i]);
	}
out_syncs:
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

int agx_uapi_queues_init(struct agx_device *adev)
{
	spin_lock_init(&adev->flight_lock);
	INIT_LIST_HEAD(&adev->flight);
	INIT_DELAYED_WORK(&adev->done_work, agx_done_work);
	adev->submit_wq = alloc_ordered_workqueue("agx-submit", 0);
	adev->done_wq = alloc_ordered_workqueue("agx-done", WQ_HIGHPRI);
	adev->grow_wq = alloc_ordered_workqueue("agx-grow", WQ_HIGHPRI);
	INIT_WORK(&adev->grow_work, agx_grow_work);
	if (!adev->submit_wq || !adev->done_wq || !adev->grow_wq)
		return -ENOMEM;
	adev->next_uuid = AGX_FIRST_QUEUE_UUID;
	set_bit(AGX_FIRST_POOL_ID, &adev->pool_ids);
	adev->debugfs = debugfs_create_dir("agx", NULL);
	debugfs_create_file("rx", 0400, adev->debugfs, adev, &agx_rx_fops);
	debugfs_create_file("objects", 0400, adev->debugfs, adev, &agx_objects_fops);
	return 0;
}
