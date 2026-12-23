// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/string.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_payload.h"
#include "agx_render.h"
#include "agx_uapi.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_RDR_CONTEXT		1
#define AGX_FW_SUBPIPES		0xc1dc8
#define AGX_FW_NR_SUBPIPES	16
#define AGX_FW_RECORDS		0xc1e90
#define AGX_FW_RECORD		56
#define AGX_FW_RECORD_LANE	24
#define AGX_RDR_UUID_TA		3
#define AGX_RDR_UUID_FRAGMENT	4
#define AGX_RDR_POOL_ID		AGX_LAST_POOL_ID
#define AGX_RDR_PRIVATE		(AGX_CONTEXT_BASE + 0xc0000000ULL)
#define AGX_RDR_WORK		(AGX_H + 0x210000000ULL)
#define AGX_RDR_WORK_STRIDE	0x1c000
#define AGX_RDR_ALIAS		0x7210000000ULL
#define AGX_RDR_ALIAS_STRIDE	0x8000

static_assert(AGX_CLIENT_BASE + AGX_CLIENT_SLOTS * AGX_CLIENT_STRIDE <= AGX_RDR_ALIAS);
static_assert(AGX_RP_NR_LANES * AGX_QUEUE_WORKS >= AGX_CLIENT_SLOTS);
#define AGX_RDR_TVB		(AGX_H + 0x220000000ULL)
#define AGX_RDR_WORKS_MAX	((AGX_RDR_TVB - AGX_RDR_WORK) / AGX_RDR_WORK_STRIDE)
#define AGX_RDR_TVB_STRIDE	0x40000
#define AGX_RDR_SUPPORT		(AGX_H + 0x230000000ULL)
#define AGX_RDR_SUPPORT_SHARED	(AGX_H + 0x231000000ULL)
#define AGX_RDR_SLOT(id)	((id) + 4)

#define AGX_RP_EXTRA		0x0ULL
#define AGX_RP_DIRECTORY	0x35d8000ULL
#define AGX_RP_TABLE		(AGX_RP_DIRECTORY + 0x408000ULL)
#define AGX_RP_BUFFERS		(AGX_RP_TABLE + 0x18000ULL)
#define AGX_RP_LANES		0x8000000ULL
#define AGX_RDR_MIN_BUFFERS	8U
#define AGX_RDR_NR_BUFFERS	12
#define AGX_RDR_MAX_BUFFERS	34U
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
#define AGX_CONTROL_MSG_MAX	0x40
#define AGX_RDR_TA_RECORD	4
#define AGX_RDR_FRAGMENT_RECORD	8
#define AGX_RDR_FLAGS		(DRM_ASAHI_RENDER_PROCESS_EMPTY_TILES | DRM_ASAHI_RENDER_DBIAS_IS_INT | \
				 DRM_ASAHI_RENDER_VDM_BARRIER_FRAGMENT)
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
#define AGX_RDR_MAX_TIB_BLOCKS	128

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
#define AGX_RS_TIMES		0x8100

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
#define AGX_META_SIZE		(AGX_META_PAGES * SZ_16K)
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

static char *render_pages = "rw";
module_param(render_pages, charp, 0444);
MODULE_PARM_DESC(render_pages, "client view of the firmware's tiler page list: rw (default; the tiler writes it through the client context), ro, none");

static bool tvb_discard = true;
module_param(tvb_discard, bool, 0444);
MODULE_PARM_DESC(tvb_discard, "give the tiler a mapped discard page (header + 0x84 as a full address; Gravity wrote only its low word)");

static unsigned int render_buffers = AGX_RDR_NR_BUFFERS;
module_param(render_buffers, uint, 0644);
MODULE_PARM_DESC(render_buffers, "2 MiB buffers of shader private memory per new GPU context (8 to 34, default 12); with too few, waiting vertex threads leave none to the fragment stage; shaders with large scratch gain from more");

static unsigned int tvb_desc;
module_param(tvb_desc, uint, 0444);
MODULE_PARM_DESC(tvb_desc, "parameter-buffer descriptor ring state: 0 Gravity's (invalid, empty), 1 valid, 2 valid and full, 3 full");

static unsigned int tvb_blocks = AGX_TVB_BLOCKS;
module_param(tvb_blocks, uint, 0444);
MODULE_PARM_DESC(tvb_blocks, "initial tiler blocks of 128 KiB per GPU context (11 to 352, default 11)");

static unsigned int tvb_max_blocks = AGX_TVB_BUDGET;
module_param(tvb_max_blocks, uint, 0444);
MODULE_PARM_DESC(tvb_max_blocks, "tiler blocks of 128 KiB a GPU context may grow to on the firmware's request (default 2193, the firmware's budget; at most 6579)");

static bool render_records = true;
module_param(render_records, bool, 0444);
MODULE_PARM_DESC(render_records, "TA and 3D microsequences point at the firmware's own subpipe records (main + 0x254 + 4 and main + 0x25c + 8, as Gravity), which its tiler-overflow handling reads (default on); off: a private page per lane");

static unsigned int tvb_shrink_ms = 5000;
module_param(tvb_shrink_ms, uint, 0644);
MODULE_PARM_DESC(tvb_shrink_ms, "return a GPU context's grown tiler blocks after it has been idle this long (default 5000; 0 never)");

static unsigned int tvb_growth = 9;
module_param(tvb_growth, uint, 0644);
MODULE_PARM_DESC(tvb_growth, "factor a tiler pool grows by on each firmware request, and how far ahead its reserve is kept (2 to 16, default 9)");

static u32 agx_tvb_growth(void)
{
	return clamp(READ_ONCE(tvb_growth), 2U, 16U);
}

static u32 agx_tvb_target(u32 blocks, u32 max)
{
	u32 n = blocks * agx_tvb_growth();

	return n >= max || n * agx_tvb_growth() >= max ? max : n;
}

static bool sync_grow;
module_param(sync_grow, bool, 0444);
MODULE_PARM_DESC(sync_grow, "experiment: set the fragment Work's synchronous-growth flag (+0xb80), which the firmware reads when the 3D stage of a render that overflowed the tiler pool finishes");

static const u64 agx_rdr_view_prot[] = {
	[AGX_RDR_VIEW_RW] = AGX_PROT_GPU_SHARED_RW,
	[AGX_RDR_VIEW_RO] = AGX_PROT_GPU_SHARED_RO,
};

struct agx_rfw {
	void *low;
	void *counter;
	void *high;
	void *support;
	void *support_shared;
	struct agx_backing *high_backing;
	struct agx_rctx *rctx;
};

