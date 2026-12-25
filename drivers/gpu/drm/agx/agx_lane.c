// SPDX-License-Identifier: GPL-2.0-only

#include <linux/moduleparam.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/string.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_lane.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_WORK_BASE		(AGX_H + 0x200000000ULL)
#define AGX_WORK_STRIDE		0x8000
#define AGX_WORKS_MAX		8192
#define AGX_ALIAS_BASE		0x7100000000ULL
#define AGX_LANE_CHANNEL	(AGX_LANE_PRIORITY * AGX_NR_STAGES + AGX_STAGE_COMPUTE)
#define AGX_WORK_TAIL		0xc0
#define AGX_SHARED_DUMP		0x60

#define AGX_WORK_MSQ		0x1000
#define AGX_WORK_NOTIFIER	0x1400
#define AGX_WORK_THRESHOLD	0x1800
#define AGX_WORK_DEPS		0x1900
#define AGX_WORK_SHARED		0x4000
#define AGX_WORK_USER_TIME	0x40
#define AGX_WORK_TIMES		0x80
#define AGX_LANE_JOBS		0x100
#define AGX_LANE_CONTEXT	0x140
#define AGX_LANE_CONTROL_MAX	0x40
#define AGX_CLIENT_SCRATCH	AGX_UAT_PAGE
#define AGX_CLIENT_MARKER	(AGX_CLIENT_SCRATCH + AGX_CDM_SCRATCH_SIZE)

static u32 agx_rd32(const void *p)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)p));
}

static u64 agx_rd64(const void *p)
{
	return le64_to_cpu(READ_ONCE(*(const __le64 *)p));
}

static void agx_wr32(void *p, u32 v)
{
	WRITE_ONCE(*(__le32 *)p, cpu_to_le32(v));
}

static void agx_wr64(void *p, u64 v)
{
	WRITE_ONCE(*(__le64 *)p, cpu_to_le64(v));
}

static bool agx_reached(u32 cursor, u32 target, u32 capacity)
{
	return cursor < capacity && target < capacity &&
	       (cursor + capacity - target) % capacity < capacity / 2;
}

static bool agx_stamp_reached(u32 stamp, u32 target)
{
	return (s32)(stamp - target) >= 0;
}

static bool compute_preempt = true;
module_param(compute_preempt, bool, 0644);
MODULE_PARM_DESC(compute_preempt, "mark compute queues preemptible, as macOS does; without it geometry-heavy renders stall next to compute (default on)");

struct agx_lane_store {
	struct list_head node;
	struct agx_lane lane;
};

struct agx_work_store {
	struct list_head node;
	struct agx_work work;
	u64 pa;
	bool mapped;
};

static int agx_lane_take(struct agx_device *adev, struct agx_lane *l)
{
	struct agx_lane_store *s;
	struct agx_lane *n;
	int ret;

	lockdep_assert_held(&adev->arena_lock);
	s = list_first_entry_or_null(&adev->free_lanes, struct agx_lane_store, node);
	if (s)
		list_del(&s->node);
	else
		s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	n = &s->lane;
	ret = n->queue ? 0 : agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &n->queue, &n->queue_va);
	if (!ret && !n->pointers)
		ret = agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &n->pointers, &n->pointers_va);
	if (!ret && !n->ring)
		ret = agx_place(adev, AGX_ARENA_RW, AGX_LANE_RING_ENTRIES * sizeof(u64), &n->ring,
				&n->ring_va);
	if (!ret && !n->stats)
		ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &n->stats, &n->stats_va);
	if (ret) {
		list_add(&s->node, &adev->free_lanes);
		return ret;
	}
	*l = *n;
	l->store = s;
	memset(l->queue, 0, AGX_UAT_PAGE);
	memset(l->pointers, 0, AGX_UAT_PAGE);
	memset(l->ring, 0, AGX_LANE_RING_ENTRIES * sizeof(u64));
	memset(l->stats, 0, AGX_UAT_PAGE);
	return 0;
}

void agx_lane_retire(struct agx_device *adev, const struct agx_lane *l)
{
	mutex_lock(&adev->arena_lock);
	l->store->lane = *l;
	list_add(&l->store->node, &adev->free_lanes);
	mutex_unlock(&adev->arena_lock);
}

