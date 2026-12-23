// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/vmalloc.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_uat.h"

enum agx_mac_obj {
	AGX_MAC_HWDATA,
	AGX_MAC_REGION_C,
	AGX_MAC_EXTRA0,
	AGX_MAC_STATUS_B,
	AGX_MAC_STATS1,
	AGX_MAC_STATS2,
	AGX_MAC_STATS3,
	AGX_NR_MAC_OBJS,
};

struct agx_mac_word {
	u8 obj;
	u32 off;
	u32 val;
};

#include "agx_mac_init.h"

static bool mac_init;
module_param(mac_init, bool, 0444);
static unsigned int mac_init_objs = ~0U;
module_param(mac_init_objs, uint, 0444);
MODULE_PARM_DESC(mac_init_objs, "experiment: with mac_init, a mask of the objects to change (bit = object index)");
static unsigned int mac_init_lo;
module_param(mac_init_lo, uint, 0444);
MODULE_PARM_DESC(mac_init_lo, "experiment: with mac_init, the lowest offset to change");
static unsigned int mac_init_hi = ~0U;
module_param(mac_init_hi, uint, 0444);
MODULE_PARM_DESC(mac_init_hi, "experiment: with mac_init, change only words at offsets mac_init_lo..mac_init_hi");
MODULE_PARM_DESC(mac_init, "experiment: overwrite the init data words that differ from macOS's (hypervisor dump) with macOS's values");

static unsigned int fw_trace;
module_param(fw_trace, uint, 0444);
MODULE_PARM_DESC(fw_trace, "firmware KTrace mask, the first word of status A, which 27.0.1 copies at boot (0 default, off)");

#define AGX_H			0xfffffc2000000000ULL
#define AGX_H_ROOT_INDEX	((AGX_H >> 36) & 63)
#define AGX_RO_ARENA		(AGX_H + 0x01000000)
#define AGX_RW_ARENA		(AGX_H + 0x02000000)
#define AGX_MMIO_ARENA		(AGX_H + 0x40000000)
#define AGX_PRIV_ARENA		(AGX_H + 0xc1000000)
#define AGX_WINDOW_ARENA	(AGX_H + 0x180200000)
#define AGX_SLOT_TABLE		(AGX_H + 0x128000)
#define AGX_STATS_SIZE		0x8000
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
#define AGX_DIRECTORY		0x7000000000ULL
#define AGX_DIRECTORY_SIZE	0x400000
#define AGX_OPERAND_TABLE	0x7000408000ULL
#define AGX_OPERAND_TABLE_SIZE	0x10000
#define AGX_OPERAND_BASE	0x7000420000ULL
#define AGX_OPERAND_GROUPS	20
#define AGX_OPERAND_GROUP	512
#define AGX_OPERAND_STRIDE	0x208000
#define AGX_OPERAND_GROUP_SIZE	0x200000
#define AGX_OPERAND_PAGE	0x1000
#define AGX_CONTROL_SETTLE_MS	100
#define AGX_CONTROL_TIMEOUT_MS	3000
#define AGX_BOOT_RING_ENTRIES	0x500
#define AGX_BOOT_ITEMS		2
#define AGX_BOOT_TAG		1
#define AGX_BOOT_UUID		1
#define AGX_STEP_TIMEOUT_MS	3000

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