struct agx_rdr {
	struct agx_rctx rctx;
	struct agx_rlanes lanes;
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

static int agx_rdr_view(struct agx_device *adev, const char *name, const char *value)
{
	int view = sysfs_match_string(agx_rdr_view_names, value);

	if (view < 0)
		dev_err(adev->dev, "unknown %s view %s\n", name, value);
	return view;
}

static void agx_rdr_flush(u32 context)
{
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	__tlbi(aside1os, AGX_ASID(context));
	dsb(sy);
	isb();
}

static struct agx_lane *agx_rdr_lane(const struct agx_rlanes *l, int stage)
{
	return stage ? (struct agx_lane *)&l->fragment : (struct agx_lane *)&l->ta;
}

static u32 agx_rdr_channel(int stage)
{
	return AGX_LANE_PRIORITY * AGX_NR_STAGES + agx_rdr_stages[stage];
}

static u64 agx_rdr_operand(u64 buffers, unsigned int i)
{
	return buffers + (u64)(i / AGX_RDR_BUFFER_PAGES) * AGX_RDR_BUFFER_STRIDE +
	       (u64)(i % AGX_RDR_BUFFER_PAGES) * AGX_RDR_OPERAND_PAGE;
}

static int agx_rfw_part(struct agx_device *adev, u64 va, size_t size, u64 prot, void **cpu,
			struct agx_backing **b)
{
	return *cpu ? 0 : agx_alloc_backing_at(adev, &adev->fw_space, va, size, prot, cpu, b);
}

static int agx_rfw_get(struct agx_device *adev, u32 id, struct agx_rfw **out)
{
	u64 tvb = AGX_RDR_TVB + (u64)id * AGX_RDR_TVB_STRIDE;
	struct agx_rfw *f;

	if (id >= ARRAY_SIZE(adev->rfw))
		return -EINVAL;
	f = adev->rfw[id];
	if (!f) {
		f = devm_kzalloc(adev->dev, sizeof(*f), GFP_KERNEL);
		if (!f)
			return -ENOMEM;
		adev->rfw[id] = f;
	}
	*out = f;
	return agx_rfw_part(adev, tvb, AGX_TVB_LOW, AGX_PROT_FW_PRIV_RW, &f->low, NULL) ?:
	       agx_rfw_part(adev, tvb + AGX_TVB_COUNTER, AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RW,
			    &f->counter, NULL) ?:
	       agx_rfw_part(adev, tvb + AGX_TVB_BLOCK_LIST, AGX_TVB_HIGH, AGX_PROT_FW_PRIV_RW,
			    &f->high, &f->high_backing) ?:
	       agx_rfw_part(adev, AGX_RDR_SUPPORT + (u64)id * AGX_UAT_PAGE, AGX_UAT_PAGE,
			    AGX_PROT_FW_PRIV_RW, &f->support, NULL) ?:
	       agx_rfw_part(adev, AGX_RDR_SUPPORT_SHARED + (u64)id * AGX_UAT_PAGE, AGX_UAT_PAGE,
			    AGX_PROT_FW_SHARED_RW, &f->support_shared, NULL);
}

static void agx_rctx_support(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f)
{
	u32 pages = c->buffers * AGX_RDR_BUFFER_PAGES;
	struct agx_compute_pool p = {
		.directory = c->private + AGX_RP_DIRECTORY,
		.table = c->private + AGX_RP_TABLE,
		.entries = ALIGN(2 * pages, AGX_UAT_PAGE / sizeof(u64)),
		.pages = pages,
		.id = c->id,
		.buffers = c->buffers,
		.shared_state = AGX_RDR_SUPPORT_SHARED + (u64)c->id * AGX_UAT_PAGE,
	};

	memset(f->support, 0, AGX_UAT_PAGE);
	memset(f->support_shared, 0, AGX_UAT_PAGE);
	adev->fw->ops->compute_support(f->support, &p);
}

static int agx_rctx_pool(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f)
{
	u32 pages = c->buffers * AGX_RDR_BUFFER_PAGES;
	u32 entries = ALIGN(2 * pages, AGX_UAT_PAGE / sizeof(u64));
	u64 directory = c->private + AGX_RP_DIRECTORY, table = c->private + AGX_RP_TABLE;
	u64 buffers = c->private + AGX_RP_BUFFERS;
	__le64 *dir;
	void *tab;
	unsigned int i;
	int ret;

	ret = c->alloc(c->alloc_ctx, directory, entries * sizeof(u64), AGX_PROT_GPU_SHARED_RW,
		       (void **)&dir) ?:
	      c->alloc(c->alloc_ctx, table, AGX_RDR_TABLE_SIZE, AGX_PROT_GPU_SHARED_RW, &tab);
	if (ret)
		return ret;
	for (i = 0; i < c->buffers; i++) {
		u64 buffer = buffers + (u64)i * AGX_RDR_BUFFER_STRIDE;

		ret = c->alloc(c->alloc_ctx, buffer, AGX_RDR_BUFFER_PAGES * AGX_RDR_OPERAND_PAGE,
			       AGX_PROT_GPU_SHARED_RW, NULL);
		if (ret)
			return ret;
		agx_wr64(tab + i * AGX_RDR_TABLE_STRIDE, buffer | AGX_RDR_TABLE_VALID);
	}
	for (i = 0; i < pages; i++)
		dir[i] = cpu_to_le64(agx_rdr_operand(buffers, i));
	agx_rctx_support(adev, c, f);
	return 0;
}

static u64 agx_rctx_block_va(const struct agx_rctx *c, unsigned int i)
{
	if (i < AGX_TVB_BLOCKS)
		return AGX_TVB_BLOCK_BASE + (u64)i * AGX_TVB_BLOCK_STRIDE;
	if (i < AGX_TVB_LOW_BLOCKS)
		return c->private + AGX_RP_EXTRA + (u64)(i - AGX_TVB_BLOCKS) * AGX_TVB_BLOCK_STRIDE;
	return c->private + AGX_RENDER_PRIVATE_SIZE +
	       (u64)(i - AGX_TVB_LOW_BLOCKS) * AGX_TVB_BLOCK_STRIDE;
}

static void agx_rctx_tvb_state(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u64 tvb = AGX_RDR_TVB + (u64)c->id * AGX_RDR_TVB_STRIDE;
	struct agx_tvb_va *t = &c->tvb;
	u64 off;

	t->nr_blocks = c->blocks;
	for (off = 0; off < AGX_TVB_LOW; off += AGX_UAT_PAGE)
		ops->tvb_page(f->low + off, t, tvb + off);
	ops->tvb_page(f->counter, t, t->counter);
	for (off = 0; off < AGX_TVB_HIGH; off += AGX_UAT_PAGE)
		ops->tvb_page(f->high + off, t, t->blocks + off);
	ops->buffer_descriptor(adev->slot_table + t->slot * 16, AGX_TVB_PAGE_ALIAS,
			       c->blocks * AGX_TVB_BLOCK_PAGES, 0,
			       tvb_desc >= 2 ? c->blocks * AGX_TVB_BLOCK_PAGES : 0,
			       tvb_desc == 1 || tvb_desc == 2);
}

static int agx_rctx_tvb(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f, int view)
{
	u64 tvb = AGX_RDR_TVB + (u64)c->id * AGX_RDR_TVB_STRIDE;
	struct agx_tvb_va *t = &c->tvb;
	unsigned int i;
	int ret;

	*t = (struct agx_tvb_va) {
		.manager = tvb + AGX_TVB_MANAGER,
		.scenes = tvb + AGX_TVB_SCENES,
		.control = tvb + AGX_TVB_CONTROL,
		.scene_list = tvb + AGX_TVB_SCENE_LIST,
		.counter = tvb + AGX_TVB_COUNTER,
		.blocks = tvb + AGX_TVB_BLOCK_LIST,
		.pages = tvb + AGX_TVB_PAGES,
		.pool_slots = AGX_TVB_POOL_SLOTS,
		.discard = tvb_discard ? AGX_TVB_DISCARD : AGX_TVB_DISCARD - AGX_CONTEXT_BASE,
		.slot = AGX_RDR_SLOT(c->id),
		.nr_blocks = c->blocks,
		.extra_id = (c->private + AGX_RP_EXTRA - AGX_CONTEXT_BASE) / AGX_TVB_ID_UNIT,
	};
	ret = c->alloc(c->alloc_ctx, AGX_TVB_POOL_SLOTS, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW,
		       NULL) ?:
	      c->alloc(c->alloc_ctx, AGX_TVB_CYCLE, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW, NULL);
	if (!ret && tvb_discard)
		ret = c->alloc(c->alloc_ctx, AGX_TVB_DISCARD, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW,
			       NULL);
	if (ret)
		return ret;
	for (i = 0; i < c->blocks; i++) {
		ret = c->alloc(c->alloc_ctx, agx_rctx_block_va(c, i), AGX_TVB_BLOCK_SIZE,
			       AGX_PROT_GPU_SHARED_RW, NULL);
		if (ret)
			return ret;
	}
	if (view != AGX_RDR_VIEW_NONE) {
		ret = agx_backing_map(c->space, AGX_TVB_PAGE_ALIAS, f->high_backing,
				      AGX_TVB_PAGES - AGX_TVB_BLOCK_LIST, AGX_TVB_PAGE_LIST,
				      agx_rdr_view_prot[view]);
		if (ret)
			return ret;
	}
	agx_rctx_tvb_state(adev, c, f);
	return 0;
}

int agx_rctx_init(struct agx_device *adev, struct agx_rctx *c, struct agx_space *space,
		  agx_client_alloc alloc, void *ctx, u64 private, u64 end, u32 context, u32 id)
{
	int view = agx_rdr_view(adev, "render_pages", render_pages);
	struct agx_rfw *f;
	int ret;

	if (view < 0)
		return view;
	if (id < AGX_FIRST_POOL_ID || id > AGX_LAST_POOL_ID || private & (AGX_UAT_PAGE - 1) ||
	    private < AGX_CONTEXT_BASE || end < private + AGX_RENDER_PRIVATE_SIZE ||
	    end > AGX_CONTEXT_BASE + AGX_RENDER_SPAN)
		return -EINVAL;
	memset(c, 0, sizeof(*c));
	c->space = space;
	c->alloc = alloc;
	c->alloc_ctx = ctx;
	c->private = private;
	c->context = context;
	c->id = id;
	c->blocks = clamp_t(unsigned int, tvb_blocks, AGX_TVB_BLOCKS, AGX_TVB_LOW_BLOCKS);
	c->backed = c->blocks;
	c->initial_blocks = c->blocks;
	c->buffers = clamp(READ_ONCE(render_buffers), AGX_RDR_MIN_BUFFERS, AGX_RDR_MAX_BUFFERS);
	c->max_blocks = min3(tvb_max_blocks, (u32)AGX_TVB_FW_BLOCKS - 1,
			     (u32)(AGX_TVB_LOW_BLOCKS + (end - private - AGX_RENDER_PRIVATE_SIZE) /
						   AGX_TVB_BLOCK_STRIDE));
	c->max_blocks = max(c->max_blocks, c->blocks);
	mutex_lock(&adev->render_lock);
	ret = agx_rfw_get(adev, id, &f) ?:
	      agx_rctx_pool(adev, c, f) ?:
	      agx_rctx_tvb(adev, c, f, view);
	if (!ret)
		f->rctx = c;
	mutex_unlock(&adev->render_lock);
	if (!ret)
		agx_rdr_flush(context);
	return ret;
}

static void agx_rctx_restart(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f)
{
	c->submitted = 0;
	c->counted = 0;
	c->next_scene = 0;
	c->initialized = false;
	agx_rctx_support(adev, c, f);
	agx_rctx_tvb_state(adev, c, f);
	wmb();
}

void agx_render_reset(struct agx_device *adev)
{
	unsigned int i;

	mutex_lock(&adev->render_lock);
	for (i = 0; i < ARRAY_SIZE(adev->rfw); i++) {
		struct agx_rfw *f = adev->rfw[i];
		struct agx_rctx *c = f ? f->rctx : NULL;

		if (!c)
			continue;
		agx_rctx_restart(adev, c, f);
		agx_rdr_flush(c->context);
	}
	mutex_unlock(&adev->render_lock);
}

void agx_rctx_fini(struct agx_device *adev, struct agx_rctx *c)
{
	mutex_lock(&adev->render_lock);
	if (c->id < ARRAY_SIZE(adev->rfw) && adev->rfw[c->id] && adev->rfw[c->id]->rctx == c)
		adev->rfw[c->id]->rctx = NULL;
	memset(adev->slot_table + c->tvb.slot * 16, 0, 16);
	wmb();
	mutex_unlock(&adev->render_lock);
}

void agx_rctx_shrink(struct agx_device *adev, struct agx_rctx *c, atomic_t *busy,
		     unsigned long idle_since)
{
	u32 keep = c->initial_blocks, backed, n;
	struct agx_rfw *f;

	if (!tvb_shrink_ms || !c->free || READ_ONCE(c->backed) <= keep * agx_tvb_growth() ||
	    !time_after(jiffies, idle_since + msecs_to_jiffies(tvb_shrink_ms)))
		return;
	mutex_lock(&adev->render_lock);
	f = adev->rfw[c->id];
	if (atomic_read(busy) || !f || f->rctx != c) {
		mutex_unlock(&adev->render_lock);
		return;
	}
	backed = c->backed;
	c->blocks = keep;
	c->backed = keep;
	c->wanted = 0;
	agx_rctx_restart(adev, c, f);
	mutex_unlock(&adev->render_lock);
	for (n = keep; n < backed; n++)
		c->free(c->alloc_ctx, agx_rctx_block_va(c, n), AGX_TVB_BLOCK_SIZE);
	agx_rdr_flush(c->context);
	dev_dbg(adev->dev, "tiler pool %u: idle, %u -> %u blocks\n", c->id, backed, keep);
}

void agx_rctx_reserve(struct agx_device *adev, struct agx_rctx *c)
{
	u32 backed, want, n;

	mutex_lock(&adev->render_lock);
	backed = c->backed;
	want = min(max(c->blocks * agx_tvb_growth(), c->wanted), c->max_blocks);
	mutex_unlock(&adev->render_lock);
	for (n = backed; n < want; n++)
		if (c->alloc(c->alloc_ctx, agx_rctx_block_va(c, n), AGX_TVB_BLOCK_SIZE,
			     AGX_PROT_GPU_SHARED_RW, NULL))
			break;
	if (n == backed)
		return;
	agx_rdr_flush(c->context);
	mutex_lock(&adev->render_lock);
	c->backed = n;
	mutex_unlock(&adev->render_lock);
}

static u32 agx_rctx_grow(struct agx_device *adev, struct agx_rctx *c, struct agx_rfw *f)
{
	u32 old = c->blocks, n = min(agx_tvb_target(old, c->max_blocks), c->backed), i;

	if (agx_rd32(f->low + AGX_TVB_CONTROL) != old || agx_rd32(f->low + AGX_TVB_CONTROL + 4) != old) {
		dev_err(adev->dev, "tiler pool %u: block counts %u/%u, not %u\n", c->id,
			agx_rd32(f->low + AGX_TVB_CONTROL), agx_rd32(f->low + AGX_TVB_CONTROL + 4), old);
		return old;
	}
	if (n <= old)
		return old;
	for (i = old; i < n; i++)
		agx_wr64(f->high + i * sizeof(u64),
			 (agx_rctx_block_va(c, i) - AGX_CONTEXT_BASE) / AGX_TVB_ID_UNIT);
	wmb();
	agx_wr64(f->low + AGX_TVB_CONTROL, (u64)n << 32 | n);
	wmb();
	c->blocks = n;
	c->tvb.nr_blocks = n;
	return n;
}

int agx_render_grow(struct agx_device *adev, const struct agx_grow_req *r)
{
	u32 id = r->slot - AGX_RDR_SLOT(0), old = 0, now = 0, backed = 0, max = 0;
	u8 msg[AGX_CONTROL_MSG_MAX];
	struct agx_rctx *c = NULL;
	struct agx_rfw *f;
	bool matched;
	int ret;

	if (adev->fw->sizes->control_msg > sizeof(msg))
		return -EINVAL;
	mutex_lock(&adev->render_lock);
	f = id < ARRAY_SIZE(adev->rfw) ? adev->rfw[id] : NULL;
	c = f ? f->rctx : NULL;
	if (c && c->context == r->context && c->hold &&
	    c->backed < agx_tvb_target(c->blocks, c->max_blocks) && c->hold(c->alloc_ctx)) {
		void (*reserve_held)(void *ctx) = c->reserve_held;
		void *held = c->alloc_ctx;

		c->wanted = agx_tvb_target(c->blocks, c->max_blocks);
		mutex_unlock(&adev->render_lock);
		reserve_held(held);
		mutex_lock(&adev->render_lock);
		f = adev->rfw[id];
	}
	c = f ? f->rctx : NULL;
	matched = c && c->context == r->context;
	if (matched) {
		old = c->blocks;
		now = agx_rctx_grow(adev, c, f);
		backed = c->backed;
		max = c->max_blocks;
		if (c->reserve_wanted && backed < min_t(u32, now * agx_tvb_growth(), max))
			c->reserve_wanted(c->alloc_ctx);
	}
	adev->fw->ops->grow_reply(msg, r, now > old);
	ret = agx_control_post(adev, msg, NULL);
	mutex_unlock(&adev->render_lock);
	if (!matched)
		dev_warn(adev->dev, "tiler growth request for context %u slot %u matches no pool\n",
			 r->context, r->slot);
	else
		dev_info(adev->dev, "tiler pool %u: %u -> %u blocks of %u reserved, %u at most (request %u, subpipe %u)\n",
			 id, old, now, backed, max, r->counter, r->subpipe);
	return ret;
}

struct agx_rwork_store {
	struct list_head node;
	struct agx_rwork work[AGX_RENDER_WORKS];
};

void agx_rlanes_retire(struct agx_device *adev, struct agx_rlanes *l)
{
	struct agx_rwork_store *s = kmalloc(sizeof(*s), GFP_KERNEL);

	agx_lane_retire(adev, &l->ta);
	agx_lane_retire(adev, &l->fragment);
	if (!s)
		return;
	memcpy(s->work, l->work, sizeof(s->work));
	mutex_lock(&adev->arena_lock);
	list_add(&s->node, &adev->free_rworks);
	mutex_unlock(&adev->arena_lock);
}

void agx_rlanes_unmap(struct agx_rlanes *l)
{
	struct agx_rctx *c = l->rctx;

	if (!c->free)
		return;
	clear_bit(l->window, c->windows);
	c->free(c->alloc_ctx, l->meta_va, AGX_META_SIZE * AGX_RENDER_WORKS);
	c->free(c->alloc_ctx, l->scratch_va, AGX_RP_LANES_STRIDE - AGX_RP_SCRATCH);
	l->meta = NULL;
	bitmap_zero(l->scratch_backed, AGX_RDR_SCRATCH_PAGES);
}

void agx_rlanes_events(struct agx_rlanes *l, u32 index)
{
	l->ta.event = AGX_LANE_EVENT_TA(index);
	l->fragment.event = AGX_LANE_EVENT_FRAGMENT(index);
}

int agx_rlanes_init(struct agx_device *adev, struct agx_rlanes *l, struct agx_rctx *c, u32 slot,
		    u32 index, u32 uuid_ta, u32 uuid_fragment)
{
	struct agx_rwork_store *reuse;
	u64 window = c->private + AGX_RP_LANES + (u64)slot * AGX_RP_LANES_STRIDE;
	unsigned int i, first;
	int ret;

	if (slot >= AGX_RP_NR_LANES)
		return -EINVAL;
	memset(l, 0, sizeof(*l));
	l->rctx = c;
	l->window = slot;
	l->uuids[0] = uuid_ta;
	l->uuids[1] = uuid_fragment;
	l->meta_va = window;
	l->scratch_va = window + AGX_RP_SCRATCH;
	ret = agx_lane_setup(adev, &l->ta, uuid_ta, AGX_LANE_EVENT_TA(index), false, NULL,
			     AGX_RDR_TA_STAMP - AGX_STAMP_STEP);
	if (ret)
		return ret;
	ret = agx_lane_setup(adev, &l->fragment, uuid_fragment, AGX_LANE_EVENT_FRAGMENT(index),
			     false, &l->ta, AGX_RDR_FRAGMENT_STAMP - AGX_STAMP_STEP);
	if (ret) {
		agx_lane_retire(adev, &l->ta);
		return ret;
	}
	ret = c->alloc(c->alloc_ctx, l->meta_va, AGX_META_SIZE * AGX_RENDER_WORKS,
		       AGX_PROT_GPU_SHARED_RW, &l->meta);
	if (ret) {
		agx_lane_retire(adev, &l->ta);
		agx_lane_retire(adev, &l->fragment);
		return ret;
	}

	mutex_lock(&adev->arena_lock);
	reuse = list_first_entry_or_null(&adev->free_rworks, struct agx_rwork_store, node);
	if (reuse) {
		list_del(&reuse->node);
		first = 0;
	} else {
		first = adev->nr_rworks;
		if (first + AGX_RENDER_WORKS > AGX_RDR_WORKS_MAX)
			ret = -ENOSPC;
		else
			adev->nr_rworks += AGX_RENDER_WORKS;
	}
	mutex_unlock(&adev->arena_lock);
	for (i = 0; !ret && i < AGX_RENDER_WORKS; i++) {
		struct agx_rwork *w = &l->work[i];
		int s;

		if (reuse) {
			*w = reuse->work[i];
			w->used = false;
			memset(w->work, 0, AGX_RW_PRIVATE);
			memset(w->shared, 0, AGX_RW_SHARED);
		} else {
			w->va = AGX_RDR_WORK + (u64)(first + i) * AGX_RDR_WORK_STRIDE;
			w->alias = AGX_RDR_ALIAS + (u64)(first + i) * AGX_RDR_ALIAS_STRIDE;
			ret = agx_alloc_backing_at(adev, &adev->fw_space, w->va, AGX_RW_PRIVATE,
						   AGX_PROT_FW_PRIV_RW, &w->work, &w->priv) ?:
			      agx_alloc_at(adev, &adev->fw_space, w->va + AGX_RW_PRIVATE,
					   AGX_RW_SHARED, AGX_PROT_FW_SHARED_RW, &w->shared, NULL);
		}
		for (s = 0; !ret && s < 2; s++) {
			u64 alias = w->alias + s * AGX_UAT_PAGE;
			u64 page = agx_backing_pa(w->priv, s * AGX_RW_FRAGMENT_PAGE);

			if (!reuse)
				ret = agx_space_map(&adev->ctx_low, alias, page, AGX_UAT_PAGE,
						    AGX_PROT_GPU_SHARED_RW);
		}
	}
	if (ret) {
		if (reuse) {
			mutex_lock(&adev->arena_lock);
			list_add(&reuse->node, &adev->free_rworks);
			mutex_unlock(&adev->arena_lock);
		}
		agx_lane_retire(adev, &l->ta);
		agx_lane_retire(adev, &l->fragment);
		if (c->free)
			c->free(c->alloc_ctx, l->meta_va, AGX_META_SIZE * AGX_RENDER_WORKS);
		l->meta = NULL;
		return ret;
	}
	kfree(reuse);
	agx_rdr_flush(c->context);
	return 0;
}

static void agx_render_geometry(const struct drm_asahi_cmd_render *c, u64 *tilemap, u64 *tpc)
{
	u64 tx = DIV_ROUND_UP(c->width_px, 32), ty = DIV_ROUND_UP(c->height_px, 32);
	u64 mx = ALIGN(DIV_ROUND_UP(tx, 4), 4), my = ALIGN(DIV_ROUND_UP(ty, 4), 4);
	u64 ux = 32 / c->utile_width_px, uy = 32 / c->utile_height_px;

	*tilemap = ALIGN(DIV_ROUND_UP(5 * mx * my * ux * uy, 4) * 64 * c->layers, AGX_UAT_PAGE);
	*tpc = ALIGN(2 * mx * my * ux * uy * 64 * c->layers, AGX_UAT_PAGE);
}

int agx_render_validate(const struct drm_asahi_cmd_render *c, u64 *scratch)
{
	u32 uw = c->utile_width_px, uh = c->utile_height_px, samples = c->samples;
	u64 tilemap, tpc;

	if (c->flags & ~AGX_RDR_FLAGS)
		return -EOPNOTSUPP;
	if (c->vertex_helper.binary || c->vertex_helper.cfg || c->vertex_helper.data ||
	    c->fragment_helper.binary || c->fragment_helper.cfg || c->fragment_helper.data)
		return -EOPNOTSUPP;
	if (!c->width_px || c->width_px > 16384 || !c->height_px || c->height_px > 16384 ||
	    !c->layers || c->layers > 2048)
		return -EINVAL;
	if (!(uw == 32 && (uh == 32 || uh == 16)) && !(uw == 16 && uh == 16))
		return -EINVAL;
	if (samples != 1 && samples != 2 && samples != 4)
		return -EINVAL;
	if (DIV_ROUND_UP(c->sample_size_B * uw * uh * samples, 2048) > AGX_RDR_MAX_TIB_BLOCKS)
		return -EINVAL;
	if (!c->vdm_ctrl_stream_base || c->vdm_ctrl_stream_base & 3 ||
	    c->vdm_ctrl_stream_base < AGX_CONTEXT_BASE ||
	    c->vdm_ctrl_stream_base - AGX_CONTEXT_BASE >= AGX_RENDER_SPAN)
		return -EINVAL;
	if (!c->isp_scissor_base || (c->isp_scissor_base | c->isp_dbias_base |
				     c->isp_oclqry_base | c->sampler_heap) & 7)
		return -EINVAL;
	if (!c->sampler_heap != !c->sampler_count)
		return -EINVAL;
	if (!c->eot.usc || !c->partial_eot.usc || (!c->bg.usc && c->bg.rsrc_spec) ||
	    (!c->partial_bg.usc && c->partial_bg.rsrc_spec))
		return -EINVAL;
	agx_render_geometry(c, &tilemap, &tpc);
	if (tilemap + tpc > AGX_RP_LANES_STRIDE - AGX_RP_SCRATCH)
		return -E2BIG;
	*scratch = tilemap + tpc;
	return 0;
}

static int agx_rlanes_back(struct agx_rlanes *l, u64 off, u64 size)
{
	struct agx_rctx *c = l->rctx;
	unsigned long page = off / AGX_UAT_PAGE, end = (off + size) / AGX_UAT_PAGE, next;
	bool grown = false;
	int ret;

	while (page < end) {
		page = find_next_zero_bit(l->scratch_backed, end, page);
		if (page >= end)
			break;
		next = find_next_bit(l->scratch_backed, end, page);
		ret = c->alloc(c->alloc_ctx, l->scratch_va + page * AGX_UAT_PAGE,
			       (next - page) * AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RW, NULL);
		if (ret)
			return ret;
		bitmap_set(l->scratch_backed, page, next - page);
		page = next;
		grown = true;
	}
	if (grown)
		agx_rdr_flush(c->context);
	return 0;
}

int agx_rlanes_reserve(struct agx_device *adev, struct agx_rlanes *l, u64 scratch, bool exclusive)
{
	unsigned int i;
	int ret;

	scratch = ALIGN(scratch, AGX_UAT_PAGE);
	if (exclusive)
		return agx_rlanes_back(l, 0, scratch);
	for (i = 0; i < AGX_RENDER_WORKS; i++) {
		ret = agx_rlanes_back(l, i * AGX_RDR_SCRATCH_SLOT, scratch);
		if (ret)
			return ret;
	}
	return 0;
}

static void agx_render_job(struct agx_render *j, const struct drm_asahi_cmd_render *c,
			   const struct agx_rlanes *l, u32 scene, u32 slot, bool exclusive)
{
	u32 uw = c->utile_width_px, uh = c->utile_height_px, samples = c->samples;
	u32 layers = c->layers;
	u64 tilemap, tpc, meta = l->meta_va + (u64)slot * AGX_META_SIZE;
	u64 scratch = l->scratch_va + (exclusive ? 0 : (u64)slot * AGX_RDR_SCRATCH_SLOT);

	agx_render_geometry(c, &tilemap, &tpc);
	memset(j, 0, sizeof(*j));
	j->context_base = AGX_CONTEXT_BASE;
	j->encoder = c->vdm_ctrl_stream_base;
	j->tilemap = scratch;
	j->tpc = scratch + tilemap;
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
	j->store_pipeline = AGX_RDR_USC_BASE + c->eot.usc;
	j->store_pipeline_bind = c->eot.rsrc_spec;
	j->partial_store_pipeline = AGX_RDR_USC_BASE + c->partial_eot.usc;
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

	j->ta_admission = AGX_RDR_SLOT(l->rctx->id);
	j->ta_gate = AGX_RDR_TA_GATE;
	j->ta_identity = AGX_RDR_TA_IDENTITY;
	j->ta_work_stamp = AGX_RDR_TA_WORK_STAMP;
	j->fragment_admission = AGX_RDR_SLOT(l->rctx->id);
	j->fragment_gate = AGX_RDR_FRAGMENT_GATE;
	j->fragment_identity = AGX_RDR_FRAGMENT_IDENTITY;
	j->fragment_work_stamp = AGX_RDR_FRAGMENT_WORK_STAMP;
	j->request_growth = true;
	j->sync_grow = sync_grow;
}

static void agx_render_hw(struct agx_device *adev, const struct agx_rargs *a,
			  const struct agx_rwork *w, const struct agx_render *j, u32 n,
			  struct agx_render_hw *hw)
{
	const struct agx_fw_sizes *sz = adev->fw->sizes;
	const struct agx_rlanes *l = a->lanes;
	const struct agx_rctx *c = l->rctx;
	u64 shared = w->va + AGX_RW_PRIVATE;

