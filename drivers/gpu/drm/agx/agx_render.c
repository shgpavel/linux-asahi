// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/string.h>
#include <asm/tlbflush.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_job.h"
#include "agx_lane.h"
#include "agx_payload.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_RDR_CONTEXT		1
#define AGX_RDR_UUID_TA		3
#define AGX_RDR_UUID_FRAGMENT	4
#define AGX_RDR_POOL_ID		59
#define AGX_RDR_SLOT		(AGX_RDR_POOL_ID + 4)
#define AGX_RDR_WORK		(AGX_H + 0x210000000ULL)
#define AGX_RDR_TVB		(AGX_H + 0x220000000ULL)
#define AGX_RDR_ALIAS		0x7210000000ULL
#define AGX_RDR_EMPTY		(AGX_H + 0xc0602800ULL)
#define AGX_RDR_PRIVATE		(AGX_CONTEXT_BASE + 0xc0000000ULL)
#define AGX_RDR_SCRATCH_SIZE	SZ_1M
#define AGX_RDR_DIRECTORY	(AGX_RDR_PRIVATE + 0x35d8000ULL)
#define AGX_RDR_TABLE		(AGX_RDR_DIRECTORY + 0x408000ULL)
#define AGX_RDR_BUFFERS		(AGX_RDR_TABLE + 0x18000ULL)
#define AGX_RDR_NR_BUFFERS	8
#define AGX_RDR_BUFFER_STRIDE	0x208000
#define AGX_RDR_BUFFER_PAGES	512
#define AGX_RDR_OPERAND_PAGE	SZ_4K
#define AGX_RDR_TABLE_SIZE	0x10000
#define AGX_RDR_TABLE_STRIDE	0x40
#define AGX_RDR_TABLE_VALID	BIT_ULL(61)
#define AGX_RDR_TA_STAMP	0xc00
#define AGX_RDR_FRAGMENT_STAMP	0x100
#define AGX_RDR_TIMEOUT_MS	3000
#define AGX_RDR_RUNS		2
#define AGX_RDR_GUARD		0xa5a5a5a5
#define AGX_RDR_SHOWN		8
#define AGX_RDR_FLAGS		(DRM_ASAHI_RENDER_PROCESS_EMPTY_TILES | DRM_ASAHI_RENDER_DBIAS_IS_INT)
#define AGX_RDR_USC_BASE	BIT_ULL(40)
#define AGX_RDR_BIND		0xffff800000000000ULL
#define AGX_RDR_TA_GATE		0xa900400020ULL
#define AGX_RDR_FRAGMENT_GATE	0xd500400020ULL
#define AGX_RDR_TA_IDENTITY	0x08009f520900a6bbULL
#define AGX_RDR_FRAGMENT_IDENTITY 0x08009f520900a6baULL
#define AGX_RDR_TA_WORK_STAMP	0x120
#define AGX_RDR_FRAGMENT_WORK_STAMP 0x121
#define AGX_RDR_COMPLETION	4
#define AGX_RDR_AUX_PAGES	0x100000
#define AGX_RDR_AUX_FLAGS	0xc000
#define AGX_RDR_AUX_INIT	0x0000035b60000000ULL
#define AGX_RDR_AUX_INIT_AT	0x600
#define AGX_RDR_FRAGMENT_END	0x2080

#define AGX_RW_NOTIFIER		0x200
#define AGX_RW_TA		0x2940
#define AGX_RW_TA_PRELUDE	0x4000
#define AGX_RW_TA_MSQ		0x6340
#define AGX_RW_FRAGMENT_PAGE	0x8000
#define AGX_RW_FRAGMENT		0x9b40
#define AGX_RW_FRAGMENT_PRELUDE	0xc000
#define AGX_RW_FRAGMENT_MSQ	0xd680
#define AGX_RW_PRIVATE		0x10000
#define AGX_RW_SHARED		0xc000
#define AGX_RS_TA_TAIL		0x0
#define AGX_RS_FRAGMENT_TAIL	0x4000
#define AGX_RS_TA_STAMP		0x8000
#define AGX_RS_FRAGMENT_STAMP	0x8040
#define AGX_RS_COUNT		0x8080

#define AGX_TVB_MANAGER		0x0
#define AGX_TVB_SCENES		0x4000
#define AGX_TVB_CONTROL		0x8000
#define AGX_TVB_SCENE_LIST	0xc000
#define AGX_TVB_LOW		0x10000
#define AGX_TVB_COUNTER		0x10000
#define AGX_TVB_BLOCK_LIST	0x14000
#define AGX_TVB_BLOCK_LIST_SIZE	0x10000
#define AGX_TVB_PAGES		0x24000
#define AGX_TVB_HIGH		(AGX_TVB_BLOCK_LIST_SIZE + AGX_TVB_PAGE_LIST)
#define AGX_TVB_SCENE_RECORD	0x80