int agx_lane_destroy_context(struct agx_device *adev, const struct agx_lane *l, u32 *target)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u8 state[AGX_NR_CONTEXT_STATE], msg[AGX_LANE_CONTROL_MAX];
	int ret;

	if (adev->fw->sizes->control_msg > sizeof(msg))
		return -EINVAL;
	if (!ops->context_state(l->pointers + AGX_LANE_CONTEXT, state)) {
		atomic_inc(&adev->contexts_unbound);
		return 0;
	}
	ops->destroy_context(msg, l->pointers_va + AGX_LANE_CONTEXT, state);
	ret = agx_control_post(adev, msg, target);
	if (ret)
		return ret;
	atomic_inc(&adev->contexts_destroyed);
	return 1;
}

void agx_work_retire(struct agx_device *adev, const struct agx_work *w)
{
	mutex_lock(&adev->arena_lock);
	list_add(&w->store->node, &adev->free_works);
	mutex_unlock(&adev->arena_lock);
}

void agx_work_reset(struct agx_work *w)
{
	memset(w->work, 0, AGX_UAT_PAGE);
	memset(w->shared, 0, AGX_UAT_PAGE);
	w->used = false;
}

int agx_lane_init(struct agx_device *adev, struct agx_lane *l, u32 uuid, u32 event)
{
	return agx_lane_setup(adev, l, uuid, event, true, NULL, -AGX_STAMP_STEP);
}

static int agx_lane_write(struct agx_device *adev, struct agx_lane *l)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_queue_va q = {
		.uuid = l->uuid,
		.priority = AGX_LANE_PRIORITY,
		.compute = l->compute,
		.preempt = !l->compute || compute_preempt,
		.pointers = l->pointers_va,
		.ring = l->ring_va,
		.jobs = l->shared_va + AGX_LANE_JOBS,
		.context = l->shared_va + AGX_LANE_CONTEXT,
		.private = l->queue_va + adev->fw->sizes->queue,
	};

	ops->queue_pointers(l->pointers, AGX_LANE_RING_ENTRIES, 0);
	if (!l->owned) {
		ops->queue_jobs(l->pointers + AGX_LANE_JOBS, q.jobs);
		ops->queue_context(l->pointers + AGX_LANE_CONTEXT);
	}
	agx_wr32(l->pointers + AGX_LANE_STAMP, l->stamp0);
	return ops->queue(l->queue, &q);
}

int agx_lane_setup(struct agx_device *adev, struct agx_lane *l, u32 uuid, u32 event, bool compute,
		   const struct agx_lane *owner, u32 stamp)
{
	int ret;

	if (adev->fw->sizes->queue_jobs > AGX_LANE_CONTEXT - AGX_LANE_JOBS)
		return -EINVAL;
	mutex_lock(&adev->arena_lock);
	ret = agx_lane_take(adev, l);
	mutex_unlock(&adev->arena_lock);
	if (ret)
		return ret;
	l->event = event;
	l->published = 0;
	l->head = 0;
	l->waitable = false;
	l->uuid = uuid;
	l->compute = compute;
	l->owned = owner;
	l->shared_va = owner ? owner->pointers_va : l->pointers_va;
	l->stamp0 = stamp;
	ret = agx_lane_write(adev, l);
	if (ret) {
		agx_lane_retire(adev, l);
		l->store = NULL;
	}
	return ret;
}

int agx_lane_reset(struct agx_device *adev, struct agx_lane *l)
{
	memset(l->queue, 0, AGX_UAT_PAGE);
	memset(l->pointers, 0, AGX_UAT_PAGE);
	memset(l->ring, 0, AGX_LANE_RING_ENTRIES * sizeof(u64));
	memset(l->stats, 0, AGX_UAT_PAGE);
	l->published = 0;
	l->head = 0;
	l->waitable = false;
	return agx_lane_write(adev, l);
}

bool agx_lane_target(const struct agx_lane *l, u32 kind, struct agx_wait *w)
{
	if (!l->waitable || agx_stamp_reached(agx_rd32(l->pointers + AGX_LANE_STAMP), l->last))
		return false;
	*w = (struct agx_wait) {
		.stamp = l->pointers_va + AGX_LANE_STAMP,
		.value = l->last,
		.event = l->event,
		.kind = kind,
	};
	return true;
}