	*hw = (struct agx_render_hw) {
		.ta = {
			.work = w->va + AGX_RW_TA,
			.microsequence = w->va + AGX_RW_TA_MSQ,
			.register_alias = w->alias + ((AGX_RW_TA + sz->ta_regs) & (AGX_UAT_PAGE - 1)),
			.queue = l->ta.queue_va,
			.stats = render_records ? adev->subpipe_state[0] + AGX_RDR_TA_RECORD :
						  l->ta.stats_va,
			.driver_stamp = shared + AGX_RS_TA_STAMP,
			.fw_stamp = l->ta.pointers_va + AGX_LANE_STAMP,
			.status_page = j->ta_status & ~(u64)(AGX_UAT_PAGE - 1),
			.shared_tail = shared + AGX_RS_TA_TAIL,
			.time_start = shared + AGX_RS_TIMES,
			.time_end = shared + AGX_RS_TIMES + 8,
			.user_time_start = a->times[0],
			.user_time_end = a->times[1],
			.counter = 2 * n + 1,
			.stamp = AGX_RDR_TA_STAMP + n * AGX_STAMP_STEP,
			.event = l->ta.event,
			.uuid = l->uuids[0],
		},
		.fragment = {
			.work = w->va + AGX_RW_FRAGMENT,
			.microsequence = w->va + AGX_RW_FRAGMENT_MSQ,
			.register_alias = w->alias + AGX_UAT_PAGE +
					  ((AGX_RW_FRAGMENT + sz->fragment_regs) & (AGX_UAT_PAGE - 1)),
			.queue = l->fragment.queue_va,
			.stats = render_records ? adev->subpipe_state[1] + AGX_RDR_FRAGMENT_RECORD :
						  l->fragment.stats_va,
			.driver_stamp = shared + AGX_RS_FRAGMENT_STAMP,
			.fw_stamp = l->fragment.pointers_va + AGX_LANE_STAMP,
			.status_page = j->fragment_status & ~(u64)(AGX_UAT_PAGE - 1),
			.shared_tail = shared + AGX_RS_FRAGMENT_TAIL,
			.time_start = shared + AGX_RS_TIMES + 16,
			.time_end = shared + AGX_RS_TIMES + 24,
			.user_time_start = a->times[2],
			.user_time_end = a->times[3],
			.counter = 2 * n,
			.stamp = AGX_RDR_FRAGMENT_STAMP + n * AGX_STAMP_STEP,
			.event = l->fragment.event,
			.uuid = l->uuids[1],
		},
		.notifier = w->va + AGX_RW_NOTIFIER,
		.pool = c->tvb.manager,
		.scene = c->tvb.scenes + (u64)j->scene * AGX_TVB_SCENE_RECORD,
		.empty = c->tvb.scenes + AGX_NR_SCENES * AGX_TVB_SCENE_RECORD,
		.support = AGX_RDR_SUPPORT + (u64)c->id * AGX_UAT_PAGE,
		.pool_slot = c->tvb.slot,
		.context = c->context,
	};
}

int agx_render_publish(struct agx_device *adev, const struct agx_rargs *a, struct agx_rticket *t)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_rlanes *l = a->lanes;
	struct agx_rctx *c = l->rctx;
	struct agx_rfw *f = adev->rfw[c->id];
	u32 slot = l->next_work % AGX_RENDER_WORKS;
	struct agx_rwork *w = &l->work[slot];
	void *meta = l->meta + slot * AGX_META_SIZE;
	u32 n = l->published, entries[2][4], count[2] = {}, s, k;
	u64 shared_va = w->va + AGX_RW_PRIVATE;
	struct agx_render_hw hw;
	struct agx_render job;
	int ret;