static const struct {
	u64 base;
	u64 size;
	u64 prot;
} agx_arenas[AGX_NR_ARENAS] = {
	[AGX_ARENA_RO] = { AGX_RO_ARENA, AGX_RW_ARENA - AGX_RO_ARENA, AGX_PROT_FW_SHARED_RO },
	[AGX_ARENA_RW] = { AGX_RW_ARENA, AGX_MMIO_ARENA - AGX_RW_ARENA, AGX_PROT_FW_SHARED_RW },
	[AGX_ARENA_PRIV] = { AGX_PRIV_ARENA, AGX_WINDOW_ARENA - AGX_PRIV_ARENA, AGX_PROT_FW_PRIV_RW },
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

static struct page *agx_backing_page(const struct agx_backing *b, unsigned int i)
{
	void *cpu = b->page[i].cpu;

	return is_vmalloc_addr(cpu) ? vmalloc_to_page(cpu) : virt_to_page(cpu);
}

static void agx_backing_account(const struct agx_backing *b, unsigned int i, int pages)
{
	mod_node_page_state(page_pgdat(agx_backing_page(b, i)), NR_GPU_ACTIVE, pages);
}

void agx_backing_free(struct agx_device *adev, struct agx_backing *b)
{
	unsigned int i;

	if (!b)
		return;
	if (b->nr > 1 && b->cpu)
		vunmap(b->cpu);
	for (i = 0; i < b->nr && b->page[i].cpu; i++) {
		agx_backing_account(b, i, -1);
		dma_free_coherent(adev->dev, AGX_UAT_PAGE, b->page[i].cpu, b->page[i].dma);
	}
	kvfree(b);
}

struct agx_backing *agx_backing_alloc(struct agx_device *adev, size_t size)
{
	unsigned int nr = DIV_ROUND_UP(size, AGX_UAT_PAGE), i;
	struct agx_backing *b;
	struct page **pages;
	pgprot_t prot;

	BUILD_BUG_ON(AGX_UAT_PAGE != PAGE_SIZE);
	b = kvzalloc(struct_size(b, page, nr), GFP_KERNEL);
	if (!b)
		return NULL;
	b->nr = nr;
	for (i = 0; i < nr; i++) {
		b->page[i].cpu = dma_alloc_coherent(adev->dev, AGX_UAT_PAGE, &b->page[i].dma,
						    GFP_KERNEL);
		if (!b->page[i].cpu)
			goto fail;
		agx_backing_account(b, i, 1);
	}
	if (nr == 1) {
		b->cpu = b->page[0].cpu;
		return b;
	}
	pages = kvmalloc_array(nr, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		goto fail;
	for (i = 0; i < nr; i++)
		pages[i] = agx_backing_page(b, i);
	prot = dev_is_dma_coherent(adev->dev) ? PAGE_KERNEL : pgprot_dmacoherent(PAGE_KERNEL);
	b->cpu = vmap(pages, nr, VM_MAP, prot);
	kvfree(pages);
	if (b->cpu)
		return b;
fail:
	agx_backing_free(adev, b);
	return NULL;
}

u64 agx_backing_pa(const struct agx_backing *b, size_t off)
{
	return b->page[off / AGX_UAT_PAGE].dma + off % AGX_UAT_PAGE;
}

int agx_backing_map(struct agx_space *s, u64 va, const struct agx_backing *b, size_t off,
		    size_t size, u64 prot)
{
	size_t o;
	int ret;

	for (o = 0; o < size; o += AGX_UAT_PAGE) {
		ret = agx_space_map(s, va + o, agx_backing_pa(b, off + o), AGX_UAT_PAGE, prot);
		if (ret) {
			if (o)
				agx_space_unmap(s, va, o);
			return ret;
		}
	}
	return 0;
}

int agx_alloc_backing_at(struct agx_device *adev, struct agx_space *s, u64 va, size_t size,
			 u64 prot, void **cpu, struct agx_backing **out)
{
	struct agx_backing *b = agx_backing_alloc(adev, size);
	int ret;

	if (!b)
		return -ENOMEM;
	ret = agx_backing_map(s, va, b, 0, (size_t)b->nr * AGX_UAT_PAGE, prot);
	if (ret) {
		agx_backing_free(adev, b);
		return ret;
	}
	if (cpu)
		*cpu = b->cpu;
	if (out)
		*out = b;
	return 0;
}

int agx_alloc_at(struct agx_device *adev, struct agx_space *s, u64 va, size_t size, u64 prot,
		 void **cpu, u64 *pa)
{
	struct agx_backing *b;
	int ret;

	ret = agx_alloc_backing_at(adev, s, va, size, prot, cpu, &b);
	if (!ret && pa)
		*pa = agx_backing_pa(b, 0);
	return ret;
}

int agx_alloc_pages(struct agx_device *adev, struct agx_space *s, u64 va, size_t size, u64 prot)
{
	size_t off;
	int ret;

	for (off = 0; off < size; off += AGX_UAT_PAGE) {
		ret = agx_alloc_at(adev, s, va + off, AGX_UAT_PAGE, prot, NULL, NULL);
		if (ret)
			return ret;
	}
	return 0;
}

int agx_place(struct agx_device *adev, enum agx_arena a, size_t size, void **cpu, u64 *va)
{
	int ret;

	if (adev->arena[a] + size > agx_arenas[a].base + agx_arenas[a].size)
		return -ENOSPC;
	ret = agx_alloc_at(adev, &adev->fw_space, adev->arena[a], size, agx_arenas[a].prot, cpu,
			   NULL);
	if (ret)
		return ret;
	*va = adev->arena[a];
	adev->arena[a] += ALIGN(size, AGX_UAT_PAGE) + AGX_UAT_PAGE;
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
		else if (agx_shared_pages[i] == AGX_SLOT_TABLE) {
			*slot_pa = pa;
			adev->slot_table = cpu;
		}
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
	struct agx_window windows[AGX_NR_WINDOWS];
	void *stats[ARRAY_SIZE(va->stats)];
	struct agx_graph_mem mem;
	u64 phys = adev->board.sgx_base;
	void *unused;
	int i, ret;

	memset(va, 0, sizeof(*va));
	ret = agx_place(adev, AGX_ARENA_RO, s->root, &mem.root, &va->root) ?:
	      agx_place(adev, AGX_ARENA_RO, AGX_UAT_PAGE, &unused, &va->region_a) ?:
	      agx_place(adev, AGX_ARENA_RO, s->region_c, &mem.region_c, &va->region_c) ?:
	      agx_place(adev, AGX_ARENA_RW, s->status_a, &mem.status_a, &va->status_a) ?:
	      agx_place(adev, AGX_ARENA_RW, s->status_b, &mem.status_b, &va->status_b) ?:
	      agx_place(adev, AGX_ARENA_RW, s->extra0, &mem.extra0, &va->extra0) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &unused, &va->extra1) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->rx_state[AGX_RX_EVENT], &va->event_state) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->rx_state[AGX_RX_LOG], &va->log_state) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->rx_state[AGX_RX_TRACE], &va->trace_state) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->rx_state[AGX_RX_STATS], &va->stats_state) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_EVENT_RING_SIZE, &adev->event_ring, &va->event_ring) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_LOG_RING_SIZE, &adev->log_ring, &va->log_ring) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_TRACE_RING_SIZE, &adev->trace_ring, &va->trace_ring) ?:
	      agx_place(adev, AGX_ARENA_RW, 0x8000, &unused, &va->stats_ring) ?:
	      agx_place(adev, AGX_ARENA_RW, 0x7c000, &unused, &va->channel15) ?:
	      agx_place(adev, AGX_ARENA_PRIV, s->main, &mem.main, &va->main) ?:
	      agx_place(adev, AGX_ARENA_PRIV, s->hwdata, &mem.hwdata, &va->hwdata) ?:
	      agx_place(adev, AGX_ARENA_PRIV, s->power, &mem.power, &va->power) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &unused, &va->pipe) ?:
	      agx_place(adev, AGX_ARENA_PRIV, s->control_ring, &mem.control_ring, &va->control_ring) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &unused, &va->power_aux) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &unused, &va->region_2c8);
	if (ret)
		return ret;
	va->timestamps = AGX_TIMESTAMP_BASE;
	drm_mm_init(&adev->ts_space, AGX_UAT_PAGE, AGX_TIMESTAMP_SIZE - AGX_UAT_PAGE);
	ret = agx_alloc_at(adev, &adev->fw_space, va->timestamps, AGX_UAT_PAGE, AGX_PROT_FW_SHARED_RW,
			   &adev->timestamps, NULL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(va->stats); i++) {
		ret = agx_place(adev, AGX_ARENA_PRIV, AGX_STATS_SIZE, &stats[i], &va->stats[i]);
		if (ret)
			return ret;
		adev->subpipe_state[i] = va->stats[i];
		adev->subpipe[i] = stats[i];
	}
	for (i = 0; i < AGX_NR_WORK_CHANNELS; i++) {
		ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &adev->work_ring[i],
				&va->work_ring[i]);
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
	if (mac_init) {
		void *base[AGX_NR_MAC_OBJS] = {
			[AGX_MAC_HWDATA] = mem.hwdata, [AGX_MAC_REGION_C] = mem.region_c,
			[AGX_MAC_EXTRA0] = mem.extra0, [AGX_MAC_STATUS_B] = mem.status_b,
			[AGX_MAC_STATS1] = stats[1], [AGX_MAC_STATS2] = stats[2],
			[AGX_MAC_STATS3] = stats[3],
		};
		size_t size[AGX_NR_MAC_OBJS] = {
			[AGX_MAC_HWDATA] = s->hwdata, [AGX_MAC_REGION_C] = s->region_c,
			[AGX_MAC_EXTRA0] = s->extra0, [AGX_MAC_STATUS_B] = s->status_b,
			[AGX_MAC_STATS1] = AGX_STATS_SIZE, [AGX_MAC_STATS2] = AGX_STATS_SIZE,
			[AGX_MAC_STATS3] = AGX_STATS_SIZE,
		};
		unsigned int n = 0;

		for (i = 0; i < ARRAY_SIZE(agx_mac_words); i++) {
			const struct agx_mac_word *w = &agx_mac_words[i];

			if (w->off + 4 > size[w->obj] || !(mac_init_objs & BIT(w->obj)) ||
			    w->off < mac_init_lo || w->off > mac_init_hi)
				continue;
			*(__le32 *)(base[w->obj] + w->off) = cpu_to_le32(w->val);
			n++;
		}
		dev_info(adev->dev, "init data: %u words set to macOS's values\n", n);
	}
	if (fw_trace) {
		*(__le32 *)mem.status_a = cpu_to_le32(fw_trace);
		adev->trace_hist = devm_kcalloc(adev->dev, AGX_TRACE_HIST, AGX_TRACE_ENTRY,
						GFP_KERNEL);
		dev_info(adev->dev, "firmware KTrace mask %#x\n", fw_trace);
	}
	adev->power = mem.power;
	adev->power_blob.size = s->power;
	adev->status_a = mem.status_a;
	adev->status_b = mem.status_b;
	adev->control_ring = mem.control_ring;
	adev->timestamps_va = va->timestamps;
	return 0;
}

