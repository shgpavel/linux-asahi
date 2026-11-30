// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/soc/apple/rtkit.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_CDM_WORK		(AGX_H + 0x200000000ULL)
#define AGX_CDM_WORK_STRIDE	0x8000
#define AGX_CDM_ALIAS		0x7100000000ULL
#define AGX_CDM_SAVE_PAGES	0x7200000000ULL
#define AGX_CDM_SAVE_SIZE	0x2000
#define AGX_CDM_SAVE_SHOWN	8
#define AGX_CDM_DIRECTORY	0x7002cc0000ULL
#define AGX_CDM_DIRECTORY_SIZE	0x18000
#define AGX_CDM_BUFFERS		0x7003108000ULL
#define AGX_CDM_BUFFER_STRIDE	0x208000
#define AGX_CDM_BUFFER_SIZE	0x200000
#define AGX_CDM_NR_BUFFERS	16
#define AGX_CDM_PAGE		0x1000
#define AGX_CDM_PAGES		(AGX_CDM_NR_BUFFERS * (AGX_CDM_BUFFER_SIZE / AGX_CDM_PAGE))
#define AGX_CDM_SCRATCH		0x70030e0000ULL
#define AGX_CDM_SCRATCH_SIZE	0x20000
#define AGX_CDM_MARKER		0x1000c60000ULL
#define AGX_CDM_MARKER_SIZE	0x4000
#define AGX_CDM_STREAM		0x7005200000ULL
#define AGX_CDM_STREAM_END	0x40000000
#define AGX_CDM_PRIORITY	2
#define AGX_CDM_CHANNEL		(AGX_CDM_PRIORITY * AGX_NR_STAGES + AGX_STAGE_COMPUTE)
#define AGX_CDM_POOL_ID		3
#define AGX_CDM_UUID		2
#define AGX_CDM_EVENT		(32 + AGX_STAGE_COMPUTE)
#define AGX_CDM_CONTEXT		1
#define AGX_CDM_JOBS		4
#define AGX_CDM_RING_ENTRIES	0x500
#define AGX_CDM_CHANNEL_ENTRIES	256
#define AGX_CDM_STAMP_STEP	0x100
#define AGX_CDM_TIMEOUT_MS	3000
#define AGX_CDM_WORK_TAIL	0xc0
#define AGX_CDM_SHARED_DUMP	0x60

#define AGX_WORK_MSQ		0x1000
#define AGX_WORK_NOTIFIER	0x1400
#define AGX_WORK_TIME_START	0x1700
#define AGX_WORK_TIME_END	0x1708
#define AGX_WORK_THRESHOLD	0x1800
#define AGX_WORK_ENTRY		0x1a00
#define AGX_WORK_SAVE		0x2000
#define AGX_WORK_SHARED		0x4000
#define AGX_WORK_USER_TIME	0x40
#define AGX_LANE_JOBS		0x100
#define AGX_LANE_CONTEXT	0x140
#define AGX_LANE_STAMP		0x1040

#define AGX_DISPATCH_FW		"agx/dispatch.bin"
#define AGX_DISPATCH_MAGIC	0x44584741
#define AGX_DISPATCH_SEED2	0x0badc0de
#define AGX_DISPATCH_HASH	0x9e3779b1
#define AGX_DISPATCH_SHOWN	4
#define AGX_BIND_WRITE		BIT(2)
#define AGX_BIND_KNOWN		(BIT(1) | BIT(2))

enum agx_cdm_alias {
	AGX_CDM_ALIAS_RW,
	AGX_CDM_ALIAS_RO,
	AGX_CDM_ALIAS_COPY,
	AGX_CDM_ALIAS_NONE,
};

static const char * const agx_cdm_alias_names[] = {
	[AGX_CDM_ALIAS_RW] = "rw",
	[AGX_CDM_ALIAS_RO] = "ro",
	[AGX_CDM_ALIAS_COPY] = "copy",
	[AGX_CDM_ALIAS_NONE] = "none",
};

static char *cdm_alias = "none";
module_param(cdm_alias, charp, 0444);
MODULE_PARM_DESC(cdm_alias, "client view of a compute Work page: rw (Gravity's alias), ro (read-only alias), copy (read-only copy of the register list and trampoline, separate save page), none (no alias, separate save page)");

struct agx_cdm_job {
	void *work;
	void *shared;
	void *copy;
	void *save;
	u64 work_va;
	u64 alias;
	u64 save_va;
};