	mutex_lock(&adev->render_lock);
	agx_render_job(&job, &a->cmd, l, c->next_scene % AGX_NR_SCENES, slot, a->exclusive);
	agx_render_hw(adev, a, w, &job, n, &hw);
	ret = ops->render_check(&job, &hw);
	if (ret)
		goto out;
	for (s = 0; s < 2; s++) {
		u32 tail = AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(AGX_LANE_PRIORITY, agx_rdr_stages[s]);

		if (readl(adev->sgx + tail) != adev->render_epochs[s] % AGX_CHANNEL_ENTRIES) {
			dev_err(adev->dev, "render channel %u tail is %u, not %u\n",
				agx_rdr_channel(s), readl(adev->sgx + tail),
				adev->render_epochs[s] % AGX_CHANNEL_ENTRIES);
			ret = -EBUSY;
			goto out;
		}
	}

	memset(meta, 0, AGX_META_SIZE);
	agx_wr64(meta + AGX_META_AUX + AGX_RDR_AUX_INIT_AT, AGX_RDR_AUX_INIT);
	ops->ta_work(w->work + AGX_RW_TA, &job, &hw);
	ops->fragment_work(w->work + AGX_RW_FRAGMENT, &job, &hw);
	ops->ta_microsequence(w->work + AGX_RW_TA_MSQ, &hw);
	ops->fragment_microsequence(w->work + AGX_RW_FRAGMENT_MSQ, &hw);
	for (s = 0; s < 2; s++) {
		const struct agx_stage_va *st = s ? &hw.fragment : &hw.ta;
		u32 base = s ? AGX_RW_FRAGMENT_PRELUDE : AGX_RW_TA_PRELUDE;

		for (k = 0; k < a->nr_deps[s]; k++) {
			struct agx_wait wait = a->deps[s][k];
			u32 item = base + (k + 1) * adev->fw->sizes->item;

			wait.stamp_self = st->stamp;
			wait.uuid = st->uuid;
			ops->dependency(w->work + item, &wait);
			entries[s][count[s]++] = item;
		}
	}
	if (!c->initialized) {
		ops->ta_prelude(w->work + AGX_RW_TA_PRELUDE, &hw, c->blocks);
		entries[0][count[0]++] = AGX_RW_TA_PRELUDE;
	}
	entries[0][count[0]++] = AGX_RW_TA;
	ops->fragment_prelude(w->work + AGX_RW_FRAGMENT_PRELUDE, &hw);
	entries[1][count[1]++] = AGX_RW_FRAGMENT_PRELUDE;
	entries[1][count[1]++] = AGX_RW_FRAGMENT;

