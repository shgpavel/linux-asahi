/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_RENDER_H__
#define __AGX_RENDER_H__

#include <linux/types.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_fw.h"
#include "agx_job.h"
#include "agx_lane.h"

struct seq_file;

#define AGX_RENDER_WORKS	8
#define AGX_RP_LANES_STRIDE	0x800000ULL
#define AGX_RP_NR_LANES		128
#define AGX_RP_SCRATCH		(0x14000ULL * AGX_RENDER_WORKS)
#define AGX_RDR_SCRATCH_PAGES	((AGX_RP_LANES_STRIDE - AGX_RP_SCRATCH) / 0x4000)
#define AGX_RDR_SCRATCH_SLOT	(((AGX_RP_LANES_STRIDE - AGX_RP_SCRATCH) / AGX_RENDER_WORKS) & ~0x3fffULL)
#define AGX_RENDER_SPAN		0x100000000ULL
#define AGX_RP_BUFFERS		0x7180000000ULL
#define AGX_RENDER_PRIVATE_SIZE	0x48000000ULL
#define AGX_RENDER_RESERVED	(AGX_CONTEXT_BASE + 0x80000)
#define AGX_RENDER_RESERVED_END	(AGX_TVB_PAGE_ALIAS + AGX_TVB_PAGE_LIST)

struct agx_backing;
struct agx_device;
struct agx_space;

struct agx_rctx {
	struct agx_space *space;
	agx_client_alloc alloc;
	void *alloc_ctx;
	u64 private;
	u32 context;
	u32 id;
	struct agx_tvb_va tvb;
	struct agx_pool pool;
	u32 counted;
	u32 next_scene;
	unsigned int nr_leased;
	DECLARE_BITMAP(scenes, AGX_NR_SCENES);
	u32 blocks;
	u32 backed;
	u32 max_blocks;
	void (*reserve_wanted)(void *ctx);
	bool (*hold)(void *ctx);
	void (*reserve_held)(void *ctx);
	agx_client_free free;
	u32 initial_blocks;
	u32 wanted;
	DECLARE_BITMAP(windows, AGX_RP_NR_LANES);
	bool initialized;
};

struct agx_rwork {
	void *work;
	void *shared;
	struct agx_backing *priv;
	u64 va;
	u64 alias;
	unsigned int aliases;
	bool used;
};

struct agx_rlanes {
	struct agx_rctx *rctx;
	u32 window;
	struct agx_lane ta;
	struct agx_lane fragment;
	struct agx_rwork work[AGX_RENDER_WORKS];
	struct agx_rwork_store *store;
	void *meta;
	u64 meta_va;
	u64 scratch_va;
	DECLARE_BITMAP(scratch_backed, AGX_RDR_SCRATCH_PAGES);
	u32 heads[2];
	u32 published;
	u32 next_work;
	u32 uuids[2];
};

struct agx_rargs {
	struct agx_rlanes *lanes;
	bool exclusive;
	struct drm_asahi_cmd_render cmd;
	u64 times[4];
	struct agx_wait deps[2][2];
	u32 nr_deps[2];
};

struct agx_rticket {
	struct agx_rwork *work;
	u32 stamps[2];
	u32 heads[2];
	u32 epochs[2];
	u32 scene;
	bool held;
};

struct agx_rstate {
	u32 fw_stamps[2];
	u32 driver_stamps[2];
	u32 pending;
	u32 done[2];
	u32 read[2];
	u32 channel_read[2];
	u32 channel_done[2];
};

int agx_rctx_init(struct agx_device *adev, struct agx_rctx *c, struct agx_space *space,
		  agx_client_alloc alloc, void *ctx, u64 private, u64 end, u32 context, u32 id);
extern unsigned int agx_scratch_threads;
extern unsigned int agx_shrink_ms;

void agx_rctx_reserve(struct agx_device *adev, struct agx_rctx *c, u32 frame);
bool agx_rctx_grown(const struct agx_rctx *c);
void agx_rctx_shrink(struct agx_device *adev, struct agx_rctx *c);
void agx_rctx_fini(struct agx_device *adev, struct agx_rctx *c);
void agx_render_reset(struct agx_device *adev);
int agx_render_grow(struct agx_device *adev, const struct agx_grow_req *r);
bool agx_render_tiled(const struct agx_rargs *a, const struct agx_rticket *t);
void agx_render_trace(struct agx_device *adev, int slot);
int agx_render_subpipes(struct seq_file *m, struct agx_device *adev);
int agx_render_tvb(struct seq_file *m, struct agx_device *adev);
int agx_rlanes_init(struct agx_device *adev, struct agx_rlanes *l, struct agx_rctx *c, u32 window,
		    u32 index, u32 uuid_ta, u32 uuid_fragment);
void agx_rlanes_events(struct agx_rlanes *l, u32 index);
void agx_rlanes_unmap(struct agx_rlanes *l);
void agx_rlanes_retire(struct agx_device *adev, struct agx_rlanes *l);
void agx_rlanes_reset(struct agx_device *adev, struct agx_rlanes *l);
int agx_render_validate(const struct drm_asahi_cmd_render *cmd, u64 *scratch);
int agx_rlanes_reserve(struct agx_device *adev, struct agx_rlanes *l, u64 scratch, bool exclusive);
int agx_render_publish(struct agx_device *adev, const struct agx_rargs *a, struct agx_rticket *t);
void agx_render_span(const struct agx_rticket *t, u64 *start, u64 *end);
u64 agx_render_busy(const struct agx_rticket *t, unsigned int stage);
void agx_render_put(const struct agx_rargs *a, struct agx_rticket *t);
bool agx_render_released(struct agx_device *adev, const struct agx_rargs *a,
			 const struct agx_rticket *t, struct agx_rstate *s);
bool agx_render_fetched(struct agx_device *adev, const struct agx_rargs *a,
			const struct agx_rticket *t);
void agx_render_report(struct agx_device *adev, const struct agx_rargs *a,
		       const struct agx_rticket *t, const struct agx_rstate *s, const char *what);

#endif
