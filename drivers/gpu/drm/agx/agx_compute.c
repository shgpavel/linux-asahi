// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/soc/apple/rtkit.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_CDM_WORK		(AGX_H + 0x200000000ULL)
#define AGX_CDM_ALIAS		0x7100000000ULL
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
#define AGX_CDM_STREAM		0x1000000000ULL
#define AGX_CDM_STREAM_END	0x40000000
#define AGX_CDM_PRIORITY	2
#define AGX_CDM_CHANNEL		(AGX_CDM_PRIORITY * AGX_NR_STAGES + AGX_STAGE_COMPUTE)
#define AGX_CDM_POOL_ID		3
#define AGX_CDM_UUID		2
#define AGX_CDM_EVENT		(32 + AGX_STAGE_COMPUTE)
#define AGX_CDM_CONTEXT		1
#define AGX_CDM_RING_ENTRIES	0x500
#define AGX_CDM_CHANNEL_ENTRIES	256
#define AGX_CDM_STAMP_STEP	0x100
#define AGX_CDM_STAMP		0x100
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

struct agx_cdm {
	void *work;
	void *shared;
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
	agx_wr32(c->pointers + AGX_LANE_STAMP, AGX_CDM_STAMP - AGX_CDM_STAMP_STEP);
	return ops->queue(c->queue, &q);
}

static int agx_cdm_work(struct agx_device *adev, struct agx_cdm *c)
{
	u64 pa;

	return agx_alloc_at(adev, &adev->fw_space, AGX_CDM_WORK, AGX_UAT_PAGE, AGX_PROT_FW_PRIV_RW,
			    &c->work, &pa) ?:
	       agx_alloc_at(adev, &adev->fw_space, AGX_CDM_WORK + AGX_WORK_SHARED, AGX_UAT_PAGE,
			    AGX_PROT_FW_SHARED_RW, &c->shared, NULL) ?:
	       agx_space_map(&adev->ctx_low, AGX_CDM_ALIAS, pa, AGX_UAT_PAGE,
			     AGX_PROT_GPU_SHARED_RW) ?:
	       agx_space_map(&adev->ctx1_low, AGX_CDM_ALIAS, pa, AGX_UAT_PAGE,
			     AGX_PROT_GPU_SHARED_RW) ?:
	       agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &c->support, &c->support_va) ?:
	       agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &c->shared_state,
			 &c->shared_state_va) ?:
	       agx_alloc_at(adev, &adev->ctx1_low, AGX_CDM_STREAM, AGX_UAT_PAGE,
			    AGX_PROT_GPU_SHARED_RO, &c->stream, NULL);
}

static int agx_cdm_encode(struct agx_device *adev, struct agx_cdm *c)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_compute_pool pool = {
		.directory = AGX_CDM_DIRECTORY,
		.shared_state = c->shared_state_va,
		.entries = AGX_CDM_DIRECTORY_SIZE / sizeof(u64),
		.pages = AGX_CDM_PAGES,
		.id = AGX_CDM_POOL_ID,
	};
	struct agx_compute job = {
		.stream = AGX_CDM_STREAM,
		.stream_end = AGX_CDM_STREAM + 2 * sizeof(u32),
		.scratch = AGX_CDM_SCRATCH,
		.marker = AGX_CDM_MARKER,
		.save_area = AGX_CDM_ALIAS + AGX_WORK_SAVE,
	};
	struct agx_compute_hw hw = {
		.work = AGX_CDM_WORK,
		.microsequence = AGX_CDM_WORK + AGX_WORK_MSQ,
		.register_alias = AGX_CDM_ALIAS + adev->fw->sizes->compute_regs,
		.entry = AGX_CDM_ALIAS + AGX_WORK_ENTRY,
		.queue = c->queue_va,
		.stats = c->stats_va,
		.support = c->support_va,
		.notifier = AGX_CDM_WORK + AGX_WORK_NOTIFIER,
		.driver_stamp = AGX_CDM_WORK + AGX_WORK_SHARED,
		.fw_stamp = c->pointers_va + AGX_LANE_STAMP,
		.time_start = AGX_CDM_WORK + AGX_WORK_TIME_START,
		.time_end = AGX_CDM_WORK + AGX_WORK_TIME_END,
		.user_time = AGX_CDM_WORK + AGX_WORK_SHARED + AGX_WORK_USER_TIME,
		.identity = (u64)AGX_CDM_CONTEXT << 32 | 1,
		.register_identity = (u64)AGX_CDM_CONTEXT << 32 | 1,
		.counter = 1,
		.generation = 1,
		.context = AGX_CDM_CONTEXT,
		.stamp = AGX_CDM_STAMP,
		.event = AGX_CDM_EVENT,
		.ordinal = 0,
	};
	__le32 *stream = c->stream;
	int ret;

	ret = ops->compute_check(&job, &hw);
	if (ret)
		return ret;
	stream[0] = cpu_to_le32(AGX_CDM_STREAM_END);
	stream[1] = 0;
	ops->compute_support(c->support, &pool);
	ops->compute_work(c->work, &job, &hw);
	ops->compute_microsequence(c->work + AGX_WORK_MSQ, &job, &hw);
	ops->compute_entry(c->work + AGX_WORK_ENTRY, job.stream);
	ops->notifier(c->work + AGX_WORK_NOTIFIER, hw.work + AGX_WORK_THRESHOLD, hw.generation, 0,
		      hw.context);
	agx_wr32(c->work + AGX_WORK_THRESHOLD, 1);
	agx_wr32(c->shared, AGX_CDM_STAMP - AGX_CDM_STAMP_STEP);
	memset(adev->timestamps, 0, 2 * sizeof(u64));
	*(__le64 *)(c->shared + AGX_WORK_USER_TIME) = cpu_to_le64(adev->timestamps_va);
	*(__le64 *)(c->shared + AGX_WORK_USER_TIME + 8) = cpu_to_le64(adev->timestamps_va + 8);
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