#define AGX_META_PAGES		5
#define AGX_META_DEFLAKE3	0x4000
#define AGX_META_DEFLAKE2	0x4020
#define AGX_META_DEFLAKE1	0x42a0
#define AGX_META_TA_STATUS	0x8240
#define AGX_META_FRAGMENT_STATUS 0xc2c0
#define AGX_META_AUX		0x10000
#define AGX_META_LAYERED	0x100

#define AGX_RENDER_FW		"agx/render.bin"
#define AGX_RENDER_MAGIC	0x52584741

enum agx_rdr_view {
	AGX_RDR_VIEW_RW,
	AGX_RDR_VIEW_RO,
	AGX_RDR_VIEW_NONE,
};

static const char * const agx_rdr_view_names[] = {
	[AGX_RDR_VIEW_RW] = "rw",
	[AGX_RDR_VIEW_RO] = "ro",
	[AGX_RDR_VIEW_NONE] = "none",
};

static char *render_alias = "none";
module_param(render_alias, charp, 0444);
MODULE_PARM_DESC(render_alias, "client view of the TA and fragment Work pages: rw (Gravity's alias), ro, none (default; the firmware reads the register lists through its own context)");

static char *render_pages = "rw";
module_param(render_pages, charp, 0444);
MODULE_PARM_DESC(render_pages, "client view of the firmware's tiler page list: rw (default; the tiler writes it through the client context), ro, none");

static const u64 agx_rdr_view_prot[] = {
	[AGX_RDR_VIEW_RW] = AGX_PROT_GPU_SHARED_RW,
	[AGX_RDR_VIEW_RO] = AGX_PROT_GPU_SHARED_RO,
};

static int agx_rdr_view(struct agx_device *adev, const char *name, const char *value)
{
	int view = sysfs_match_string(agx_rdr_view_names, value);

	if (view < 0)
		dev_err(adev->dev, "unknown %s view %s\n", name, value);
	return view;
}

struct agx_rdr {
	struct agx_lane ta;
	struct agx_lane fragment;
	void *work;
	void *shared;
	void *support;
	void *support_shared;
	void *counter;
	void *scratch;
	u64 support_va;
	u64 support_shared_va;
	struct agx_tvb_va tvb;
	u32 heads[2];
	u32 epochs[2];
	u32 published;
	u32 submitted;
	u32 counted;
	bool initialized;
};

struct agx_rdr_ticket {
	u32 stamps[2];
	u32 heads[2];
	u32 epochs[2];
};

struct agx_rdr_state {
	u32 fw_stamps[2];
	u32 driver_stamps[2];
	u32 pending;
	u32 done[2];
	u32 read[2];
	u32 channel_read[2];
	u32 channel_done[2];
};

struct agx_render_head {
	struct agx_payload_head h;
	__le64 target;
	__le64 target_size;
	__le32 clear;
	__le32 color;
	struct drm_asahi_cmd_render cmd;
} __packed;

static const enum agx_stage agx_rdr_stages[2] = { AGX_STAGE_TA, AGX_STAGE_FRAGMENT };

static u32 agx_rd32(const void *p)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)p));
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

static struct agx_lane *agx_rdr_lane(struct agx_rdr *r, int stage)
{
	return stage ? &r->fragment : &r->ta;
}

static u32 agx_rdr_channel(int stage)
{
	return AGX_LANE_PRIORITY * AGX_NR_STAGES + agx_rdr_stages[stage];
}

static u64 agx_rdr_operand(unsigned int i)
{
	return AGX_RDR_BUFFERS + (u64)(i / AGX_RDR_BUFFER_PAGES) * AGX_RDR_BUFFER_STRIDE +
	       (u64)(i % AGX_RDR_BUFFER_PAGES) * AGX_RDR_OPERAND_PAGE;
}

static int agx_rdr_pool(struct agx_device *adev, struct agx_rdr *r)
{
	u32 pages = AGX_RDR_NR_BUFFERS * AGX_RDR_BUFFER_PAGES;
	u32 entries = ALIGN(2 * pages, AGX_UAT_PAGE / sizeof(u64));
	struct agx_compute_pool p = {
		.directory = AGX_RDR_DIRECTORY,
		.table = AGX_RDR_TABLE,
		.entries = entries,
		.pages = pages,
		.id = AGX_RDR_POOL_ID,
		.buffers = AGX_RDR_NR_BUFFERS,
	};
	__le64 *dir;
	void *table;
	unsigned int i;
	int ret;

	ret = agx_alloc_at(adev, &adev->ctx1_low, AGX_RDR_DIRECTORY, entries * sizeof(u64),
			   AGX_PROT_GPU_SHARED_RW, (void **)&dir, NULL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_RDR_TABLE, AGX_RDR_TABLE_SIZE,
			   AGX_PROT_GPU_SHARED_RW, &table, NULL);
	if (ret)
		return ret;
	for (i = 0; i < AGX_RDR_NR_BUFFERS; i++) {
		u64 buffer = AGX_RDR_BUFFERS + (u64)i * AGX_RDR_BUFFER_STRIDE;

		ret = agx_alloc_pages(adev, &adev->ctx1_low, buffer,
				      AGX_RDR_BUFFER_PAGES * AGX_RDR_OPERAND_PAGE,
				      AGX_PROT_GPU_SHARED_RW);
		if (ret)
			return ret;
		agx_wr64(table + i * AGX_RDR_TABLE_STRIDE, buffer | AGX_RDR_TABLE_VALID);
	}
	for (i = 0; i < pages; i++)
		dir[i] = cpu_to_le64(agx_rdr_operand(i));

	mutex_lock(&adev->arena_lock);
	ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &r->support, &r->support_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &r->support_shared,
			&r->support_shared_va);
	mutex_unlock(&adev->arena_lock);
	if (ret)
		return ret;
	p.shared_state = r->support_shared_va;
	adev->fw->ops->compute_support(r->support, &p);
	return 0;
}