struct agx_cdm {
	struct agx_cdm_job job[AGX_CDM_JOBS];
	void *pointers;
	void *ring;
	void *queue;
	void *stream;
	void *support;
	void *shared_state;
	u64 queue_va;
	u64 pointers_va;
	u64 ring_va;
	u64 stats_va;
	u64 support_va;
	u64 shared_state_va;
	unsigned int published;
	enum agx_cdm_alias mode;
};

struct agx_cdm_stream {
	u64 start;
	u64 end;
	u64 samplers;
	u32 nr_samplers;
};

struct agx_cdm_state {
	u32 fw_stamp;
	u32 driver_stamp;
	u32 pending;
	u32 done;
	u32 read;
	u32 channel_read;
	u32 channel_done;
};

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

static u64 agx_cdm_pool_page(unsigned int i)
{
	unsigned int per = AGX_CDM_BUFFER_SIZE / AGX_CDM_PAGE;

	return AGX_CDM_BUFFERS + (u64)(i / per) * AGX_CDM_BUFFER_STRIDE +
	       (u64)(i % per) * AGX_CDM_PAGE;
}

static int agx_cdm_pool(struct agx_device *adev)
{
	__le64 *dir;
	unsigned int i;
	int ret;

	ret = agx_alloc_at(adev, &adev->ctx1_low, AGX_CDM_DIRECTORY, AGX_CDM_DIRECTORY_SIZE,
			   AGX_PROT_GPU_SHARED_RW, (void **)&dir, NULL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_CDM_SCRATCH, AGX_CDM_SCRATCH_SIZE,
			   AGX_PROT_GPU_SHARED_RW, NULL, NULL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_CDM_MARKER, AGX_CDM_MARKER_SIZE,
			   AGX_PROT_GPU_SHARED_RW, NULL, NULL);
	if (ret)
		return ret;
	for (i = 0; i < AGX_CDM_NR_BUFFERS; i++) {
		ret = agx_alloc_at(adev, &adev->ctx1_low,
				   AGX_CDM_BUFFERS + (u64)i * AGX_CDM_BUFFER_STRIDE,
				   AGX_CDM_BUFFER_SIZE, AGX_PROT_GPU_SHARED_RW, NULL, NULL);
		if (ret)
			return ret;
	}
	for (i = 0; i < AGX_CDM_PAGES; i++)
		dir[i] = cpu_to_le64(agx_cdm_pool_page(i));
	return 0;
}

static int agx_cdm_lane(struct agx_device *adev, struct agx_cdm *c)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_queue_va q = {
		.uuid = AGX_CDM_UUID,
		.priority = AGX_CDM_PRIORITY,
		.compute = true,
	};
	void *unused;
	int ret;

	if (adev->fw->sizes->queue_jobs > AGX_LANE_CONTEXT - AGX_LANE_JOBS)
		return -EINVAL;
	ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &c->queue, &c->queue_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &c->pointers, &c->pointers_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_CDM_RING_ENTRIES * sizeof(u64), &c->ring,
			&c->ring_va) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &unused, &c->stats_va);
	if (ret)
		return ret;
	q.pointers = c->pointers_va;
	q.ring = c->ring_va;
	q.jobs = c->pointers_va + AGX_LANE_JOBS;
	q.context = c->pointers_va + AGX_LANE_CONTEXT;
	q.private = c->queue_va + adev->fw->sizes->queue;

	ops->queue_pointers(c->pointers, AGX_CDM_RING_ENTRIES, 0);
	ops->queue_jobs(c->pointers + AGX_LANE_JOBS, q.jobs);
	ops->queue_context(c->pointers + AGX_LANE_CONTEXT);
	agx_wr32(c->pointers + AGX_LANE_STAMP, -AGX_CDM_STAMP_STEP);
	return ops->queue(c->queue, &q);
}

static int agx_cdm_save_page(struct agx_device *adev, struct agx_cdm_job *j, unsigned int n)
{
	j->save_va = AGX_CDM_SAVE_PAGES + (u64)n * AGX_UAT_PAGE;
	return agx_alloc_at(adev, &adev->ctx1_low, j->save_va, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW,
			    &j->save, NULL);
}