static int agx_work_take(struct agx_device *adev, struct agx_work *w)
{
	struct agx_work_store *s;
	struct agx_work *n;
	int ret = 0;

	lockdep_assert_held(&adev->arena_lock);
	s = list_first_entry_or_null(&adev->free_works, struct agx_work_store, node);
	if (s) {
		list_del(&s->node);
	} else {
		if (adev->nr_works >= AGX_WORKS_MAX)
			return -ENOSPC;
		s = kzalloc(sizeof(*s), GFP_KERNEL);
		if (!s)
			return -ENOMEM;
		s->work.work_va = AGX_WORK_BASE + (u64)adev->nr_works * AGX_WORK_STRIDE;
		s->work.alias = AGX_ALIAS_BASE + (u64)adev->nr_works * AGX_UAT_PAGE;
		adev->nr_works++;
	}
	n = &s->work;
	if (!n->work)
		ret = agx_alloc_at(adev, &adev->fw_space, n->work_va, AGX_UAT_PAGE,
				   AGX_PROT_FW_PRIV_RW, &n->work, &s->pa);
	if (!ret && !n->shared)
		ret = agx_alloc_at(adev, &adev->fw_space, n->work_va + AGX_WORK_SHARED, AGX_UAT_PAGE,
				   AGX_PROT_FW_SHARED_RW, &n->shared, NULL);
	if (!ret && !s->mapped) {
		ret = agx_space_map(&adev->ctx_low, n->alias, s->pa, AGX_UAT_PAGE,
				    AGX_PROT_GPU_SHARED_RO);
		s->mapped = !ret;
	}
	if (ret) {
		list_add(&s->node, &adev->free_works);
		return ret;
	}
	*w = *n;
	w->store = s;
	memset(w->work, 0, AGX_UAT_PAGE);
	memset(w->shared, 0, AGX_UAT_PAGE);
	return 0;
}

int agx_work_init(struct agx_device *adev, struct agx_work *w, agx_client_alloc alloc, void *ctx,
		  u64 client_va)
{
	int ret;

	mutex_lock(&adev->arena_lock);
	ret = agx_work_take(adev, w);
	mutex_unlock(&adev->arena_lock);
	w->save_va = client_va;
	if (ret)
		return ret;

	w->scratch = client_va + AGX_CLIENT_SCRATCH;
	w->marker = client_va + AGX_CLIENT_MARKER;
	w->used = false;
	return alloc(ctx, w->marker, AGX_CDM_MARKER_SIZE, AGX_PROT_GPU_SHARED_RW, NULL);
}

int agx_cdm_pool_init(struct agx_device *adev, struct agx_pool *pool, agx_client_alloc alloc,
		      void *ctx, u32 id)
{
	struct agx_pool_pages *pp;
	int ret = 0;

	if (id >= ARRAY_SIZE(adev->pool_pages))
		return -ENOSPC;
	mutex_lock(&adev->arena_lock);
	pp = &adev->pool_pages[id];
	if (!pp->support)
		ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &pp->support, &pp->support_va);
	if (!ret && !pp->shared_state)
		ret = agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &pp->shared_state,
				&pp->shared_state_va);
	mutex_unlock(&adev->arena_lock);
	if (ret)
		return ret;
	*pool = (struct agx_pool) {
		.directory_va = AGX_CDM_DIRECTORY,
		.table_va = AGX_CDM_TABLE,
		.buffers_va = AGX_CDM_BUFFERS,
		.support = pp->support,
		.support_va = pp->support_va,
		.shared_state = pp->shared_state,
		.shared_state_va = pp->shared_state_va,
		.id = id,
	};
	ret = agx_pool_setup(adev, pool, alloc, ctx, AGX_CDM_NR_BUFFERS);
	if (ret)
		return ret;
	mutex_lock(&adev->cdm_lock);
	pp->pool = pool;
	mutex_unlock(&adev->cdm_lock);
	return 0;
}

void agx_cdm_pool_fini(struct agx_device *adev, struct agx_pool *pool)
{
	mutex_lock(&adev->cdm_lock);
	adev->pool_pages[pool->id].pool = NULL;
	mutex_unlock(&adev->cdm_lock);
}

void agx_cdm_pool_shrink(struct agx_device *adev, struct agx_pool *pool, agx_client_free free,
			 void *ctx)
{
	u32 buffers;

	mutex_lock(&adev->cdm_lock);
	if (!agx_pool_unloaded(adev, pool)) {
		mutex_unlock(&adev->cdm_lock);
		return;
	}
	buffers = agx_pool_shrink(pool);
	agx_pool_restart(adev, pool);
	wmb();
	mutex_unlock(&adev->cdm_lock);
	agx_pool_unmap(pool, free, ctx, buffers);
	dev_dbg(adev->dev, "compute pool %u: idle, %u -> %u buffers\n", pool->id, buffers,
		pool->mapped);
}

void agx_cdm_pools_reset(struct agx_device *adev)
{
	unsigned int i;

	mutex_lock(&adev->cdm_lock);
	for (i = 0; i < ARRAY_SIZE(adev->pool_pages); i++)
		if (adev->pool_pages[i].pool)
			agx_pool_restart(adev, adev->pool_pages[i].pool);
	mutex_unlock(&adev->cdm_lock);
}