static int agx_rdr_tvb(struct agx_device *adev, struct agx_rdr *r)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_tvb_va *t = &r->tvb;
	int view = agx_rdr_view(adev, "render_pages", render_pages);
	void *low, *high;
	u64 high_pa, off;
	unsigned int i;
	int ret;

	if (view < 0)
		return view;

	*t = (struct agx_tvb_va) {
		.manager = AGX_RDR_TVB + AGX_TVB_MANAGER,
		.scenes = AGX_RDR_TVB + AGX_TVB_SCENES,
		.control = AGX_RDR_TVB + AGX_TVB_CONTROL,
		.scene_list = AGX_RDR_TVB + AGX_TVB_SCENE_LIST,
		.counter = AGX_RDR_TVB + AGX_TVB_COUNTER,
		.blocks = AGX_RDR_TVB + AGX_TVB_BLOCK_LIST,
		.pages = AGX_RDR_TVB + AGX_TVB_PAGES,
		.pool_slots = AGX_TVB_POOL_SLOTS,
		.slot = AGX_RDR_SLOT,
	};
	ret = agx_alloc_at(adev, &adev->ctx1_low, AGX_TVB_POOL_SLOTS, AGX_UAT_PAGE,
			   AGX_PROT_GPU_SHARED_RW, NULL, NULL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_TVB_CYCLE, AGX_UAT_PAGE,
			   AGX_PROT_GPU_SHARED_RW, NULL, NULL);
	if (ret)
		return ret;
	for (i = 0; i < AGX_TVB_BLOCKS; i++) {
		ret = agx_alloc_pages(adev, &adev->ctx1_low,
				      AGX_TVB_BLOCK_BASE + (u64)i * AGX_TVB_BLOCK_STRIDE,
				      AGX_TVB_BLOCK_SIZE, AGX_PROT_GPU_SHARED_RW);
		if (ret)
			return ret;
	}

	ret = agx_alloc_at(adev, &adev->fw_space, AGX_RDR_TVB, AGX_TVB_LOW, AGX_PROT_FW_PRIV_RW,
			   &low, NULL) ?:
	      agx_alloc_at(adev, &adev->fw_space, t->counter, AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RW,
			   &r->counter, NULL) ?:
	      agx_alloc_at(adev, &adev->fw_space, t->blocks, AGX_TVB_HIGH, AGX_PROT_FW_PRIV_RW,
			   &high, &high_pa);
	if (ret)
		return ret;
	for (off = 0; off < AGX_TVB_LOW; off += AGX_UAT_PAGE)
		ops->tvb_page(low + off, t, AGX_RDR_TVB + off);
	ops->tvb_page(r->counter, t, t->counter);
	for (off = 0; off < AGX_TVB_HIGH; off += AGX_UAT_PAGE)
		ops->tvb_page(high + off, t, t->blocks + off);

	if (view != AGX_RDR_VIEW_NONE) {
		ret = agx_space_map(&adev->ctx1_low, AGX_TVB_PAGE_ALIAS,
				    high_pa + AGX_TVB_PAGES - AGX_TVB_BLOCK_LIST, AGX_TVB_PAGE_LIST,
				    agx_rdr_view_prot[view]);
		if (ret)
			return ret;
	}
	dev_info(adev->dev, "render views: Work alias %s, tiler page list %s\n", render_alias,
		 render_pages);
	ops->buffer_descriptor(adev->slot_table + AGX_RDR_SLOT * 16, AGX_TVB_PAGE_ALIAS,
			       AGX_TVB_NR_PAGES);
	return 0;
}