static int agx_cdm_work(struct agx_device *adev, enum agx_cdm_alias mode, struct agx_cdm_job *j,
			unsigned int n)
{
	u64 pa;
	int ret;

	j->work_va = AGX_CDM_WORK + (u64)n * AGX_CDM_WORK_STRIDE;
	j->alias = AGX_CDM_ALIAS + (u64)n * AGX_UAT_PAGE;
	ret = agx_alloc_at(adev, &adev->fw_space, j->work_va, AGX_UAT_PAGE, AGX_PROT_FW_PRIV_RW,
			   &j->work, &pa) ?:
	      agx_alloc_at(adev, &adev->fw_space, j->work_va + AGX_WORK_SHARED, AGX_UAT_PAGE,
			   AGX_PROT_FW_SHARED_RW, &j->shared, NULL) ?:
	      agx_space_map(&adev->ctx_low, j->alias, pa, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW);
	if (ret)
		return ret;

	switch (mode) {
	case AGX_CDM_ALIAS_RW:
	case AGX_CDM_ALIAS_RO:
		j->save = j->work + AGX_WORK_SAVE;
		j->save_va = j->alias + AGX_WORK_SAVE;
		return agx_space_map(&adev->ctx1_low, j->alias, pa, AGX_UAT_PAGE,
				     mode == AGX_CDM_ALIAS_RW ? AGX_PROT_GPU_SHARED_RW :
								AGX_PROT_GPU_SHARED_RO);
	case AGX_CDM_ALIAS_COPY:
		return agx_alloc_at(adev, &adev->ctx1_low, j->alias, AGX_UAT_PAGE,
				    AGX_PROT_GPU_SHARED_RO, &j->copy, NULL) ?:
		       agx_cdm_save_page(adev, j, n);
	case AGX_CDM_ALIAS_NONE:
		return agx_cdm_save_page(adev, j, n);
	}
	return -EINVAL;
}

static int agx_cdm_setup(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_compute_pool pool = {
		.directory = AGX_CDM_DIRECTORY,
		.entries = AGX_CDM_DIRECTORY_SIZE / sizeof(u64),
		.pages = AGX_CDM_PAGES,
		.id = AGX_CDM_POOL_ID,
	};
	struct agx_cdm *c;
	__le32 *stream;
	unsigned int n;
	int ret;

	c = devm_kzalloc(adev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	ret = sysfs_match_string(agx_cdm_alias_names, cdm_alias);
	if (ret < 0)
		return ret;
	c->mode = ret;
	dev_info(adev->dev, "compute Work pages: client view %s\n", agx_cdm_alias_names[c->mode]);
	ret = agx_cdm_pool(adev) ?:
	      agx_cdm_lane(adev, c) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &c->support, &c->support_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &c->shared_state, &c->shared_state_va) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_CDM_STREAM, AGX_UAT_PAGE,
			   AGX_PROT_GPU_SHARED_RO, &c->stream, NULL);
	if (ret)
		return ret;
	for (n = 0; n < AGX_CDM_JOBS; n++) {
		ret = agx_cdm_work(adev, c->mode, &c->job[n], n);
		if (ret)
			return ret;
	}
	pool.shared_state = c->shared_state_va;
	ops->compute_support(c->support, &pool);
	stream = c->stream;
	stream[0] = cpu_to_le32(AGX_CDM_STREAM_END);
	stream[1] = 0;
	adev->cdm = c;
	return 0;
}

static void agx_cdm_flush_tlb(void)
{
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	__tlbi(aside1os, AGX_ASID(AGX_CDM_CONTEXT));
	dsb(sy);
	isb();
}