static int agx_cdm_encode(struct agx_device *adev, const struct agx_cdm_args *a, u32 count,
			  u32 stamp)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_work *w = a->work;
	struct agx_compute job = {
		.stream = a->stream,
		.stream_end = a->stream_end,
		.sampler_array = a->samplers,
		.nr_samplers = a->nr_samplers,
		.scratch = w->scratch,
		.marker = w->marker,
		.save_area = w->save_va,
	};
	struct agx_compute_hw hw = {
		.work = w->work_va,
		.microsequence = w->work_va + AGX_WORK_MSQ,
		.register_alias = w->alias + adev->fw->sizes->compute_regs,
		.queue = a->lane->queue_va,
		.stats = a->lane->stats_va,
		.support = a->pool->support_va,
		.notifier = w->work_va + AGX_WORK_NOTIFIER,
		.driver_stamp = w->work_va + AGX_WORK_SHARED,
		.fw_stamp = a->lane->pointers_va + AGX_LANE_STAMP,
		.time_start = w->work_va + AGX_WORK_SHARED + AGX_WORK_TIMES,
		.time_end = w->work_va + AGX_WORK_SHARED + AGX_WORK_TIMES + 8,
		.user_time = w->work_va + AGX_WORK_SHARED + AGX_WORK_USER_TIME,
		.identity = (u64)a->context << 32 | count,
		.register_identity = (u64)a->context << 32 | 1,
		.counter = count,
		.generation = count,
		.context = a->context,
		.stamp = stamp,
		.event = a->lane->event,
		.ordinal = a->lane->published,
	};
	int ret;

	ret = ops->compute_check(&job, &hw);
	if (ret)
		return ret;
	hw.grow_words = agx_pool_grown(a->pool, &hw.grow_rows);
	a->pool->buffers = a->pool->mapped;
	ops->compute_work(w->work, &job, &hw);
	ops->compute_microsequence(w->work + AGX_WORK_MSQ, &job, &hw);
	if (w->used)
		ops->notifier_rearm(w->work + AGX_WORK_NOTIFIER, hw.work + AGX_WORK_THRESHOLD,
				    hw.generation, 0, hw.context);
	else
		ops->notifier(w->work + AGX_WORK_NOTIFIER, hw.work + AGX_WORK_THRESHOLD,
			      hw.generation, 0, hw.context);
	w->used = true;
	agx_wr32(w->work + AGX_WORK_THRESHOLD, 1);
	agx_wr32(w->shared, stamp - AGX_STAMP_STEP);
	agx_wr64(w->shared + AGX_WORK_TIMES, 0);
	agx_wr64(w->shared + AGX_WORK_TIMES + 8, 0);
	agx_wr64(w->shared + AGX_WORK_USER_TIME, a->time_start);
	agx_wr64(w->shared + AGX_WORK_USER_TIME + 8, a->time_end);
	return 0;
}

int agx_cdm_publish(struct agx_device *adev, const struct agx_cdm_args *a,
		    struct agx_cdm_ticket *t)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_lane *l = a->lane;
	u32 tail = AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(AGX_LANE_PRIORITY, AGX_STAGE_COMPUTE);
	struct agx_channel_kick kick = {
		.queue = l->queue_va,
		.event = l->event,
		.stage = AGX_STAGE_COMPUTE,
		.first = !l->published,
	};
	u32 slot, epoch, count, i;
	int ret;

	mutex_lock(&adev->cdm_lock);
	epoch = adev->cdm_epoch % AGX_CHANNEL_ENTRIES;
	if (readl(adev->sgx + tail) != epoch) {
		dev_err_ratelimited(adev->dev, "compute channel tail is %u, not %u\n", readl(adev->sgx + tail),
			epoch);
		ret = -EBUSY;
		goto out;
	}
	count = adev->cdm_count + 1;
	slot = l->head;
	t->stamp = (l->published + 1) * AGX_STAMP_STEP;
	t->head = (slot + a->nr_deps + 1) % AGX_LANE_RING_ENTRIES;
	t->epoch = adev->cdm_epoch + 1;
	ret = agx_cdm_encode(adev, a, count, t->stamp);
	if (ret)
		goto out;

	kick.tag = count;
	kick.head = t->head;
	agx_wr32(a->pool->shared_state, ++a->pool->submitted);
	for (i = 0; i < a->nr_deps; i++) {
		struct agx_wait wait = a->deps[i];
		u64 item = AGX_WORK_DEPS + i * adev->fw->sizes->item;

		wait.stamp_self = t->stamp;
		wait.uuid = count;
		ops->dependency(a->work->work + item, &wait);
		agx_wr64(l->ring + slot * sizeof(u64), a->work->work_va + item);
		slot = (slot + 1) % AGX_LANE_RING_ENTRIES;
	}
	agx_wr64(l->ring + slot * sizeof(u64), a->work->work_va);
	ops->queue_write(l->pointers, t->head);
	ops->channel_msg(adev->work_ring[AGX_LANE_CHANNEL] + epoch * adev->fw->sizes->channel_msg,
			 &kick);
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	__tlbi(aside1os, AGX_ASID(a->context));
	dsb(sy);
	isb();
	WRITE_ONCE(adev->cdm_epoch, t->epoch);
	writel(t->epoch % AGX_CHANNEL_ENTRIES, adev->sgx + tail);
	dsb(sy);
	l->last_slot = l->event;
	WRITE_ONCE(adev->slot_lane[l->event], l->queue_va);
	l->published++;
	l->head = t->head;
	l->last = t->stamp;
	l->waitable = true;
	adev->cdm_count = count;
	ret = agx_doorbell(adev, ops->work_kick(AGX_LANE_PRIORITY, AGX_STAGE_COMPUTE));
