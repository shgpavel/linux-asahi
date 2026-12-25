/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_LANE_H__
#define __AGX_LANE_H__

#include <linux/math64.h>
#include <linux/time64.h>
#include <linux/types.h>
#include <asm/arch_timer.h>

#include "agx_pool.h"

#define AGX_LANE_PRIORITY	2
#define AGX_LANE_RING_ENTRIES	0x500
#define AGX_LANE_EVENT(index)	(32 + 3 * (index) + 2)
#define AGX_LANE_EVENT_TA(index)	(32 + 3 * (index))
#define AGX_LANE_EVENT_FRAGMENT(index)	(32 + 3 * (index) + 1)
#define AGX_FIRST_QUEUE_UUID	5
#define AGX_CHANNEL_ENTRIES	256
#define AGX_STAMP_STEP		0x100
#define AGX_LANE_STAMP		0x1040
#define AGX_CDM_DIRECTORY	0x71a0000000ULL
#define AGX_CDM_TABLE		(AGX_CDM_DIRECTORY + AGX_POOL_DIRECTORY_SIZE + AGX_UAT_PAGE)
#define AGX_CDM_BUFFERS		0x71b0000000ULL
#define AGX_CDM_NR_BUFFERS	16U
#define AGX_CDM_THREADS		8192U
#define AGX_POOL_START		0x7000000000ULL
#define AGX_POOL_END		0x7300000000ULL
#define AGX_CDM_SCRATCH_SIZE	0x20000
#define AGX_CDM_MARKER_SIZE	0x4000

struct agx_device;
struct agx_space;

struct agx_wait {
	u64 stamp;
	u32 value;
	u32 event;
	u32 stamp_self;
	u32 uuid;
	u32 kind;
};

struct agx_lane {
	void *queue;
	void *pointers;
	void *ring;
	void *stats;
	u64 queue_va;
	u64 pointers_va;
	u64 ring_va;
	u64 stats_va;
	u32 event;
	u32 published;
	u64 shared_va;
	u32 uuid;
	u32 stamp0;
	u32 head;
	u32 last;
	u32 last_slot;
	bool waitable;
	bool compute;
	bool owned;
	struct agx_lane_store *store;
};

struct agx_work {
	void *work;
	void *shared;
	u64 work_va;
	u64 alias;
	u64 save_va;
	u64 scratch;
	u64 marker;
	bool used;
	struct agx_work_store *store;
};

struct agx_cdm_args {
	struct agx_lane *lane;
	struct agx_work *work;
	struct agx_pool *pool;
	u64 stream;
	u64 stream_end;
	u64 samplers;
	u32 nr_samplers;
	u64 time_start;
	u64 time_end;
	u32 context;
	struct agx_wait deps[1];
	u32 nr_deps;
};

struct agx_cdm_ticket {
	u32 stamp;
	u32 head;
	u32 epoch;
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

static inline bool agx_channel_passed(u32 cursor, const u32 *published, u32 epoch)
{
	u32 now = READ_ONCE(*published);

	return (s32)(now - (now - cursor) % AGX_CHANNEL_ENTRIES - epoch) >= 0;
}

static inline u64 agx_ticks_ns(u64 ticks)
{
	return ticks * 125 / 3;
}

static inline u64 agx_elapsed_ns(u64 start, u64 end)
{
	return start && end > start ? agx_ticks_ns(end - start) : 0;
}

static inline u64 agx_now_ns(void)
{
	return mul_u64_u32_div(arch_timer_read_counter(), NSEC_PER_SEC, arch_timer_get_cntfrq());
}

int agx_lane_init(struct agx_device *adev, struct agx_lane *l, u32 uuid, u32 event);
int agx_lane_reset(struct agx_device *adev, struct agx_lane *l);
bool agx_lane_target(const struct agx_lane *l, u32 kind, struct agx_wait *w);
int agx_lane_setup(struct agx_device *adev, struct agx_lane *l, u32 uuid, u32 event, bool compute,
		   const struct agx_lane *owner, u32 stamp);
void agx_lane_retire(struct agx_device *adev, const struct agx_lane *l);
int agx_lane_destroy_context(struct agx_device *adev, const struct agx_lane *l, u32 *target);
void agx_work_retire(struct agx_device *adev, const struct agx_work *w);
void agx_work_reset(struct agx_work *w);
int agx_work_init(struct agx_device *adev, struct agx_work *w, agx_client_alloc alloc, void *ctx,
		  u64 client_va);
int agx_cdm_pool_init(struct agx_device *adev, struct agx_pool *pool, agx_client_alloc alloc,
		      void *ctx, u32 id);
void agx_cdm_pool_fini(struct agx_device *adev, struct agx_pool *pool);
void agx_cdm_pool_shrink(struct agx_device *adev, struct agx_pool *pool, agx_client_free free,
			 void *ctx);
void agx_cdm_pools_reset(struct agx_device *adev);
int agx_cdm_publish(struct agx_device *adev, const struct agx_cdm_args *a,
		    struct agx_cdm_ticket *t);
void agx_cdm_span(const struct agx_cdm_args *a, u64 *start, u64 *end);
u64 agx_cdm_busy(const struct agx_cdm_args *a);
bool agx_cdm_released(struct agx_device *adev, const struct agx_cdm_args *a,
		      const struct agx_cdm_ticket *t, struct agx_cdm_state *s);
bool agx_cdm_fetched(struct agx_device *adev, const struct agx_cdm_args *a,
		     const struct agx_cdm_ticket *t);
void agx_cdm_report(struct agx_device *adev, const struct agx_cdm_args *a,
		    const struct agx_cdm_state *s, const char *what);

#endif