	if (w->used)
		ops->notifier_rearm(w->work + AGX_RW_NOTIFIER, shared_va + AGX_RS_COUNT,
				    hw.fragment.stamp, 0, hw.context);
	else
		ops->notifier(w->work + AGX_RW_NOTIFIER, shared_va + AGX_RS_COUNT,
			      hw.fragment.stamp, 0, hw.context);
	memset(w->shared + AGX_RS_TIMES, 0, 4 * sizeof(u64));
	agx_wr32(w->shared + AGX_RS_COUNT, 2);
	agx_wr32(w->shared + AGX_RS_TA_STAMP, hw.ta.stamp - AGX_STAMP_STEP);
	agx_wr32(w->shared + AGX_RS_FRAGMENT_STAMP, hw.fragment.stamp - AGX_STAMP_STEP);
	c->submitted += 2;
	agx_wr32(f->support_shared, c->submitted);
	agx_wr32(f->counter, ++c->counted);

	for (s = 0; s < 2; s++) {
		struct agx_lane *lane = agx_rdr_lane(l, s);

		for (k = 0; k < count[s]; k++) {
			agx_wr64(lane->ring + l->heads[s] * sizeof(u64), w->va + entries[s][k]);
			l->heads[s] = (l->heads[s] + 1) % AGX_LANE_RING_ENTRIES;
		}
		t->heads[s] = l->heads[s];
		t->epochs[s] = adev->render_epochs[s] + 1;
	}
	t->stamps[0] = hw.ta.stamp;
	t->stamps[1] = hw.fragment.stamp;
	t->work = w;
	t->scene = job.scene;
	adev->render_count++;