out:
	mutex_unlock(&adev->cdm_lock);
	return ret;
}

void agx_cdm_span(const struct agx_cdm_args *a, u64 *start, u64 *end)
{
	*start = agx_ticks_ns(agx_rd64(a->work->shared + AGX_WORK_TIMES));
	*end = agx_ticks_ns(agx_rd64(a->work->shared + AGX_WORK_TIMES + 8));
}

u64 agx_cdm_busy(const struct agx_cdm_args *a)
{
	return agx_elapsed_ns(agx_rd64(a->work->shared + AGX_WORK_TIMES),
			      agx_rd64(a->work->shared + AGX_WORK_TIMES + 8));
}

bool agx_cdm_released(struct agx_device *adev, const struct agx_cdm_args *a,
		      const struct agx_cdm_ticket *t, struct agx_cdm_state *s)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 cursor = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY, AGX_STAGE_COMPUTE);

	s->fw_stamp = agx_rd32(a->lane->pointers + AGX_LANE_STAMP);
	s->driver_stamp = agx_rd32(a->work->shared);
	s->pending = ops->notifier_pending(a->work->work + AGX_WORK_NOTIFIER);
	s->done = ops->queue_done(a->lane->pointers);
	s->read = ops->queue_read(a->lane->pointers);
	s->channel_read = readl(adev->sgx + cursor);
	s->channel_done = readl(adev->sgx + cursor + 8);

	return agx_stamp_reached(s->fw_stamp, t->stamp) &&
	       agx_stamp_reached(s->driver_stamp, t->stamp) && !s->pending &&
	       agx_reached(s->done, t->head, AGX_LANE_RING_ENTRIES) &&
	       agx_reached(s->read, t->head, AGX_LANE_RING_ENTRIES) &&
	       agx_channel_passed(s->channel_read, &adev->cdm_epoch, t->epoch) &&
	       agx_channel_passed(s->channel_done, &adev->cdm_epoch, t->epoch);
}

bool agx_cdm_fetched(struct agx_device *adev, const struct agx_cdm_args *a,
		     const struct agx_cdm_ticket *t)
{
	return agx_reached(adev->fw->ops->queue_read(a->lane->pointers), t->head,
			   AGX_LANE_RING_ENTRIES);
}

void agx_cdm_report(struct agx_device *adev, const struct agx_cdm_args *a,
		    const struct agx_cdm_state *s, const char *what)
{
	struct agx_work *w = a->work;

	dev_info_ratelimited(adev->dev,
		 "compute job %s: stamps fw %#x driver %#x, notifier pending %u, queue done %u read %u, channel %u/%u, time %#llx..%#llx\n",
		 what, s->fw_stamp, s->driver_stamp, s->pending, s->done, s->read,
		 s->channel_read, s->channel_done, agx_rd64(w->shared + AGX_WORK_TIMES),
		 agx_rd64(w->shared + AGX_WORK_TIMES + 8));
	if (strcmp(what, "timed out") || agx_dump_on_timeout) {
		print_hex_dump(KERN_INFO, "agx work: ", DUMP_PREFIX_OFFSET, 16, 4,
			       w->work + adev->fw->sizes->compute_work - AGX_WORK_TAIL,
			       AGX_WORK_TAIL, false);
		print_hex_dump(KERN_INFO, "agx shared: ", DUMP_PREFIX_OFFSET, 16, 4, w->shared,
			       AGX_SHARED_DUMP, false);
	}
}