static int agx_build_boot_queue(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_queue_va q = { .uuid = AGX_BOOT_UUID };
	struct agx_wait w = { .stamp_self = 1, .uuid = AGX_BOOT_UUID };
	void *queue, *ring, *jobs, *context, *item, *unused;
	u64 item_va;
	__le64 *items;
	int i, ret;

	ret = agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &queue, &adev->boot_queue) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->boot_pointers, &q.pointers) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_BOOT_RING_ENTRIES * sizeof(u64), &ring, &q.ring) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &jobs, &q.jobs) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &context, &q.context) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &item, &item_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &unused, &w.stamp);
	if (ret)
		return ret;
	q.private = adev->boot_queue + adev->fw->sizes->queue;

	ops->queue_pointers(adev->boot_pointers, AGX_BOOT_RING_ENTRIES, AGX_BOOT_ITEMS);
	ops->queue_jobs(jobs, q.jobs);
	ops->queue_context(context);
	(ops->barrier)(item, &w);
	items = ring;
	for (i = 0; i < AGX_BOOT_ITEMS; i++)
		items[i] = cpu_to_le64(item_va);
	return ops->queue(queue, &q);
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

int agx_reset_work_cursors(struct agx_device *adev)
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
	return 0;
}

static int agx_reset_cursors(struct agx_device *adev)
{
	return agx_reset_work_cursors(adev) ?:
	       agx_set_cursor(adev, AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE, 0) ?:
	       agx_set_cursor(adev, AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE + 8, 0) ?:
	       agx_set_cursor(adev, AGX_CURSOR_TAIL_MMIO + AGX_CURSOR_CONTROL_TAIL, 1);
}