static int agx_rdr_work(struct agx_device *adev, struct agx_rdr *r)
{
	int view = agx_rdr_view(adev, "render_alias", render_alias);
	u64 pa;
	int ret, i;

	if (view < 0)
		return view;

	ret = agx_alloc_at(adev, &adev->fw_space, AGX_RDR_WORK, AGX_RW_PRIVATE,
			   AGX_PROT_FW_PRIV_RW, &r->work, &pa) ?:
	      agx_alloc_at(adev, &adev->fw_space, AGX_RDR_WORK + AGX_RW_PRIVATE, AGX_RW_SHARED,
			   AGX_PROT_FW_SHARED_RW, &r->shared, NULL);
	if (ret)
		return ret;
	for (i = 0; i < 2; i++) {
		u64 alias = AGX_RDR_ALIAS + i * AGX_UAT_PAGE;
		u64 page = pa + i * AGX_RW_FRAGMENT_PAGE;

		ret = agx_space_map(&adev->ctx_low, alias, page, AGX_UAT_PAGE,
				    AGX_PROT_GPU_SHARED_RW);
		if (!ret && view != AGX_RDR_VIEW_NONE)
			ret = agx_space_map(&adev->ctx1_low, alias, page, AGX_UAT_PAGE,
					    agx_rdr_view_prot[view]);
		if (ret)
			return ret;
	}
	return 0;
}

static int agx_rdr_setup(struct agx_device *adev)
{
	struct agx_rdr *r;
	int ret;

	r = devm_kzalloc(adev->dev, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	ret = agx_lane_setup(adev, &r->ta, AGX_RDR_UUID_TA, AGX_LANE_EVENT_TA(0), false, NULL,
			     AGX_RDR_TA_STAMP - AGX_STAMP_STEP) ?:
	      agx_lane_setup(adev, &r->fragment, AGX_RDR_UUID_FRAGMENT,
			     AGX_LANE_EVENT_FRAGMENT(0), false, &r->ta,
			     AGX_RDR_FRAGMENT_STAMP - AGX_STAMP_STEP) ?:
	      agx_rdr_work(adev, r) ?:
	      agx_rdr_pool(adev, r) ?:
	      agx_rdr_tvb(adev, r) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_RDR_PRIVATE, AGX_RDR_SCRATCH_SIZE,
			   AGX_PROT_GPU_SHARED_RW, &r->scratch, NULL);
	if (ret)
		return ret;
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	__tlbi(aside1os, AGX_ASID(AGX_RDR_CONTEXT));
	dsb(sy);
	isb();
	adev->rdr = r;
	return 0;
}