static int agx_cdm_encode(struct agx_device *adev, struct agx_cdm *c, unsigned int n,
			  const struct agx_cdm_stream *s)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_cdm_job *j = &c->job[n];
	u32 stamp = (n + 1) * AGX_CDM_STAMP_STEP;
	struct agx_compute job = {
		.stream = s->start,
		.stream_end = s->end,
		.sampler_array = s->samplers,
		.nr_samplers = s->nr_samplers,
		.scratch = AGX_CDM_SCRATCH,
		.marker = AGX_CDM_MARKER,
		.save_area = j->save_va,
	};
	struct agx_compute_hw hw = {
		.work = j->work_va,
		.microsequence = j->work_va + AGX_WORK_MSQ,
		.register_alias = j->alias + adev->fw->sizes->compute_regs,
		.entry = c->mode == AGX_CDM_ALIAS_NONE ? 0 : j->alias + AGX_WORK_ENTRY,
		.queue = c->queue_va,
		.stats = c->stats_va,
		.support = c->support_va,
		.notifier = j->work_va + AGX_WORK_NOTIFIER,
		.driver_stamp = j->work_va + AGX_WORK_SHARED,
		.fw_stamp = c->pointers_va + AGX_LANE_STAMP,
		.time_start = j->work_va + AGX_WORK_TIME_START,
		.time_end = j->work_va + AGX_WORK_TIME_END,
		.user_time = j->work_va + AGX_WORK_SHARED + AGX_WORK_USER_TIME,
		.identity = (u64)AGX_CDM_CONTEXT << 32 | (n + 1),
		.register_identity = (u64)AGX_CDM_CONTEXT << 32 | 1,
		.counter = n + 1,
		.generation = n + 1,
		.context = AGX_CDM_CONTEXT,
		.stamp = stamp,
		.event = AGX_CDM_EVENT,
		.ordinal = n,
	};
	u64 times = adev->timestamps_va + n * 2 * sizeof(u64);
	int ret;

	ret = ops->compute_check(&job, &hw);
	if (ret)
		return ret;
	ops->compute_work(j->work, &job, &hw);
	ops->compute_microsequence(j->work + AGX_WORK_MSQ, &job, &hw);
	ops->compute_entry(j->work + AGX_WORK_ENTRY, job.stream);
	ops->notifier(j->work + AGX_WORK_NOTIFIER, hw.work + AGX_WORK_THRESHOLD, hw.generation, 0,
		      hw.context);
	agx_wr32(j->work + AGX_WORK_THRESHOLD, 1);
	agx_wr32(j->shared, stamp - AGX_CDM_STAMP_STEP);
	if (c->mode == AGX_CDM_ALIAS_COPY) {
		u32 regs = adev->fw->sizes->compute_regs;

		memcpy(j->copy + regs, j->work + regs, adev->fw->sizes->compute_regs_size);
		memcpy(j->copy + AGX_WORK_ENTRY, j->work + AGX_WORK_ENTRY,
		       adev->fw->sizes->compute_entry);
	}
	memset(adev->timestamps + n * 2 * sizeof(u64), 0, 2 * sizeof(u64));
	agx_wr64(j->shared + AGX_WORK_USER_TIME, times);
	agx_wr64(j->shared + AGX_WORK_USER_TIME + 8, times + 8);
	return 0;
}

static int agx_cdm_publish(struct agx_device *adev, struct agx_cdm *c, unsigned int n)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_channel_kick kick = {
		.queue = c->queue_va,
		.tag = n + 1,
		.head = n + 1,
		.event = AGX_CDM_EVENT,
		.stage = AGX_STAGE_COMPUTE,
		.first = !n,
	};
	u32 tail = AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE);

	if (readl(adev->sgx + tail) != n) {
		dev_err(adev->dev, "compute channel tail is %u, not %u\n", readl(adev->sgx + tail), n);
		return -EBUSY;
	}
	agx_wr32(c->shared_state, n + 1);
	agx_wr64(c->ring + n * sizeof(u64), c->job[n].work_va);
	ops->queue_write(c->pointers, kick.head);
	ops->channel_msg(adev->work_ring[AGX_CDM_CHANNEL] + n * adev->fw->sizes->channel_msg, &kick);
	agx_cdm_flush_tlb();
	writel(n + 1, adev->sgx + tail);
	dsb(sy);
	return apple_rtkit_send_message(adev->rtk, AGX_EP_DOORBELL,
					ops->work_kick(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE), NULL,
					false);
}

static bool agx_cdm_released(struct agx_device *adev, struct agx_cdm *c, unsigned int n,
			     struct agx_cdm_state *s)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 cursor = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE);
	u32 stamp = (n + 1) * AGX_CDM_STAMP_STEP;

	s->fw_stamp = agx_rd32(c->pointers + AGX_LANE_STAMP);
	s->driver_stamp = agx_rd32(c->job[n].shared);
	s->pending = ops->notifier_pending(c->job[n].work + AGX_WORK_NOTIFIER);
	s->done = ops->queue_done(c->pointers);
	s->read = ops->queue_read(c->pointers);
	s->channel_read = readl(adev->sgx + cursor);
	s->channel_done = readl(adev->sgx + cursor + 8);

	return agx_stamp_reached(s->fw_stamp, stamp) &&
	       agx_stamp_reached(s->driver_stamp, stamp) && !s->pending &&
	       agx_reached(s->done, n + 1, AGX_CDM_RING_ENTRIES) &&
	       agx_reached(s->read, n + 1, AGX_CDM_RING_ENTRIES) &&
	       agx_reached(s->channel_read, n + 1, AGX_CDM_CHANNEL_ENTRIES) &&
	       agx_reached(s->channel_done, n + 1, AGX_CDM_CHANNEL_ENTRIES);
}