	for (s = 2; s-- > 0;) {
		struct agx_lane *lane = agx_rdr_lane(l, s);
		struct agx_channel_kick kick = {
			.queue = lane->queue_va,
			.tag = adev->render_count,
			.head = t->heads[s],
			.event = lane->event,
			.stage = agx_rdr_stages[s],
			.first = !n,
		};

		ops->queue_write(lane->pointers, t->heads[s]);
		ops->channel_msg(adev->work_ring[agx_rdr_channel(s)] +
				 adev->render_epochs[s] % AGX_CHANNEL_ENTRIES *
				 adev->fw->sizes->channel_msg, &kick);
	}
	agx_rdr_flush(c->context);
	for (s = 2; s-- > 0;) {
		WRITE_ONCE(adev->render_epochs[s], t->epochs[s]);
		writel(t->epochs[s] % AGX_CHANNEL_ENTRIES, adev->sgx + AGX_CURSOR_TAIL_MMIO +
		       agx_cursor_tail(AGX_LANE_PRIORITY, agx_rdr_stages[s]));
	}
	dsb(sy);
	for (s = 0; s < 2; s++) {
		struct agx_lane *lane = agx_rdr_lane(l, s);

		lane->last_slot = lane->event;
		WRITE_ONCE(adev->slot_lane[lane->event], lane->queue_va);
	}
	w->used = true;
	l->fragment.last = hw.fragment.stamp;
	l->fragment.waitable = true;
	l->next_work++;
	l->published++;
	c->next_scene++;
	c->initialized = true;
	ret = agx_doorbell(adev, ops->work_kick(AGX_LANE_PRIORITY, AGX_STAGE_TA));
out:
	mutex_unlock(&adev->render_lock);
	return ret;
}

void agx_render_span(const struct agx_rticket *t, u64 *start, u64 *end)
{
	*start = agx_ticks_ns(agx_rd64(t->work->shared + AGX_RS_TIMES));
	*end = agx_ticks_ns(agx_rd64(t->work->shared + AGX_RS_TIMES + 24));
}

u64 agx_render_busy(const struct agx_rticket *t, unsigned int stage)
{
	const void *times = t->work->shared + AGX_RS_TIMES + stage * 16;
	u64 start = agx_rd64(times), end = agx_rd64(times + 8);

	return agx_elapsed_ns(start, end);
}