static int agx_render_job(struct agx_render *j, const struct drm_asahi_cmd_render *c, u64 base,
			  size_t space, u32 scene, u32 slot, u64 *meta_out)
{
	u32 uw = c->utile_width_px, uh = c->utile_height_px, samples = c->samples;
	u32 layers = c->layers;
	u64 tx, ty, mx, my, ux, uy, tilemap, tpc, meta;

	if (c->flags & ~AGX_RDR_FLAGS || c->vertex_helper.binary || c->vertex_helper.cfg ||
	    c->vertex_helper.data || c->fragment_helper.binary || c->fragment_helper.cfg ||
	    c->fragment_helper.data)
		return -EOPNOTSUPP;
	if (!c->width_px || !c->height_px || !layers || layers > 2048)
		return -EINVAL;
	if (!(uw == 32 && (uh == 32 || uh == 16)) && !(uw == 16 && uh == 16))
		return -EINVAL;
	if (samples != 1 && samples != 2 && samples != 4)
		return -EINVAL;

	tx = DIV_ROUND_UP(c->width_px, 32);
	ty = DIV_ROUND_UP(c->height_px, 32);
	mx = ALIGN(DIV_ROUND_UP(tx, 4), 4);
	my = ALIGN(DIV_ROUND_UP(ty, 4), 4);
	ux = 32 / uw;
	uy = 32 / uh;
	tilemap = ALIGN(DIV_ROUND_UP(5 * mx * my * ux * uy, 4) * 64 * layers, AGX_UAT_PAGE);
	tpc = ALIGN(2 * mx * my * ux * uy * 64 * layers, AGX_UAT_PAGE);
	if (tilemap + tpc + AGX_META_PAGES * AGX_UAT_PAGE > space)
		return -E2BIG;
	meta = base + tilemap + tpc;
	*meta_out = meta;

	memset(j, 0, sizeof(*j));
	j->context_base = AGX_CONTEXT_BASE;
	j->encoder = c->vdm_ctrl_stream_base;
	j->tilemap = base;
	j->tpc = base + tilemap;
	j->layermeta = meta;
	j->heapmeta = meta + (layers > 1 ? AGX_META_LAYERED : 0);
	j->deflake[0] = meta + AGX_META_DEFLAKE1;
	j->deflake[1] = meta + AGX_META_DEFLAKE2;
	j->deflake[2] = meta + AGX_META_DEFLAKE3;
	j->ta_status = meta + AGX_META_TA_STATUS;
	j->fragment_status = meta + AGX_META_FRAGMENT_STATUS;
	j->aux_fb = meta + AGX_META_AUX;

	j->width = c->width_px;
	j->height = c->height_px;
	j->layers = layers;
	j->samples = samples;
	j->utile_width = uw;
	j->utile_height = uh;
	j->tib_blocks = DIV_ROUND_UP(c->sample_size_B * uw * uh * samples, 2048);
	j->scene = scene;
	j->utile_config = (uw / 16) << 12 | (uh / 16) << 14 | (samples == 1 ? 0 : samples == 2 ? 1 : 2);
	j->process_empty_tiles = c->flags & DRM_ASAHI_RENDER_PROCESS_EMPTY_TILES;
	j->tile_config = 0x280 | (layers > 1) | (j->process_empty_tiles ? 0x10000 : 0);
	j->multisample_control = c->ppp_multisamplectl;
	j->ppp_control = c->ppp_ctrl;
	j->completion_control = AGX_RDR_COMPLETION;
	j->cycle = AGX_TVB_CYCLE - AGX_CONTEXT_BASE + (u64)scene * AGX_SCENE_CYCLE_STRIDE;

	j->sampler_array = c->sampler_heap;
	j->nr_samplers = c->sampler_count;
	j->sample_size = c->sample_size_B;
	j->load_pipeline = c->bg.usc ? AGX_RDR_USC_BASE + c->bg.usc : 0;
	j->load_pipeline_bind = c->bg.usc ? AGX_RDR_BIND | c->bg.rsrc_spec : 0;
	j->partial_load_pipeline = c->partial_bg.usc ? AGX_RDR_USC_BASE + c->partial_bg.usc : 0;
	j->partial_load_pipeline_bind = c->partial_bg.usc ? AGX_RDR_BIND | c->partial_bg.rsrc_spec : 0;
	j->store_pipeline = c->eot.usc ? AGX_RDR_USC_BASE + c->eot.usc : 0;
	j->store_pipeline_bind = c->eot.rsrc_spec;
	j->partial_store_pipeline = c->partial_eot.usc ? AGX_RDR_USC_BASE + c->partial_eot.usc : 0;
	j->partial_store_pipeline_bind = c->partial_eot.rsrc_spec;

	j->merge_upper_x = c->isp_merge_upper_x;
	j->merge_upper_y = c->isp_merge_upper_y;
	j->scissor_array = c->isp_scissor_base;
	j->depth_bias_array = c->isp_dbias_base;
	j->occlusion_query_base = c->isp_oclqry_base;
	j->aux_fb_flags = AGX_RDR_AUX_FLAGS | (c->flags & DRM_ASAHI_RENDER_DBIAS_IS_INT);
	j->aux_fb_pages = AGX_RDR_AUX_PAGES;

	j->depth_flags = c->zls_ctrl;
	j->depth_dimensions = c->isp_zls_pixels;
	j->depth_clear = c->isp_bgobjdepth;
	j->depth_buffer = c->depth.base;
	j->depth_stride = c->depth.stride;
	j->depth_aux_buffer = c->depth.comp_base;
	j->depth_aux_stride = c->depth.comp_stride;
	j->stencil_clear = c->isp_bgobjvals;
	j->stencil_buffer = c->stencil.base;
	j->stencil_stride = c->stencil.stride;
	j->stencil_aux_buffer = c->stencil.comp_base;
	j->stencil_aux_stride = c->stencil.comp_stride;

	j->ta_admission = slot;
	j->ta_gate = AGX_RDR_TA_GATE;
	j->ta_identity = AGX_RDR_TA_IDENTITY;
	j->ta_work_stamp = AGX_RDR_TA_WORK_STAMP;
	j->fragment_admission = slot;
	j->fragment_gate = AGX_RDR_FRAGMENT_GATE;
	j->fragment_identity = AGX_RDR_FRAGMENT_IDENTITY;
	j->fragment_work_stamp = AGX_RDR_FRAGMENT_WORK_STAMP;
	j->request_growth = true;
	return 0;
}