static void agx_cdm_report(struct agx_device *adev, struct agx_cdm *c, unsigned int n,
			   const struct agx_cdm_state *s, const char *what)
{
	struct agx_cdm_job *j = &c->job[n];
	const void *times = adev->timestamps + n * 2 * sizeof(u64);

	dev_info(adev->dev,
		 "compute job %u %s: stamps fw %#x driver %#x, notifier pending %u, queue done %u read %u, channel %u/%u, time %#llx..%#llx, user time %llu..%llu\n",
		 n, what, s->fw_stamp, s->driver_stamp, s->pending, s->done, s->read,
		 s->channel_read, s->channel_done, agx_rd64(j->work + AGX_WORK_TIME_START),
		 agx_rd64(j->work + AGX_WORK_TIME_END), agx_rd64(times), agx_rd64(times + 8));
	if (strcmp(what, "released")) {
		print_hex_dump(KERN_INFO, "agx work: ", DUMP_PREFIX_OFFSET, 16, 4,
			       j->work + adev->fw->sizes->compute_work - AGX_CDM_WORK_TAIL,
			       AGX_CDM_WORK_TAIL, false);
		print_hex_dump(KERN_INFO, "agx shared: ", DUMP_PREFIX_OFFSET, 16, 4, j->shared,
			       AGX_CDM_SHARED_DUMP, false);
	}
}

static void agx_cdm_save_report(struct agx_device *adev, struct agx_cdm_job *j, unsigned int n)
{
	unsigned int i, written = 0;

	for (i = 0; i < AGX_CDM_SAVE_SIZE / sizeof(u32); i++) {
		u32 v = agx_rd32(j->save + i * sizeof(u32));

		if (!v)
			continue;
		if (written++ < AGX_CDM_SAVE_SHOWN)
			dev_info(adev->dev, "compute job %u save area +%#x = %#010x\n", n,
				 i * (unsigned int)sizeof(u32), v);
	}
	dev_info(adev->dev, "compute job %u save area: %u nonzero words\n", n, written);
}

