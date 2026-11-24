// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/random.h>
#include <linux/soc/apple/rtkit.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_uat.h"

#define AGX_H			0xfffffc2000000000ULL
#define AGX_H_ROOT_INDEX	((AGX_H >> 36) & 63)
#define AGX_RO_ARENA		(AGX_H + 0x01000000)
#define AGX_RW_ARENA		(AGX_H + 0x02000000)
#define AGX_MMIO_ARENA		(AGX_H + 0x03000000)
#define AGX_PRIV_ARENA		(AGX_H + 0xc1000000)
#define AGX_WINDOW_ARENA	(AGX_H + 0x180200000)
#define AGX_SLOT_TABLE		(AGX_H + 0x128000)
#define AGX_SHARED_PAGE		(AGX_H + 0x130000)
#define AGX_SUPPORT_VERSION	(AGX_H + 0x1b0000)
#define AGX_RESUME		(AGX_H + 0x1b8000)
#define AGX_RESUME_RECORDS	96
#define AGX_RESUME_STRIDE	0x40
#define AGX_RESUME_VALUE	0x0000007000001822ULL
#define AGX_SLOT_TABLE_GPU	0x7000278000ULL
#define AGX_SHARED_GPU		0x7000280000ULL
#define AGX_DMA_BITS		42
#define AGX_INIT_TIMEOUT_MS	3000

struct agx_extent {
	u64 va;
	u32 size;
};

static const struct agx_extent agx_heaps[] = {
	{ AGX_H + 0xc0020000, 0x8c000 }, { AGX_H + 0xc00b0000, 0xc0000 },
	{ AGX_H + 0xc0178000, 0x94000 }, { AGX_H + 0xc0210000, 0x84000 },
	{ AGX_H + 0xc0298000, 0xac000 }, { AGX_H + 0xc0348000, 0x4000 },
	{ AGX_H + 0xc0350000, 0x4000 }, { AGX_H + 0xc0358000, 0x8000 },
	{ AGX_H + 0xc0368000, 0x8000 }, { AGX_H + 0xc0378000, 0xc000 },
	{ AGX_H + 0xc0388000, 0x34000 }, { AGX_H + 0xc03c0000, 0xc4000 },
	{ AGX_H + 0xc0488000, 0x34000 }, { AGX_H + 0xc04c0000, 0x10000 },
	{ AGX_H + 0xc0510000, 0x4000 }, { AGX_H + 0xc0530000, 0x4000 },
	{ AGX_H + 0xc05e8000, 0x4000 }, { AGX_H + 0xc05ec000, 0x4000 },
};

static const u64 agx_shared_pages[] = {
	AGX_H + 0x110000, AGX_H + 0x118000, AGX_H + 0x120000, AGX_SLOT_TABLE,
	AGX_SHARED_PAGE, AGX_H + 0x150000, AGX_H + 0x140000, AGX_SUPPORT_VERSION,
	AGX_H + 0x1c0000, AGX_H + 0x1c4000, AGX_H + 0x1c8000, AGX_H + 0x1cc000,
	AGX_H + 0xc0524000,
};

static const struct agx_extent agx_low_pools[] = {
	{ 0x7000000000ULL, 0x8c000 }, { 0x7000090000ULL, 0xc0000 },
	{ 0x7000158000ULL, 0x94000 }, { 0x70001f0000ULL, 0x84000 },
};

struct agx_arena {
	u64 next;
	u64 prot;
};

static void *agx_table_alloc(void *ctx, u64 *pa)
{
	struct agx_device *adev = ctx;
	dma_addr_t dma;
	void *cpu;

	cpu = dma_alloc_coherent(adev->dev, AGX_UAT_PAGE, &dma, GFP_KERNEL);
	*pa = dma;
	return cpu;
}

static void *agx_backing(struct agx_device *adev, size_t size, u64 *pa)
{
	dma_addr_t dma;
	void *cpu;

	cpu = dma_alloc_coherent(adev->dev, ALIGN(size, AGX_UAT_PAGE), &dma, GFP_KERNEL);
	*pa = dma;
	return cpu;
}

static int agx_alloc_at(struct agx_device *adev, struct agx_space *s, u64 va, size_t size,
			u64 prot, void **cpu, u64 *pa)
{
	u64 phys;
	void *p;

	p = agx_backing(adev, size, &phys);
	if (!p)
		return -ENOMEM;
	if (cpu)
		*cpu = p;
	if (pa)
		*pa = phys;
	return agx_space_map(s, va, phys, ALIGN(size, AGX_UAT_PAGE), prot);
}