static void agx_rdr_hw(struct agx_device *adev, struct agx_rdr *r, const struct agx_render *j,
		       u32 n, struct agx_render_hw *hw)
{
	const struct agx_fw_sizes *sz = adev->fw->sizes;
	u64 w = AGX_RDR_WORK, shared = AGX_RDR_WORK + AGX_RW_PRIVATE;

	*hw = (struct agx_render_hw) {
		.ta = {
			.work = w + AGX_RW_TA,
			.microsequence = w + AGX_RW_TA_MSQ,
			.register_alias = AGX_RDR_ALIAS + ((AGX_RW_TA + sz->ta_regs) & (AGX_UAT_PAGE - 1)),
			.queue = r->ta.queue_va,
			.stats = r->ta.stats_va,
			.driver_stamp = shared + AGX_RS_TA_STAMP,
			.fw_stamp = r->ta.pointers_va + AGX_LANE_STAMP,
			.status_page = j->ta_status & ~(u64)(AGX_UAT_PAGE - 1),
			.shared_tail = shared + AGX_RS_TA_TAIL,
			.counter = 2 * n + 1,
			.stamp = AGX_RDR_TA_STAMP + n * AGX_STAMP_STEP,
			.event = r->ta.event,
			.uuid = AGX_RDR_UUID_TA,
		},
		.fragment = {
			.work = w + AGX_RW_FRAGMENT,
			.microsequence = w + AGX_RW_FRAGMENT_MSQ,
			.register_alias = AGX_RDR_ALIAS + AGX_UAT_PAGE +
					  ((AGX_RW_FRAGMENT + sz->fragment_regs) & (AGX_UAT_PAGE - 1)),
			.queue = r->fragment.queue_va,
			.stats = r->fragment.stats_va,
			.driver_stamp = shared + AGX_RS_FRAGMENT_STAMP,
			.fw_stamp = r->fragment.pointers_va + AGX_LANE_STAMP,
			.status_page = j->fragment_status & ~(u64)(AGX_UAT_PAGE - 1),
			.shared_tail = shared + AGX_RS_FRAGMENT_TAIL,
			.counter = 2 * n,
			.stamp = AGX_RDR_FRAGMENT_STAMP + n * AGX_STAMP_STEP,
			.event = r->fragment.event,
			.uuid = AGX_RDR_UUID_FRAGMENT,
		},
		.notifier = w + AGX_RW_NOTIFIER,
		.time_end = r->fragment.pointers_va + AGX_RDR_FRAGMENT_END,
		.pool = r->tvb.manager,
		.scene = r->tvb.scenes + (u64)j->scene * AGX_TVB_SCENE_RECORD,
		.empty = AGX_RDR_EMPTY,
		.support = r->support_va,
		.pool_slot = AGX_RDR_SLOT,
		.context = AGX_RDR_CONTEXT,
	};
}

static int agx_rdr_publish(struct agx_device *adev, struct agx_rdr *r, const struct agx_render *j,
			   struct agx_rdr_ticket *t)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_render_hw hw;
	u32 n = r->published, entries[2][2], count[2] = {}, s, k;
	u64 shared_va = AGX_RDR_WORK + AGX_RW_PRIVATE;
	int ret;

	agx_rdr_hw(adev, r, j, n, &hw);
	ret = ops->render_check(j, &hw);
	if (ret)
		return ret;
	for (s = 0; s < 2; s++) {
		u32 tail = AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(AGX_LANE_PRIORITY, agx_rdr_stages[s]);

		if (readl(adev->sgx + tail) != r->epochs[s]) {
			dev_err(adev->dev, "render channel %u tail is %u, not %u\n",
				agx_rdr_channel(s), readl(adev->sgx + tail), r->epochs[s]);
			return -EBUSY;
		}
	}

	ops->ta_work(r->work + AGX_RW_TA, j, &hw);
	ops->fragment_work(r->work + AGX_RW_FRAGMENT, j, &hw);
	ops->ta_microsequence(r->work + AGX_RW_TA_MSQ, &hw);
	ops->fragment_microsequence(r->work + AGX_RW_FRAGMENT_MSQ, &hw);
	if (!r->initialized) {
		ops->ta_prelude(r->work + AGX_RW_TA_PRELUDE, &hw, AGX_TVB_BLOCKS);
		entries[0][count[0]++] = AGX_RW_TA_PRELUDE;
	}
	entries[0][count[0]++] = AGX_RW_TA;
	ops->fragment_prelude(r->work + AGX_RW_FRAGMENT_PRELUDE, &hw);
	entries[1][count[1]++] = AGX_RW_FRAGMENT_PRELUDE;
	entries[1][count[1]++] = AGX_RW_FRAGMENT;

	if (n)
		ops->notifier_rearm(r->work + AGX_RW_NOTIFIER, shared_va + AGX_RS_COUNT,
				    hw.fragment.stamp, 0, hw.context);
	else
		ops->notifier(r->work + AGX_RW_NOTIFIER, shared_va + AGX_RS_COUNT,
			      hw.fragment.stamp, 0, hw.context);
	agx_wr32(r->shared + AGX_RS_COUNT, 2);
	agx_wr32(r->shared + AGX_RS_TA_STAMP, hw.ta.stamp - AGX_STAMP_STEP);
	agx_wr32(r->shared + AGX_RS_FRAGMENT_STAMP, hw.fragment.stamp - AGX_STAMP_STEP);
	r->submitted += 2;
	agx_wr32(r->support_shared, r->submitted);
	agx_wr32(r->counter, ++r->counted);

	for (s = 0; s < 2; s++) {
		struct agx_lane *l = agx_rdr_lane(r, s);

		for (k = 0; k < count[s]; k++) {
			agx_wr64(l->ring + r->heads[s] * sizeof(u64), AGX_RDR_WORK + entries[s][k]);
			r->heads[s] = (r->heads[s] + 1) % AGX_LANE_RING_ENTRIES;
		}
		t->heads[s] = r->heads[s];
		t->epochs[s] = (r->epochs[s] + 1) % AGX_CHANNEL_ENTRIES;
	}
	t->stamps[0] = hw.ta.stamp;
	t->stamps[1] = hw.fragment.stamp;

	for (s = 2; s-- > 0;) {
		struct agx_lane *l = agx_rdr_lane(r, s);
		struct agx_channel_kick kick = {
			.queue = l->queue_va,
			.tag = n + 1,
			.head = t->heads[s],
			.event = l->event,
			.stage = agx_rdr_stages[s],
			.first = !n,
		};

		ops->queue_write(l->pointers, t->heads[s]);
		ops->channel_msg(adev->work_ring[agx_rdr_channel(s)] +
				 r->epochs[s] * adev->fw->sizes->channel_msg, &kick);
	}
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	__tlbi(aside1os, AGX_ASID(AGX_RDR_CONTEXT));
	dsb(sy);
	isb();
	for (s = 2; s-- > 0;) {
		writel(t->epochs[s], adev->sgx + AGX_CURSOR_TAIL_MMIO +
		       agx_cursor_tail(AGX_LANE_PRIORITY, agx_rdr_stages[s]));
		r->epochs[s] = t->epochs[s];
	}
	dsb(sy);
	r->published++;
	r->initialized = true;
	return apple_rtkit_send_message(adev->rtk, AGX_EP_DOORBELL,
					ops->work_kick(AGX_LANE_PRIORITY, AGX_STAGE_TA), NULL, false);
}