static int agx_cdm_run(struct agx_device *adev, const struct agx_cdm_stream *stream, u64 *t0,
		       u64 *t1)
{
	struct agx_cdm *c = adev->cdm;
	unsigned int n = c->published;
	struct agx_cdm_state s;
	const void *times;
	ktime_t start;
	int ret;

	if (n == AGX_CDM_JOBS)
		return -ENOSPC;
	ret = agx_cdm_encode(adev, c, n, stream);
	if (ret)
		return ret;
	start = ktime_get();
	ret = agx_cdm_publish(adev, c, n);
	if (ret)
		return ret;
	c->published++;
	while (!agx_cdm_released(adev, c, n, &s)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_CDM_TIMEOUT_MS) {
			agx_cdm_report(adev, c, n, &s, "stalled");
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	agx_cdm_report(adev, c, n, &s, "released");
	agx_cdm_save_report(adev, &c->job[n], n);
	times = adev->timestamps + n * 2 * sizeof(u64);
	*t0 = agx_rd64(times);
	*t1 = agx_rd64(times + 8);
	if (*t1 < *t0) {
		dev_err(adev->dev, "compute job %u ended at %llu ns, before its start at %llu ns\n",
			n, *t1, *t0);
		return -EPROTO;
	}
	dev_info(adev->dev, "firmware retired compute job %u in %lld ms\n", n,
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

int agx_compute(struct agx_device *adev)
{
	struct agx_cdm_stream empty = {
		.start = AGX_CDM_STREAM,
		.end = AGX_CDM_STREAM + 2 * sizeof(u32),
	};
	u64 t0, t1;
	int ret;

	ret = agx_cdm_setup(adev);
	if (ret)
		return ret;
	return agx_cdm_run(adev, &empty, &t0, &t1);
}

struct agx_dispatch_head {
	__le32 magic;
	__le32 version;
	__le32 nr_objects;
	__le32 nr_binds;
	__le32 nr_chunks;
	__le32 pad0;
	__le64 stream;
	__le64 stream_end;
	__le64 samplers;
	__le32 nr_samplers;
	__le32 pad1;
	__le64 out;
	__le32 words;
	__le32 seed;
	__le64 seed_va;
	__le64 guard_lo;
	__le64 guard_hi;
	__le32 guard_words;
	__le32 guard;
} __packed;

struct agx_dispatch_bind {
	__le32 object;
	__le32 flags;
	__le64 offset;
	__le64 range;
	__le64 va;
} __packed;

struct agx_dispatch_chunk {
	__le32 object;
	__le32 pad;
	__le64 offset;
	__le64 size;
	__le64 data;
} __packed;

struct agx_dispatch {
	const struct agx_dispatch_head *head;
	const struct agx_dispatch_bind *binds;
	unsigned int nr_objects;
	unsigned int nr_binds;
	void **cpu;
	u64 *size;
	u64 *pa;
};

static void *agx_dispatch_cpu(struct agx_dispatch *d, u64 va, u64 len)
{
	unsigned int i;

	for (i = 0; i < d->nr_binds; i++) {
		const struct agx_dispatch_bind *b = &d->binds[i];
		u64 bva = le64_to_cpu(b->va), range = le64_to_cpu(b->range);

		if (va >= bva && va + len <= bva + range)
			return d->cpu[le32_to_cpu(b->object)] + le64_to_cpu(b->offset) + (va - bva);
	}
	return NULL;
}

static int agx_dispatch_load(struct agx_device *adev, const struct firmware *fw,
			     struct agx_dispatch *d)
{
	const struct agx_dispatch_head *h = (const void *)fw->data;
	const struct agx_dispatch_chunk *chunks;
	const __le64 *sizes;
	unsigned int i, nr_chunks;
	size_t need;
	dma_addr_t dma;

	if (fw->size < sizeof(*h) || le32_to_cpu(h->magic) != AGX_DISPATCH_MAGIC ||
	    le32_to_cpu(h->version) != 1)
		return -EINVAL;
	d->head = h;
	d->nr_objects = le32_to_cpu(h->nr_objects);
	d->nr_binds = le32_to_cpu(h->nr_binds);
	nr_chunks = le32_to_cpu(h->nr_chunks);
	need = sizeof(*h) + d->nr_objects * sizeof(u64) + d->nr_binds * sizeof(*d->binds) +
	       nr_chunks * sizeof(*chunks);
	if (d->nr_objects > 256 || d->nr_binds > 256 || nr_chunks > 4096 || fw->size < need)
		return -EINVAL;
	sizes = (const void *)(h + 1);
	d->binds = (const void *)(sizes + d->nr_objects);
	chunks = (const void *)(d->binds + d->nr_binds);

	d->cpu = devm_kcalloc(adev->dev, d->nr_objects, sizeof(*d->cpu), GFP_KERNEL);
	d->size = devm_kcalloc(adev->dev, d->nr_objects, sizeof(*d->size), GFP_KERNEL);
	d->pa = devm_kcalloc(adev->dev, d->nr_objects, sizeof(*d->pa), GFP_KERNEL);
	if (!d->cpu || !d->size || !d->pa)
		return -ENOMEM;
	for (i = 0; i < d->nr_objects; i++) {
		d->size[i] = le64_to_cpu(sizes[i]);
		if (!d->size[i] || d->size[i] % AGX_UAT_PAGE || d->size[i] > SZ_16M)
			return -EINVAL;
		d->cpu[i] = dma_alloc_coherent(adev->dev, d->size[i], &dma, GFP_KERNEL);
		if (!d->cpu[i])
			return -ENOMEM;
		d->pa[i] = dma;
	}
	for (i = 0; i < nr_chunks; i++) {
		const struct agx_dispatch_chunk *k = &chunks[i];
		u32 o = le32_to_cpu(k->object);
		u64 off = le64_to_cpu(k->offset), n = le64_to_cpu(k->size);
		u64 data = le64_to_cpu(k->data);

		if (o >= d->nr_objects || off + n > d->size[o] || data + n > fw->size)
			return -EINVAL;
		memcpy(d->cpu[o] + off, fw->data + data, n);
	}
	return 0;
}

static int agx_dispatch_map(struct agx_device *adev, struct agx_dispatch *d)
{
	unsigned int i;
	int ret;

	for (i = 0; i < d->nr_binds; i++) {
		const struct agx_dispatch_bind *b = &d->binds[i];
		u32 o = le32_to_cpu(b->object), flags = le32_to_cpu(b->flags);
		u64 off = le64_to_cpu(b->offset), range = le64_to_cpu(b->range);
		u64 va = le64_to_cpu(b->va);

		if (o >= d->nr_objects || flags & ~AGX_BIND_KNOWN || off + range > d->size[o] ||
		    (off | range | va) % AGX_UAT_PAGE)
			return -EINVAL;
		ret = agx_space_map(&adev->ctx1_low, va, d->pa[o] + off, range,
				    flags & AGX_BIND_WRITE ? AGX_PROT_GPU_SHARED_RW :
							     AGX_PROT_GPU_SHARED_RO);
		if (ret) {
			dev_err(adev->dev, "cannot map %#llx+%#llx: %d\n", va, range, ret);
			return ret;
		}
	}
	return 0;
}

static int agx_dispatch_check(struct agx_device *adev, struct agx_dispatch *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	u32 words = le32_to_cpu(h->words), guard_words = le32_to_cpu(h->guard_words);
	u32 guard = le32_to_cpu(h->guard);
	const __le32 *out, *lo, *hi;
	unsigned int i, bad = 0, bad_guard = 0;

	out = agx_dispatch_cpu(d, le64_to_cpu(h->out), words * sizeof(u32));
	lo = agx_dispatch_cpu(d, le64_to_cpu(h->guard_lo), guard_words * sizeof(u32));
	hi = agx_dispatch_cpu(d, le64_to_cpu(h->guard_hi), guard_words * sizeof(u32));
	if (!out || !lo || !hi)
		return -EINVAL;
	for (i = 0; i < words; i++) {
		u32 want = (i * AGX_DISPATCH_HASH) ^ seed, got = le32_to_cpu(READ_ONCE(out[i]));

		if (got != want && bad++ < AGX_DISPATCH_SHOWN)
			dev_err(adev->dev, "word %u is %#010x, not %#010x\n", i, got, want);
	}
	for (i = 0; i < guard_words; i++) {
		bad_guard += le32_to_cpu(READ_ONCE(lo[i])) != guard;
		bad_guard += le32_to_cpu(READ_ONCE(hi[i])) != guard;
	}
	if (bad || bad_guard) {
		dev_err(adev->dev, "seed %#x: %u of %u words wrong, %u guard words changed\n", seed,
			bad, words, bad_guard);
		return -EPROTO;
	}
	return 0;
}

static int agx_dispatch_reset(struct agx_dispatch *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	u32 words = le32_to_cpu(h->words);
	__le32 *out, *s;
	unsigned int i;

	out = agx_dispatch_cpu(d, le64_to_cpu(h->out), words * sizeof(u32));
	s = agx_dispatch_cpu(d, le64_to_cpu(h->seed_va), sizeof(u32));
	if (!out || !s)
		return -EINVAL;
	for (i = 0; i < words; i++)
		out[i] = h->guard;
	*s = cpu_to_le32(seed);
	return 0;
}

static int agx_dispatch_once(struct agx_device *adev, struct agx_dispatch *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	struct agx_cdm_stream stream = {
		.start = le64_to_cpu(h->stream),
		.end = le64_to_cpu(h->stream_end),
		.samplers = le64_to_cpu(h->samplers),
		.nr_samplers = le32_to_cpu(h->nr_samplers),
	};
	u64 t0, t1;
	int ret;

	ret = agx_dispatch_reset(d, seed) ?:
	      agx_cdm_run(adev, &stream, &t0, &t1) ?:
	      agx_dispatch_check(adev, d, seed);
	if (ret)
		return ret;
	dev_info(adev->dev, "dispatch with seed %#x: all %u words right, guards intact, %llu ns on the GPU\n",
		 seed, le32_to_cpu(h->words), t1 - t0);
	return 0;
}

int agx_dispatch(struct agx_device *adev)
{
	struct agx_dispatch d = {};
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, AGX_DISPATCH_FW, adev->dev);
	if (ret)
		return ret;
	ret = agx_dispatch_load(adev, fw, &d) ?:
	      agx_dispatch_map(adev, &d);
	if (!ret) {
		agx_cdm_flush_tlb();
		ret = agx_dispatch_once(adev, &d, le32_to_cpu(d.head->seed)) ?:
		      agx_dispatch_once(adev, &d, AGX_DISPATCH_SEED2);
	}
	release_firmware(fw);
	return ret;
}