int agx_init(struct agx_device *adev)
{
	struct device *dev = adev->dev;
	struct agx_graph_va va;
	u64 slot_pa = 0, shared_pa = 0;
	ktime_t start;
	int i, ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(AGX_DMA_BITS));
	if (ret)
		return ret;
	agx_uat_init(&adev->uat);
	adev->uat.alloc = agx_table_alloc;
	adev->uat.ctx = adev;
	for (i = 0; i < AGX_NR_ARENAS; i++)
		adev->arena[i] = agx_arenas[i].base;

	ret = agx_borrow_l2(adev) ?:
	      agx_map_positional(adev, &slot_pa, &shared_pa) ?:
	      agx_build_graph(adev, &va) ?:
	      agx_build_boot_queue(adev) ?:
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

static u64 agx_operand_page(unsigned int i)
{
	return AGX_OPERAND_BASE + (u64)(i / AGX_OPERAND_GROUP) * AGX_OPERAND_STRIDE +
	       (u64)(i % AGX_OPERAND_GROUP) * AGX_OPERAND_PAGE;
}

static int agx_build_context1(struct agx_device *adev)
{
	struct resource *r = &adev->region[AGX_REGION_TTBS];
	__le64 *ttbs, *dir;
	unsigned int i;
	int ret;

	ret = agx_space_new(&adev->uat, &adev->ctx1_low, 0, AGX_UAT_TOP_LEVEL) ?:
	      agx_space_new(&adev->uat, &adev->ctx1_high, 0, AGX_UAT_TOP_LEVEL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_DIRECTORY, AGX_DIRECTORY_SIZE,
			   AGX_PROT_GPU_SHARED_RW, (void **)&dir, NULL) ?:
	      agx_alloc_at(adev, &adev->ctx1_low, AGX_OPERAND_TABLE, AGX_OPERAND_TABLE_SIZE,
			   AGX_PROT_GPU_SHARED_RW, NULL, NULL);
	if (ret)
		return ret;
	for (i = 0; i < AGX_OPERAND_GROUPS; i++) {
		ret = agx_alloc_pages(adev, &adev->ctx1_low, agx_operand_page(i * AGX_OPERAND_GROUP),
				      AGX_OPERAND_GROUP_SIZE, AGX_PROT_GPU_SHARED_RW);
		if (ret)
			return ret;
	}
	for (i = 0; i < AGX_OPERAND_GROUPS * AGX_OPERAND_GROUP; i++)
		dir[i] = cpu_to_le64(agx_operand_page(i));

	ttbs = memremap(r->start, resource_size(r), MEMREMAP_WC);
	if (!ttbs)
		return -ENOMEM;
	ttbs[2] = cpu_to_le64(adev->ctx1_low.top_pa | AGX_ASID(1) | 1);
	ttbs[3] = cpu_to_le64(adev->ctx1_high.top_pa | AGX_ASID(1) | 1);
	memunmap(ttbs);
	return 0;
}