static int agx_place(struct agx_device *adev, struct agx_arena *a, size_t size, void **cpu, u64 *va)
{
	int ret;

	ret = agx_alloc_at(adev, &adev->fw_space, a->next, size, a->prot, cpu, NULL);
	if (ret)
		return ret;
	*va = a->next;
	a->next += ALIGN(size, AGX_UAT_PAGE) + AGX_UAT_PAGE;
	return 0;
}

static int agx_borrow_l2(struct agx_device *adev)
{
	struct resource *pt = &adev->region[AGX_REGION_PAGETABLES];
	struct resource *l2 = &adev->region[AGX_REGION_L2];
	const u64 *root, *table;
	u64 entry;
	size_t i;

	root = memremap(pt->start, AGX_UAT_PAGE, MEMREMAP_WC);
	if (!root)
		return -ENOMEM;
	entry = READ_ONCE(root[AGX_H_ROOT_INDEX]);
	memunmap((void *)root);
	if ((entry & AGX_PTE_VALID) != AGX_PTE_VALID || (entry & AGX_PTE_ADDR) != l2->start) {
		dev_err(adev->dev, "firmware root entry %llu is %#llx, not the l2 page %pR\n",
			AGX_H_ROOT_INDEX, entry, l2);
		return -ENXIO;
	}

	table = memremap(l2->start, AGX_UAT_PAGE, MEMREMAP_WC);
	if (!table)
		return -ENOMEM;
	for (i = 0; i < AGX_UAT_PAGE / sizeof(u64); i++) {
		if (READ_ONCE(table[i])) {
			dev_err(adev->dev, "l2 page is not empty: +%#zx is %#llx\n",
				i * sizeof(u64), table[i]);
			memunmap((void *)table);
			return -EEXIST;
		}
	}
	return agx_space_borrow(&adev->uat, &adev->fw_space, (void *)table, l2->start, AGX_H,
				AGX_UAT_MID_LEVEL);
}

static int agx_map_positional(struct agx_device *adev, u64 *slot_pa, u64 *shared_pa)
{
	void *cpu;
	u64 pa;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(agx_heaps); i++) {
		ret = agx_alloc_at(adev, &adev->fw_space, agx_heaps[i].va, agx_heaps[i].size,
				   AGX_PROT_FW_PRIV_RW, NULL, NULL);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(agx_shared_pages); i++) {
		ret = agx_alloc_at(adev, &adev->fw_space, agx_shared_pages[i], AGX_UAT_PAGE,
				   AGX_PROT_FW_SHARED_RW, &cpu, &pa);
		if (ret)
			return ret;
		if (agx_shared_pages[i] == AGX_SUPPORT_VERSION)
			*(__le32 *)cpu = cpu_to_le32(1);
		else if (agx_shared_pages[i] == AGX_SLOT_TABLE)
			*slot_pa = pa;
		else if (agx_shared_pages[i] == AGX_SHARED_PAGE)
			*shared_pa = pa;
	}

	ret = agx_alloc_at(adev, &adev->fw_space, AGX_RESUME, AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RO,
			   &cpu, NULL);
	if (ret)
		return ret;
	for (i = 0; i < AGX_RESUME_RECORDS; i++)
		*(__le64 *)(cpu + i * AGX_RESUME_STRIDE) = cpu_to_le64(AGX_RESUME_VALUE);
	return 0;
}

static int agx_map_windows(struct agx_device *adev, const struct agx_window *windows)
{
	int i, j, ret;

	for (i = 0; i < AGX_NR_WINDOWS; i++) {
		const struct agx_window *w = &windows[i];
		u64 prot = w->access == AGX_WINDOW_RW ? AGX_PROT_FW_MMIO_RW : AGX_PROT_FW_MMIO_RO;
		u64 skew = w->phys & (AGX_UAT_PAGE - 1);

		if (w->stride && w->size > w->stride) {
			if (w->size / w->stride > adev->board.nr_mcc)
				return -EINVAL;
			for (j = 0; j < w->size / w->stride; j++) {
				ret = agx_space_map(&adev->fw_space, w->va + j * w->stride,
						    adev->board.mcc[j], w->stride, prot);
				if (ret)
					return ret;
			}
			continue;
		}
		ret = agx_space_map(&adev->fw_space, w->va - skew, w->phys - skew,
				    ALIGN(skew + w->size, AGX_UAT_PAGE), prot);
		if (ret) {
			dev_err(adev->dev, "cannot map window %u at %#llx: %d\n", w->slot, w->phys, ret);
			return ret;
		}
	}
	return 0;
}