static bool agx_rdr_released(struct agx_device *adev, struct agx_rdr *r,
			     const struct agx_rdr_ticket *t, struct agx_rdr_state *st)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	static const u32 stamp_at[2] = { AGX_RS_TA_STAMP, AGX_RS_FRAGMENT_STAMP };
	bool done = true;
	int s;

	st->pending = ops->notifier_pending(r->work + AGX_RW_NOTIFIER);
	done &= !st->pending;
	for (s = 0; s < 2; s++) {
		struct agx_lane *l = agx_rdr_lane(r, s);
		u32 cursor = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY,
								    agx_rdr_stages[s]);

		st->fw_stamps[s] = agx_rd32(l->pointers + AGX_LANE_STAMP);
		st->driver_stamps[s] = agx_rd32(r->shared + stamp_at[s]);
		st->done[s] = ops->queue_done(l->pointers);
		st->read[s] = ops->queue_read(l->pointers);
		st->channel_read[s] = readl(adev->sgx + cursor);
		st->channel_done[s] = readl(adev->sgx + cursor + 8);
		done &= agx_stamp_reached(st->fw_stamps[s], t->stamps[s]) &&
			agx_stamp_reached(st->driver_stamps[s], t->stamps[s]) &&
			agx_reached(st->done[s], t->heads[s], AGX_LANE_RING_ENTRIES) &&
			agx_reached(st->read[s], t->heads[s], AGX_LANE_RING_ENTRIES) &&
			agx_reached(st->channel_read[s], t->epochs[s], AGX_CHANNEL_ENTRIES) &&
			agx_reached(st->channel_done[s], t->epochs[s], AGX_CHANNEL_ENTRIES);
	}
	return done;
}

static void agx_rdr_events(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	const void *state = adev->rx_state[AGX_RX_EVENT];
	u32 size = adev->fw->sizes->event_msg;
	u32 read = ops->rx_read(state), write = ops->rx_write(state), shown = 0;

	dev_info(adev->dev, "event ring read %u write %u\n", read, write);
	while (read != write && read < AGX_EVENT_ENTRIES && shown++ < AGX_RDR_SHOWN) {
		const void *event = adev->event_ring + read * size;

		dev_info(adev->dev, "event %u: kind %u\n", read, ops->event_kind(event));
		print_hex_dump(KERN_INFO, "agx event: ", DUMP_PREFIX_OFFSET, 16, 4, event, size, false);
		read = (read + 1) % AGX_EVENT_ENTRIES;
	}
}

static void agx_rdr_report(struct agx_device *adev, struct agx_rdr *r, const struct agx_render *j,
			   const struct agx_rdr_state *st, const char *what)
{
	static const char * const names[2] = { "TA", "fragment" };
	int s;

	for (s = 0; s < 2; s++)
		dev_info(adev->dev,
			 "render %s %s: stamps fw %#x driver %#x, queue done %u read %u, channel %u/%u\n",
			 names[s], what, st->fw_stamps[s], st->driver_stamps[s], st->done[s],
			 st->read[s], st->channel_read[s], st->channel_done[s]);
	dev_info(adev->dev, "render notifier pending %u, TVB counter %u, support count %u\n",
		 st->pending, agx_rd32(r->counter), agx_rd32(r->support_shared));
	if (strcmp(what, "released")) {
		u64 meta = j->layermeta - AGX_RDR_PRIVATE;

		print_hex_dump(KERN_INFO, "agx notifier: ", DUMP_PREFIX_OFFSET, 16, 4,
			       r->work + AGX_RW_NOTIFIER, 0xa0, false);
		print_hex_dump(KERN_INFO, "agx ta status: ", DUMP_PREFIX_OFFSET, 16, 4,
			       r->scratch + meta + AGX_META_TA_STATUS - 0x40, 0x80, false);
		print_hex_dump(KERN_INFO, "agx fragment status: ", DUMP_PREFIX_OFFSET, 16, 4,
			       r->scratch + meta + AGX_META_FRAGMENT_STATUS - 0x40, 0x80, false);
		print_hex_dump(KERN_INFO, "agx shared: ", DUMP_PREFIX_OFFSET, 16, 4,
			       r->shared + AGX_RS_TA_STAMP, 0x90, false);
		agx_rdr_events(adev);
	}
}