static void agx_control_cursors(struct agx_device *adev, u32 *read, u32 *done, u32 *tail)
{
	*read = readl(adev->sgx + AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE);
	*done = readl(adev->sgx + AGX_CURSOR_DONE_MMIO + AGX_CURSOR_CONTROL_DONE + 8);
	*tail = readl(adev->sgx + AGX_CURSOR_TAIL_MMIO + AGX_CURSOR_CONTROL_TAIL);
}

int agx_control(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct device *dev = adev->dev;
	struct agx_flist_va fl = {
		.directory = AGX_DIRECTORY,
		.table = AGX_OPERAND_TABLE,
		.entries = AGX_DIRECTORY_SIZE / sizeof(u64),
		.pages = AGX_OPERAND_GROUPS * 8,
	};
	u64 state_va, ring_va;
	void *flist, *unused;
	u32 read, done, tail;
	ktime_t start;
	int ret;

	ret = agx_build_context1(adev) ?:
	      agx_place(adev, AGX_ARENA_PRIV, AGX_UAT_PAGE, &flist, &fl.flist) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &adev->aux, &fl.aux) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &unused, &state_va) ?:
	      agx_place(adev, AGX_ARENA_RW, AGX_UAT_PAGE, &unused, &ring_va);
	if (ret)
		return ret;

	adev->flist = flist;
	ops->opening_flist(flist, &fl);
	ops->opening_control(adev->control_ring + adev->fw->sizes->control_msg, &fl);
	wmb();

	agx_control_cursors(adev, &read, &done, &tail);
	if (read != 1 || done != 1 || tail != 1) {
		dev_err(dev, "control cursors are %u/%u/%u, not 1/1/1\n", read, done, tail);
		return -EIO;
	}
	writel(3, adev->sgx + AGX_CURSOR_TAIL_MMIO + AGX_CURSOR_CONTROL_TAIL);
	ops->map_notify(adev->status_b, state_va, ring_va);

	wmb();
	dsb(sy);
	__tlbi(aside1os, AGX_ASID(1));
	dsb(sy);
	isb();
	msleep(AGX_CONTROL_SETTLE_MS);

	start = ktime_get();
	ret = agx_doorbell(adev, ops->control_kick());
	if (ret)
		return ret;
	for (;;) {
		agx_control_cursors(adev, &read, &done, &tail);
		if (read == 3 && done == 3 && tail == 3)
			break;
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_CONTROL_TIMEOUT_MS) {
			dev_err(dev, "control cursors stuck at %u/%u/%u\n", read, done, tail);
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	dev_info(dev, "firmware retired the opening controls in %lld ms\n",
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

int agx_control_post(struct agx_device *adev, const void *msg, u32 *target)
{
	const struct agx_fw_sizes *sz = adev->fw->sizes;
	u32 entries = sz->control_ring / sz->control_msg;
	u32 read, done, tail, next;
	int ret;

	mutex_lock(&adev->control_lock);
	agx_control_cursors(adev, &read, &done, &tail);
	next = (tail + 1) % entries;
	if (tail >= entries || read >= entries || done >= entries || next == read || next == done) {
		dev_err(adev->dev, "control ring cursors %u/%u/%u leave no room\n", read, done, tail);
		ret = -EBUSY;
		goto out;
	}
	memcpy(adev->control_ring + tail * sz->control_msg, msg, sz->control_msg);
	wmb();
	writel(next, adev->sgx + AGX_CURSOR_TAIL_MMIO + AGX_CURSOR_CONTROL_TAIL);
	if (target)
		*target = next;
	ret = agx_doorbell(adev, adev->fw->ops->control_kick());
out:
	mutex_unlock(&adev->control_lock);
	return ret;
}

static bool agx_control_reached(u32 cursor, u32 target, u32 entries)
{
	return cursor < entries && (cursor + entries - target) % entries < entries / 2;
}

int agx_control_wait(struct agx_device *adev, u32 target, unsigned int ms)
{
	const struct agx_fw_sizes *sz = adev->fw->sizes;
	u32 entries = sz->control_ring / sz->control_msg, read, done, tail;
	ktime_t start = ktime_get();

	for (;;) {
		agx_control_cursors(adev, &read, &done, &tail);
		if (agx_control_reached(read, target, entries) &&
		    agx_control_reached(done, target, entries))
			return 0;
		if (READ_ONCE(adev->crashed) || ktime_ms_delta(ktime_get(), start) > ms) {
			dev_err(adev->dev, "control ring cursors %u/%u/%u never reached %u\n", read,
				done, tail, target);
			return -ETIMEDOUT;
		}
		usleep_range(200, 500);
	}
}

static void agx_fragment_cursors(struct agx_device *adev, u32 *read, u32 *done, u32 *tail)
{
	u32 off = agx_cursor_done(0, AGX_STAGE_FRAGMENT);

	*read = readl(adev->sgx + AGX_CURSOR_DONE_MMIO + off);
	*done = readl(adev->sgx + AGX_CURSOR_DONE_MMIO + off + 8);
	*tail = readl(adev->sgx + AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(0, AGX_STAGE_FRAGMENT));
}

int agx_flist(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	struct agx_channel_kick kick = {
		.queue = adev->boot_queue,
		.tag = AGX_BOOT_TAG,
		.head = AGX_BOOT_ITEMS,
		.event = 1,
		.stage = AGX_STAGE_FRAGMENT,
		.first = true,
	};
	u32 read, done, tail, cursor, aux;
	ktime_t start;

	ops->status_clear(adev->status_a);
	agx_fragment_cursors(adev, &read, &done, &tail);
	if (read || done || tail) {
		dev_err(adev->dev, "fragment cursors are %u/%u/%u, not zero\n", read, done, tail);
		return -EBUSY;
	}
	ops->channel_msg(adev->work_ring[AGX_STAGE_FRAGMENT], &kick);
	wmb();
	writel(1, adev->sgx + AGX_CURSOR_TAIL_MMIO + agx_cursor_tail(0, AGX_STAGE_FRAGMENT));

	start = ktime_get();
	for (;;) {
		cursor = ops->flist_cursor(adev->flist);
		aux = le32_to_cpu(*(const volatile __le32 *)adev->aux);
		if (cursor == AGX_OPERAND_GROUPS * 8 && aux <= 1)
			break;
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_STEP_TIMEOUT_MS) {
			dev_err(adev->dev, "FList registration stalled at %#x, aux %#x\n", cursor, aux);
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	dev_info(adev->dev, "firmware registered the opening FList in %lld ms\n",
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

int agx_barrier(struct agx_device *adev)
{
	const struct agx_fw_ops *ops = adev->fw->ops;
	u32 read, done, tail, items;
	ktime_t start;
	int ret;

	start = ktime_get();
	ret = agx_doorbell(adev, ops->work_kick(0, AGX_STAGE_FRAGMENT));
	if (ret)
		return ret;
	for (;;) {
		agx_fragment_cursors(adev, &read, &done, &tail);
		items = ops->queue_read(adev->boot_pointers);
		if (read == 1 && done == 1 && items == AGX_BOOT_ITEMS)
			break;
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_STEP_TIMEOUT_MS) {
			dev_err(adev->dev, "barrier stalled: channel %u/%u/%u, items read %u\n",
				read, done, tail, items);
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	dev_info(adev->dev, "firmware retired the first barrier in %lld ms\n",
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}