bool agx_render_released(struct agx_device *adev, const struct agx_rargs *a,
			 const struct agx_rticket *t, struct agx_rstate *st)
{
	static const u32 stamp_at[2] = { AGX_RS_TA_STAMP, AGX_RS_FRAGMENT_STAMP };
	const struct agx_fw_ops *ops = adev->fw->ops;
	const struct agx_rwork *w = t->work;
	bool done;
	int s;

	st->pending = ops->notifier_pending(w->work + AGX_RW_NOTIFIER);
	done = !st->pending;
	for (s = 0; s < 2; s++) {
		const struct agx_lane *lane = agx_rdr_lane(a->lanes, s);
		u32 cursor = AGX_CURSOR_DONE_MMIO + agx_cursor_done(AGX_LANE_PRIORITY,
								    agx_rdr_stages[s]);

		st->fw_stamps[s] = agx_rd32(lane->pointers + AGX_LANE_STAMP);
		st->driver_stamps[s] = agx_rd32(w->shared + stamp_at[s]);
		st->done[s] = ops->queue_done(lane->pointers);
		st->read[s] = ops->queue_read(lane->pointers);
		st->channel_read[s] = readl(adev->sgx + cursor);
		st->channel_done[s] = readl(adev->sgx + cursor + 8);
		done &= agx_stamp_reached(st->fw_stamps[s], t->stamps[s]) &&
			agx_stamp_reached(st->driver_stamps[s], t->stamps[s]) &&
			agx_reached(st->done[s], t->heads[s], AGX_LANE_RING_ENTRIES) &&
			agx_reached(st->read[s], t->heads[s], AGX_LANE_RING_ENTRIES) &&
			agx_channel_passed(st->channel_read[s], &adev->render_epochs[s], t->epochs[s]) &&
			agx_channel_passed(st->channel_done[s], &adev->render_epochs[s], t->epochs[s]);
	}
	return done;
}

static int agx_fw_peek(struct agx_device *adev, u64 va, void *out, size_t len)
{
	while (len) {
		size_t n = min_t(size_t, len, AGX_UAT_PAGE - (va & (AGX_UAT_PAGE - 1)));
		void *p;
		u64 pa;
		int ret;

		ret = agx_fw_translate(adev, va, &pa);
		if (ret)
			return ret;
		p = memremap(pa, n, MEMREMAP_WB);
		if (!p)
			return -ENOMEM;
		memcpy(out, p, n);
		memunmap(p);
		va += n;
		out += n;
		len -= n;
	}
	return 0;
}

static u64 agx_fw_q(struct agx_device *adev, u64 va)
{
	u64 v = 0;

	if (agx_fw_peek(adev, va, &v, sizeof(v)))
		dev_info(adev->dev, "fw peek %#llx failed\n", va);
	return le64_to_cpu(v);
}

int agx_render_subpipes(struct seq_file *m, struct agx_device *adev)
{
	u64 base = agx_fw_text(adev);
	__le64 work, lane;
	__le32 word;
	u32 idx;
	int i;

	if (!base)
		return -ENODEV;
	for (i = 0; i < AGX_FW_NR_SUBPIPES; i++) {
		if (agx_fw_peek(adev, base + AGX_FW_SUBPIPES + i * 8, &work, sizeof(work)) || !work)
			continue;
		if (agx_fw_peek(adev, le64_to_cpu(work) + 4, &word, sizeof(word))) {
			seq_printf(m, "subpipe %d: Work %#llx unreadable\n", i, le64_to_cpu(work));
			continue;
		}
		idx = (le32_to_cpu(word) >> 14) & 0x7f;
		if (agx_fw_peek(adev, base + AGX_FW_RECORDS + idx * AGX_FW_RECORD + AGX_FW_RECORD_LANE,
				&lane, sizeof(lane)))
			lane = 0;
		seq_printf(m, "subpipe %d: Work %#llx stamp index %u record lane %#llx%s\n", i,
			   le64_to_cpu(work), idx, le64_to_cpu(lane), lane ? "" : " (null)");
	}
	return 0;
}

int agx_render_tvb(struct seq_file *m, struct agx_device *adev)
{
	struct agx_rfw *f;
	struct agx_rctx *c;
	int i, s;

	mutex_lock(&adev->render_lock);
	for (i = 0; i < ARRAY_SIZE(adev->rfw); i++) {
		f = adev->rfw[i];
		c = f ? f->rctx : NULL;
		if (!c)
			continue;
		seq_printf(m, "pool %d: blocks %u backed %u max %u next scene %u\n", i, c->blocks,
			   c->backed, c->max_blocks, c->next_scene);
		seq_hex_dump(m, " manager ", DUMP_PREFIX_OFFSET, 16, 4, f->low + AGX_TVB_MANAGER, 0x100,
			     false);
		seq_hex_dump(m, " control ", DUMP_PREFIX_OFFSET, 16, 4, f->low + AGX_TVB_CONTROL, 0x100,
			     false);
		seq_hex_dump(m, " counter ", DUMP_PREFIX_OFFSET, 16, 4, f->counter, 0x40, false);
		seq_hex_dump(m, " scene list ", DUMP_PREFIX_OFFSET, 16, 4, f->low + AGX_TVB_SCENE_LIST,
			     0x40, false);
		for (s = 0; s < 4; s++) {
			seq_printf(m, " scene %d\n", s);
			seq_hex_dump(m, "  ", DUMP_PREFIX_OFFSET, 16, 4,
				     f->low + AGX_TVB_SCENES + s * AGX_TVB_SCENE_RECORD,
				     AGX_TVB_SCENE_RECORD, false);
		}
	}
	mutex_unlock(&adev->render_lock);
	return 0;
}

static void agx_fw_show(struct agx_device *adev, const char *what, u64 va, size_t len)
{
	u8 buf[0x200];
	char prefix[48];

	len = min(len, sizeof(buf));
	if (agx_fw_peek(adev, va, buf, len)) {
		dev_info(adev->dev, "fw %s at %#llx: unmapped\n", what, va);
		return;
	}
	snprintf(prefix, sizeof(prefix), "agx fw %s %llx: ", what, va);
	print_hex_dump(KERN_INFO, prefix, DUMP_PREFIX_OFFSET, 16, 4, buf, len, false);
}

static void agx_render_fw_state(struct agx_device *adev, u32 slot)
{
	u64 base = agx_fw_text(adev), p, q = 0, r, s;
	int i;

	dev_info(adev->dev, "fw image at %#llx\n", base);
	if (!base)
		return;
	p = agx_fw_q(adev, base + 0x12a750);
	agx_fw_show(adev, "pending", base + 0xc1c90, 0x40);
	agx_fw_show(adev, "subpipes", base + 0xc1dc8, 0x40);
	if (p) {
		q = agx_fw_q(adev, p + 0x254);
		dev_info(adev->dev, "fw state P %#llx Q %#llx\n", p, q);
	}
	if (q) {
		agx_fw_show(adev, "Q", q, 0xd0);
		agx_fw_show(adev, "Q slots", q + 0x604, 0x200);
		dev_info(adev->dev, "fw slot %u growth word %#llx\n", slot,
			 agx_fw_q(adev, q + 0x604 + slot * 8));
	}
	for (i = 0; i < 8; i++) {
		r = agx_fw_q(adev, base + 0xc1dc8 + i * 8);
		if (!r)
			continue;
		agx_fw_show(adev, "subpipe", r, 0x60);
		s = agx_fw_q(adev, r + 16) & ~0x1fULL;
		if (s)
			agx_fw_show(adev, "subpipe ctx", s, 0x80);
	}
}

static void agx_render_events(struct agx_device *adev)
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