static int agx_build_graph(struct agx_device *adev, struct agx_graph_va *va)
{
	const struct agx_fw_sizes *s = adev->fw->sizes;
	struct agx_arena ro = { AGX_RO_ARENA, AGX_PROT_FW_SHARED_RO };
	struct agx_arena rw = { AGX_RW_ARENA, AGX_PROT_FW_SHARED_RW };
	struct agx_arena priv = { AGX_PRIV_ARENA, AGX_PROT_FW_PRIV_RW };
	struct agx_window windows[AGX_NR_WINDOWS];
	struct agx_graph_mem mem;
	u64 phys = adev->board.sgx_base;
	void *unused;
	int i, ret;

	memset(va, 0, sizeof(*va));
	ret = agx_place(adev, &ro, s->root, &mem.root, &va->root) ?:
	      agx_place(adev, &ro, AGX_UAT_PAGE, &unused, &va->region_a) ?:
	      agx_place(adev, &ro, s->region_c, &mem.region_c, &va->region_c) ?:
	      agx_place(adev, &rw, s->status_a, &mem.status_a, &va->status_a) ?:
	      agx_place(adev, &rw, s->status_b, &mem.status_b, &va->status_b) ?:
	      agx_place(adev, &rw, s->extra0, &mem.extra0, &va->extra0) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->extra1) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->event_state) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->log_state) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->trace_state) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->stats_state) ?:
	      agx_place(adev, &rw, 0x8000, &unused, &va->event_ring) ?:
	      agx_place(adev, &rw, 0x2c000, &unused, &va->log_ring) ?:
	      agx_place(adev, &rw, 0xc000, &unused, &va->trace_ring) ?:
	      agx_place(adev, &rw, 0x8000, &unused, &va->stats_ring) ?:
	      agx_place(adev, &rw, 0x7c000, &unused, &va->channel15) ?:
	      agx_place(adev, &rw, AGX_UAT_PAGE, &unused, &va->timestamps) ?:
	      agx_place(adev, &priv, s->main, &mem.main, &va->main) ?:
	      agx_place(adev, &priv, s->hwdata, &mem.hwdata, &va->hwdata) ?:
	      agx_place(adev, &priv, s->power, &mem.power, &va->power) ?:
	      agx_place(adev, &priv, AGX_UAT_PAGE, &unused, &va->pipe) ?:
	      agx_place(adev, &priv, s->control_ring, &mem.control_ring, &va->control_ring) ?:
	      agx_place(adev, &priv, AGX_UAT_PAGE, &unused, &va->power_aux) ?:
	      agx_place(adev, &priv, AGX_UAT_PAGE, &unused, &va->region_2c8);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(va->stats); i++) {
		ret = agx_place(adev, &priv, AGX_UAT_PAGE, &unused, &va->stats[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < AGX_NR_WORK_CHANNELS; i++) {
		ret = agx_place(adev, &priv, AGX_UAT_PAGE, &unused, &va->work_ring[i]);
		if (ret)
			return ret;
	}

	va->tail_cursors = AGX_MMIO_ARENA;
	va->done_cursors = AGX_MMIO_ARENA + 2 * AGX_UAT_PAGE;
	ret = agx_space_map(&adev->fw_space, va->tail_cursors, phys + AGX_CURSOR_TAIL_MMIO,
			    AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RO) ?:
	      agx_space_map(&adev->fw_space, va->done_cursors, phys + AGX_CURSOR_DONE_MMIO,
			    AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RW);
	if (ret)
		return ret;

	va->slot_table = AGX_SLOT_TABLE;
	va->shared = AGX_SHARED_PAGE;
	va->slot_table_gpu = AGX_SLOT_TABLE_GPU;
	va->shared_gpu = AGX_SHARED_GPU;
	va->windows = AGX_WINDOW_ARENA;

	ret = adev->fw->ops->windows(&adev->board, va->windows, windows) ?:
	      agx_map_windows(adev, windows);
	if (ret)
		return ret;

	ret = adev->fw->ops->graph(&adev->board, va, get_random_u32(), &mem);
	if (ret)
		return ret;
	adev->status_a = mem.status_a;
	return 0;
}

static int agx_build_context0(struct agx_device *adev, u64 slot_pa, u64 shared_pa)
{
	struct resource *r = &adev->region[AGX_REGION_TTBS];
	__le64 *ttbs;
	int i, ret;

	ret = agx_space_new(&adev->uat, &adev->ctx_low, 0, AGX_UAT_TOP_LEVEL) ?:
	      agx_space_new(&adev->uat, &adev->ctx_high, 0, AGX_UAT_TOP_LEVEL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(agx_low_pools); i++) {
		ret = agx_alloc_at(adev, &adev->ctx_low, agx_low_pools[i].va, agx_low_pools[i].size,
				   AGX_PROT_GPU_SHARED_RO, NULL, NULL);
		if (ret)
			return ret;
	}
	ret = agx_space_map(&adev->ctx_low, AGX_SLOT_TABLE_GPU, slot_pa, AGX_UAT_PAGE,
			    AGX_PROT_GPU_SHARED_RW) ?:
	      agx_space_map(&adev->ctx_low, AGX_SHARED_GPU, shared_pa, AGX_UAT_PAGE,
			    AGX_PROT_GPU_SHARED_RW);
	if (ret)
		return ret;

	ttbs = memremap(r->start, resource_size(r), MEMREMAP_WC);
	if (!ttbs)
		return -ENOMEM;
	ttbs[0] = cpu_to_le64(adev->ctx_low.top_pa | 1);
	ttbs[1] = cpu_to_le64(adev->ctx_high.top_pa | 1);
	memunmap(ttbs);
	return 0;
}

static int agx_set_cursor(struct agx_device *adev, u32 offset, u32 value)
{
	writel(value, adev->sgx + offset);
	return readl(adev->sgx + offset) == value ? 0 : -EIO;
}

static int agx_reset_cursors(struct agx_device *adev)
{
	unsigned int prio, stage;
	int ret;

	for (prio = 0; prio < AGX_NR_PRIORITIES; prio++) {
		for (stage = 0; stage < AGX_NR_STAGES; stage++) {
			u32 done = AGX_CURSOR_DONE_MMIO + agx_cursor_done(prio, stage);

			ret = agx_set_cursor(adev, done, 0) ?:
			      agx_set_cursor(adev, done + 8, 0) ?:
			      agx_set_cursor(adev, AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(prio, stage), 0);
			if (ret)
				return ret;
		}
	}
	return agx_set_cursor(adev, AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE, 0) ?:
	       agx_set_cursor(adev, AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE + 8, 0) ?:
	       agx_set_cursor(adev, AGX_CURSOR_TAIL_MMIO + AGX_CURSOR_CONTROL_TAIL, 1);
}

int agx_init(struct agx_device *adev)
{
	struct device *dev = adev->dev;
	struct agx_graph_va va;
	u64 slot_pa = 0, shared_pa = 0;
	ktime_t start;
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(AGX_DMA_BITS));
	if (ret)
		return ret;
	adev->uat.alloc = agx_table_alloc;
	adev->uat.ctx = adev;

	ret = agx_borrow_l2(adev) ?:
	      agx_map_positional(adev, &slot_pa, &shared_pa) ?:
	      agx_build_graph(adev, &va) ?:
	      agx_build_context0(adev, slot_pa, shared_pa) ?:
	      agx_reset_cursors(adev);
	if (ret)
		return ret;

	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	dsb(sy);
	isb();

	dev_info(dev, "init graph: root %#llx, %u table pages; sending init\n", va.root,
		 adev->uat.nr_tables);
	start = ktime_get();
	ret = apple_rtkit_send_message(adev->rtk, AGX_EP_FIRMWARE,
				       adev->fw->ops->init_message(va.root), NULL, false);
	if (ret)
		return ret;

	while (!adev->fw->ops->init_acked(adev->status_a)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_INIT_TIMEOUT_MS)
			return -ETIMEDOUT;
		usleep_range(500, 1000);
	}
	dev_info(dev, "firmware accepted the init graph in %lld ms\n",
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}