static int agx_rdr_run(struct agx_device *adev, struct agx_rdr *r, const struct agx_render *j)
{
	struct agx_rdr_ticket t;
	struct agx_rdr_state st;
	ktime_t start = ktime_get();
	int ret;

	ret = agx_rdr_publish(adev, r, j, &t);
	if (ret)
		return ret;
	while (!agx_rdr_released(adev, r, &t, &st)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_RDR_TIMEOUT_MS) {
			agx_rdr_report(adev, r, j, &st, "stalled");
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	agx_rdr_report(adev, r, j, &st, "released");
	dev_info(adev->dev, "firmware retired render %u in %lld ms\n", r->published - 1,
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

static int agx_render_check(struct agx_device *adev, const struct agx_render_head *h,
			    const u8 *classes, const __le32 *target, unsigned int run)
{
	u32 words = le64_to_cpu(h->target_size) / sizeof(u32);
	u32 want[3] = { 0, le32_to_cpu(h->clear), le32_to_cpu(h->color) };
	unsigned int i, bad = 0, guard = 0, counted[3] = {};

	for (i = 0; i < words; i++) {
		u32 c = classes[i / 4] >> (2 * (i % 4)) & 3, got = le32_to_cpu(READ_ONCE(target[i]));

		if (c > 2)
			return -EINVAL;
		guard += got == AGX_RDR_GUARD;
		counted[c]++;
		if (c && got != want[c] && bad++ < AGX_RDR_SHOWN)
			dev_err(adev->dev, "render %u: word %u is %#010x, not %#010x\n", run, i, got,
				want[c]);
	}
	if (bad) {
		dev_err(adev->dev, "render %u: %u of %u checked words wrong, %u never written\n",
			run, bad, counted[1] + counted[2], guard);
		return -EPROTO;
	}
	dev_info(adev->dev, "render %u: all %u triangle and %u clear words right (%u at edges not checked)\n",
		 run, counted[2], counted[1], counted[0]);
	return 0;
}

int agx_render(struct agx_device *adev)
{
	const struct agx_render_head *h;
	const struct firmware *fw;
	struct agx_payload p = {};
	struct agx_render job;
	u64 target_size, meta;
	__le32 *target;
	unsigned int run, i;
	int ret;

	ret = request_firmware(&fw, AGX_RENDER_FW, adev->dev);
	if (ret)
		return ret;
	h = (const void *)fw->data;
	ret = -EINVAL;
	if (fw->size < sizeof(*h))
		goto out;
	target_size = le64_to_cpu(h->target_size);
	if (!target_size || target_size % AGX_UAT_PAGE || target_size > SZ_16M)
		goto out;
	ret = agx_payload_load(adev, fw, AGX_RENDER_MAGIC, sizeof(*h) + target_size / 16, &p) ?:
	      agx_payload_map(adev, &p, AGX_RDR_CONTEXT);
	if (ret)
		goto out;
	target = agx_payload_cpu(&p, le64_to_cpu(h->target), target_size);
	if (!target) {
		ret = -EINVAL;
		goto out;
	}
	if (!adev->rdr) {
		ret = agx_rdr_setup(adev);
		if (ret)
			goto out;
	}
	for (run = 0; run < AGX_RDR_RUNS; run++) {
		struct agx_rdr *r = adev->rdr;

		ret = agx_render_job(&job, &h->cmd, AGX_RDR_PRIVATE, AGX_RDR_SCRATCH_SIZE,
				     r->published % AGX_NR_SCENES, AGX_RDR_SLOT, &meta);
		if (ret)
			goto out;
		memset(r->scratch, 0, AGX_RDR_SCRATCH_SIZE);
		agx_wr64(r->scratch + (meta - AGX_RDR_PRIVATE) + AGX_META_AUX + AGX_RDR_AUX_INIT_AT,
			 AGX_RDR_AUX_INIT);
		for (i = 0; i < target_size / sizeof(u32); i++)
			target[i] = cpu_to_le32(AGX_RDR_GUARD);
		ret = agx_rdr_run(adev, r, &job) ?:
		      agx_render_check(adev, h, (const u8 *)(h + 1), target, run);
		if (ret)
			goto out;
	}
	agx_payload_free(adev, &p, AGX_RDR_CONTEXT);
out:
	release_firmware(fw);
	return ret;
}