void agx_render_trace(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 kept = adev->trace_kept, i;

	dev_info(adev->dev, "trace ring write %u, kept %u, partial renders %u\n",
		 ops->rx_write(adev->rx_state[AGX_RX_TRACE]), kept, adev->partial_renders);
	if (!adev->trace_hist)
		return;
	for (i = kept > AGX_TRACE_HIST ? kept - AGX_TRACE_HIST : 0; i < kept; i++) {
		const void *e = adev->trace_hist + (i % AGX_TRACE_HIST) * AGX_TRACE_ENTRY;

		dev_info(adev->dev,
			 "trace %u: ts %#llx id %#x core %u a1 %#x a2 %#llx a3 %#llx a4 %#llx a5 %#llx\n",
			 i, agx_rd64(e + 4), agx_rd32(e + 0x2c) & 0xffff, agx_rd32(e + 0x2c) >> 24,
			 agx_rd32(e + 0x30), agx_rd64(e + 0xc), agx_rd64(e + 0x14), agx_rd64(e + 0x1c),
			 agx_rd64(e + 0x24));
	}
}

void agx_render_report(struct agx_device *adev, const struct agx_rargs *a,
		       const struct agx_rticket *t, const struct agx_rstate *st, const char *what)
{
	static const char * const names[2] = { "TA", "fragment" };
	const struct agx_rctx *c = a->lanes->rctx;
	struct agx_rfw *f = adev->rfw[c->id];
	int s;

	for (s = 0; s < 2; s++)
		dev_info(adev->dev,
			 "render %s %s: stamps fw %#x driver %#x, queue done %u read %u, channel %u/%u\n",
			 names[s], what, st->fw_stamps[s], st->driver_stamps[s], st->done[s],
			 st->read[s], st->channel_read[s], st->channel_done[s]);
	dev_info(adev->dev, "render lanes TA %#llx event %u, fragment %#llx event %u, work %#llx, pool %u\n",
		 a->lanes->ta.queue_va, a->lanes->ta.event, a->lanes->fragment.queue_va,
		 a->lanes->fragment.event, t->work->va, c->id);
	dev_info(adev->dev, "render notifier pending %u, scene %u, TVB counter %u, support count %u\n",
		 st->pending, t->scene, agx_rd32(f->counter), agx_rd32(f->support_shared));
	if (strcmp(what, "released") && (strcmp(what, "timed out") || agx_dump_on_timeout)) {
		const void *meta = a->lanes->meta + (t->work - a->lanes->work) * AGX_META_SIZE;

		print_hex_dump(KERN_INFO, "agx notifier: ", DUMP_PREFIX_OFFSET, 16, 4,
			       t->work->work + AGX_RW_NOTIFIER, 0xa0, false);
		print_hex_dump(KERN_INFO, "agx ta status: ", DUMP_PREFIX_OFFSET, 16, 4,
			       meta + AGX_META_TA_STATUS - 0x40, 0x80, false);
		print_hex_dump(KERN_INFO, "agx fragment status: ", DUMP_PREFIX_OFFSET, 16, 4,
			       meta + AGX_META_FRAGMENT_STATUS - 0x40, 0x80, false);
		print_hex_dump(KERN_INFO, "agx shared: ", DUMP_PREFIX_OFFSET, 16, 4,
			       t->work->shared + AGX_RS_TA_STAMP, 0x90, false);
		print_hex_dump(KERN_INFO, "agx tvb manager: ", DUMP_PREFIX_OFFSET, 16, 4,
			       f->low + AGX_TVB_MANAGER, 0xa0, false);
		print_hex_dump(KERN_INFO, "agx tvb control: ", DUMP_PREFIX_OFFSET, 16, 4,
			       f->low + AGX_TVB_CONTROL, 0x70, false);
		print_hex_dump(KERN_INFO, "agx tvb scene: ", DUMP_PREFIX_OFFSET, 16, 4,
			       f->low + AGX_TVB_SCENES + t->scene * AGX_TVB_SCENE_RECORD,
			       AGX_TVB_SCENE_RECORD, false);
		print_hex_dump(KERN_INFO, "agx tvb scene list: ", DUMP_PREFIX_OFFSET, 16, 4,
			       f->low + AGX_TVB_SCENE_LIST, 0x40, false);
		print_hex_dump(KERN_INFO, "agx tvb blocks: ", DUMP_PREFIX_OFFSET, 16, 4, f->high,
			       0x60, false);
		print_hex_dump(KERN_INFO, "agx ta work fw: ", DUMP_PREFIX_OFFSET, 16, 4,
			       t->work->work + AGX_RW_TA + 0x780, 0x1c0, false);
		print_hex_dump(KERN_INFO, "agx fragment work fw: ", DUMP_PREFIX_OFFSET, 16, 4,
			       t->work->work + AGX_RW_FRAGMENT + 0xa50, 0x270, false);
		agx_render_events(adev);
		agx_render_trace(adev);
		agx_render_fw_state(adev, c->tvb.slot);
	}
}

static int agx_rdr_client_alloc(void *ctx, u64 va, size_t size, u64 prot, void **cpu)
{
	struct agx_device *adev = ctx;

	if (cpu)
		return agx_alloc_at(adev, &adev->ctx1_low, va, size, prot, cpu, NULL);
	return agx_alloc_pages(adev, &adev->ctx1_low, va, size, prot);
}

static int agx_rdr_setup(struct agx_device *adev)
{
	struct agx_rdr *r;
	int ret;

	r = devm_kzalloc(adev->dev, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	ret = agx_rctx_init(adev, &r->rctx, &adev->ctx1_low, agx_rdr_client_alloc, adev,
			    AGX_RDR_PRIVATE, AGX_RDR_PRIVATE + AGX_RENDER_PRIVATE_SIZE, AGX_RDR_CONTEXT,
			    AGX_RDR_POOL_ID) ?:
	      agx_rlanes_init(adev, &r->lanes, &r->rctx, 0, 0, AGX_RDR_UUID_TA,
			      AGX_RDR_UUID_FRAGMENT);
	if (ret)
		return ret;
	dev_info(adev->dev, "render views: tiler page list %s; %u tiler blocks\n", render_pages,
		 r->rctx.blocks);
	adev->rdr = r;
	return 0;
}

static int agx_rdr_run(struct agx_device *adev, const struct agx_rargs *a)
{
	struct agx_rticket t;
	struct agx_rstate st;
	ktime_t start = ktime_get();
	int ret;

	ret = agx_render_publish(adev, a, &t);
	if (ret)
		return ret;
	while (!agx_render_released(adev, a, &t, &st)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_RDR_TIMEOUT_MS) {
			agx_render_report(adev, a, &t, &st, "stalled");
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	agx_render_report(adev, a, &t, &st, "released");
	dev_info(adev->dev, "firmware retired render %u in %lld ms\n", a->lanes->published - 1,
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

static int agx_render_compare(struct agx_device *adev, const struct agx_render_head *h,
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
	struct agx_rargs a = {};
	u64 target_size, scratch;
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
	a.lanes = &adev->rdr->lanes;
	a.cmd = h->cmd;
	a.exclusive = true;
	ret = agx_render_validate(&a.cmd, &scratch) ?:
	      agx_rlanes_reserve(adev, a.lanes, scratch, true);
	if (ret)
		goto out;
	for (run = 0; run < AGX_RDR_RUNS; run++) {
		for (i = 0; i < target_size / sizeof(u32); i++)
			target[i] = cpu_to_le32(AGX_RDR_GUARD);
		ret = agx_rdr_run(adev, &a) ?:
		      agx_render_compare(adev, h, (const u8 *)(h + 1), target, run);
		if (ret)
			goto out;
	}
	agx_payload_free(adev, &p, AGX_RDR_CONTEXT);
out:
	release_firmware(fw);
	return ret;
}

bool agx_render_fetched(struct agx_device *adev, const struct agx_rargs *a,
			const struct agx_rticket *t)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	int s;

	for (s = 0; s < 2; s++)
		if (agx_reached(ops->queue_read(agx_rdr_lane(a->lanes, s)->pointers), t->heads[s],
				AGX_LANE_RING_ENTRIES))
			return true;
	return false;
}