static int agx_cdm_publish(struct agx_device *adev, struct agx_cdm *c)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_channel_kick kick = {
		.queue = c->queue_va,
		.tag = 1,
		.head = 1,
		.event = AGX_CDM_EVENT,
		.stage = AGX_STAGE_COMPUTE,
		.first = true,
	};
	u32 tail = AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE);

	if (readl(adev->sgx + tail)) {
		dev_err(adev->dev, "compute channel tail is %u, not 0\n", readl(adev->sgx + tail));
		return -EBUSY;
	}
	agx_wr32(c->shared_state, 1);
	*(__le64 *)c->ring = cpu_to_le64(AGX_CDM_WORK);
	ops->queue_pointers(c->pointers, AGX_CDM_RING_ENTRIES, kick.head);
	ops->channel_msg(adev->work_ring[AGX_CDM_CHANNEL], &kick);
	agx_cdm_flush_tlb();
	writel(1, adev->sgx + tail);
	dsb(sy);
	return apple_rtkit_send_message(adev->rtk, AGX_EP_DOORBELL,
					ops->work_kick(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE), NULL,
					false);
}

struct agx_cdm_state {
	u32 fw_stamp;
	u32 driver_stamp;
	u32 pending;
	u32 done;
	u32 read;
	u32 channel_read;
	u32 channel_done;
};

static bool agx_cdm_released(struct agx_device *adev, struct agx_cdm *c, struct agx_cdm_state *s)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 cursor = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_CDM_PRIORITY, AGX_STAGE_COMPUTE);

	s->fw_stamp = agx_rd32(c->pointers + AGX_LANE_STAMP);
	s->driver_stamp = agx_rd32(c->shared);
	s->pending = ops->notifier_pending(c->work + AGX_WORK_NOTIFIER);
	s->done = ops->queue_done(c->pointers);
	s->read = ops->queue_read(c->pointers);
	s->channel_read = readl(adev->sgx + cursor);
	s->channel_done = readl(adev->sgx + cursor + 8);

	return agx_stamp_reached(s->fw_stamp, AGX_CDM_STAMP) &&
	       agx_stamp_reached(s->driver_stamp, AGX_CDM_STAMP) && !s->pending &&
	       agx_reached(s->done, 1, AGX_CDM_RING_ENTRIES) &&
	       agx_reached(s->read, 1, AGX_CDM_RING_ENTRIES) &&
	       agx_reached(s->channel_read, 1, AGX_CDM_CHANNEL_ENTRIES) &&
	       agx_reached(s->channel_done, 1, AGX_CDM_CHANNEL_ENTRIES);
}

static void agx_cdm_report(struct agx_device *adev, struct agx_cdm *c,
			   const struct agx_cdm_state *s, const char *what)
{
	dev_info(adev->dev,
		 "compute %s: stamps fw %#x driver %#x, notifier pending %u, queue done %u read %u, channel %u/%u, time %#llx..%#llx, user time %#llx..%#llx\n",
		 what, s->fw_stamp, s->driver_stamp, s->pending, s->done, s->read, s->channel_read,
		 s->channel_done, agx_rd64(c->work + AGX_WORK_TIME_START),
		 agx_rd64(c->work + AGX_WORK_TIME_END), agx_rd64(adev->timestamps),
		 agx_rd64(adev->timestamps + 8));
	print_hex_dump(KERN_INFO, "agx work: ", DUMP_PREFIX_OFFSET, 16, 4,
		       c->work + adev->fw->sizes->compute_work - AGX_CDM_WORK_TAIL, AGX_CDM_WORK_TAIL,
		       false);
	print_hex_dump(KERN_INFO, "agx shared: ", DUMP_PREFIX_OFFSET, 16, 4, c->shared,
		       AGX_CDM_SHARED_DUMP, false);
}

int agx_compute(struct agx_device *adev)
{
	struct agx_cdm c = {};
	struct agx_cdm_state s;
	u64 t0, t1;
	ktime_t start;
	int ret;

	ret = agx_cdm_pool(adev) ?:
	      agx_cdm_lane(adev, &c) ?:
	      agx_cdm_work(adev, &c) ?:
	      agx_cdm_encode(adev, &c);
	if (ret)
		return ret;

	start = ktime_get();
	ret = agx_cdm_publish(adev, &c);
	if (ret)
		return ret;
	while (!agx_cdm_released(adev, &c, &s)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_CDM_TIMEOUT_MS) {
			agx_cdm_report(adev, &c, &s, "stalled");
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	agx_cdm_report(adev, &c, &s, "released");
	t0 = agx_rd64(adev->timestamps);
	t1 = agx_rd64(adev->timestamps + 8);
	if (t1 < t0) {
		dev_err(adev->dev, "compute job ended at %llu ns, before its start at %llu ns\n", t1, t0);
		return -EPROTO;
	}
	dev_info(adev->dev, "firmware retired the empty compute job in %lld ms\n",
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}
