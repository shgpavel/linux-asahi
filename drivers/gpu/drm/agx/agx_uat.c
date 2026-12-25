// SPDX-License-Identifier: GPL-2.0-only

#include <linux/align.h>
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/xarray.h>

#include <asm/barrier.h>
#include <asm/tlbflush.h>

#include "agx_uat.h"

#define AGX_UAT_LEAF	2
#define AGX_UAT_OAS	GENMASK_ULL(41, 0)
#define AGX_UAT_PTES	(AGX_UAT_PAGE / sizeof(u64))

enum agx_table_kind {
	AGX_TABLE_OWN = 0,
	AGX_TABLE_BORROWED = 1,
	AGX_TABLE_FILL = 3,
};

struct agx_fill {
	struct list_head node;
	u64 *cpu;
	u64 pa;
	unsigned int refs;
};

static const struct {
	u8 shift;
	u16 entries;
} agx_uat_level[] = { { 36, 64 }, { 25, 2048 }, { 14, 2048 } };

void agx_uat_init(struct agx_uat *uat)
{
	mutex_init(&uat->lock);
	xa_init(&uat->tables);
	INIT_LIST_HEAD(&uat->dead);
	uat->nr_tables = 0;
	uat->leaf = 0;
}

static struct agx_fill *agx_uat_fill(struct agx_uat *uat, u64 pa)
{
	void *entry = xa_load(&uat->tables, pa / AGX_UAT_PAGE);

	return xa_pointer_tag(entry) == AGX_TABLE_FILL ? xa_untag_pointer(entry) : NULL;
}

static u64 *agx_uat_cpu(struct agx_uat *uat, u64 pa)
{
	void *entry = xa_load(&uat->tables, pa / AGX_UAT_PAGE);

	if (xa_pointer_tag(entry) == AGX_TABLE_FILL)
		return ((struct agx_fill *)xa_untag_pointer(entry))->cpu;
	return xa_untag_pointer(entry);
}

static int agx_uat_add(struct agx_uat *uat, void *table, u64 pa, enum agx_table_kind kind)
{
	int ret;

	if (pa & ~AGX_PTE_ADDR || pa & (AGX_UAT_PAGE - 1))
		return -EINVAL;
	ret = xa_insert(&uat->tables, pa / AGX_UAT_PAGE, xa_tag_pointer(table, kind), GFP_KERNEL);
	if (ret)
		return ret;
	uat->nr_tables++;
	return 0;
}

static u64 *agx_uat_new_table(struct agx_uat *uat, u64 *pa)
{
	u64 *cpu;

	cpu = uat->alloc(uat->ctx, pa);
	if (!cpu)
		return NULL;
	memset(cpu, 0, AGX_UAT_PAGE);
	if (agx_uat_add(uat, cpu, *pa, AGX_TABLE_OWN)) {
		if (uat->free)
			uat->free(uat->ctx, cpu, *pa);
		return NULL;
	}
	return cpu;
}

static struct agx_fill *agx_uat_new_fill(struct agx_uat *uat, u64 pte)
{
	struct agx_fill *f = kzalloc(sizeof(*f), GFP_KERNEL);
	unsigned int i;

	if (!f)
		return NULL;
	f->cpu = uat->alloc(uat->ctx, &f->pa);
	if (!f->cpu)
		goto err_free;
	for (i = 0; i < AGX_UAT_PTES; i++)
		f->cpu[i] = pte;
	if (agx_uat_add(uat, f, f->pa, AGX_TABLE_FILL))
		goto err_table;
	return f;

err_table:
	if (uat->free)
		uat->free(uat->ctx, f->cpu, f->pa);
err_free:
	kfree(f);
	return NULL;
}

static void agx_uat_fill_put(struct agx_uat *uat, struct agx_fill *f)
{
	if (--f->refs)
		return;
	xa_erase(&uat->tables, f->pa / AGX_UAT_PAGE);
	uat->nr_tables--;
	list_add(&f->node, &uat->dead);
}

static int agx_uat_split(struct agx_uat *uat, u64 *entry, struct agx_fill *f)
{
	u64 *cpu;
	u64 pa;

	cpu = agx_uat_new_table(uat, &pa);
	if (!cpu)
		return -ENOMEM;
	memcpy(cpu, f->cpu, AGX_UAT_PAGE);
	dma_wmb();
	WRITE_ONCE(*entry, pa | AGX_PTE_VALID);
	agx_uat_fill_put(uat, f);
	return 0;
}

static int agx_uat_walk(struct agx_space *s, u64 va, unsigned int last, bool alloc, u64 **pte)
{
	unsigned int level = s->level;
	u64 *table = s->top;
	u64 idx;

	if (va < s->base)
		return -ERANGE;
	idx = (va - s->base) >> agx_uat_level[level].shift;
	if (idx >= agx_uat_level[level].entries)
		return -ERANGE;

	for (; level < last; level++) {
		u64 entry = table[idx];
		u64 *next;
		u64 pa;

		if (!entry) {
			if (!alloc)
				return -ENOENT;
			next = agx_uat_new_table(s->uat, &pa);
			if (!next)
				return -ENOMEM;
			dma_wmb();
			WRITE_ONCE(table[idx], pa | AGX_PTE_VALID);
		} else {
			if ((entry & AGX_PTE_VALID) != AGX_PTE_VALID)
				return -EINVAL;
			next = agx_uat_cpu(s->uat, entry & AGX_PTE_ADDR);
			if (!next)
				return -EEXIST;
		}
		table = next;
		idx = (va >> agx_uat_level[level + 1].shift) &
		      (agx_uat_level[level + 1].entries - 1);
	}
	*pte = &table[idx];
	return 0;
}

static int agx_space_new_locked(struct agx_uat *uat, struct agx_space *s, u64 base,
				unsigned int level)
{
	u64 pa;
	u64 *cpu;

	if (level >= AGX_UAT_LEAF)
		return -EINVAL;
	cpu = agx_uat_new_table(uat, &pa);
	if (!cpu)
		return -ENOMEM;
	s->uat = uat;
	s->top = cpu;
	s->top_pa = pa;
	s->base = base;
	s->level = level;
	return 0;
}

static int agx_space_borrow_locked(struct agx_uat *uat, struct agx_space *s, void *cpu, u64 pa,
				   u64 base, unsigned int level)
{
	int ret;

	if (level >= AGX_UAT_LEAF)
		return -EINVAL;
	ret = agx_uat_add(uat, cpu, pa, AGX_TABLE_BORROWED);
	if (ret)
		return ret;
	s->uat = uat;
	s->top = cpu;
	s->top_pa = pa;
	s->base = base;
	s->level = level;
	return 0;
}

static int agx_space_map_locked(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot)
{
	u64 off;
	int ret;

	if (!size || (va | pa | size) & (AGX_UAT_PAGE - 1) || va + size < va ||
	    (pa + size - 1) & ~AGX_UAT_OAS || prot & (AGX_PTE_ADDR | AGX_PTE_VALID | AGX_PTE_NG))
		return -EINVAL;

	dma_wmb();
	for (off = 0; off < size; off += AGX_UAT_PAGE) {
		u64 *pte;

		ret = agx_uat_walk(s, va + off, AGX_UAT_LEAF, true, &pte);
		if (ret)
			return ret;
		if (*pte)
			return -EEXIST;
		WRITE_ONCE(*pte, (pa + off) | prot | s->uat->leaf | AGX_PTE_VALID);
	}
	return 0;
}

static int agx_space_split_locked(struct agx_space *s, u64 va)
{
	struct agx_fill *f;
	u64 *pte;
	int ret;

	if (IS_ALIGNED(va, AGX_UAT_BLOCK))
		return 0;
	ret = agx_uat_walk(s, va, AGX_UAT_LEAF - 1, false, &pte);
	if (ret == -ENOENT || (!ret && !*pte))
		return 0;
	if (ret)
		return ret;
	f = agx_uat_fill(s->uat, *pte & AGX_PTE_ADDR);
	return f ? agx_uat_split(s->uat, pte, f) : 0;
}

static int agx_space_unmap_locked(struct agx_space *s, u64 va, u64 size)
{
	u64 end = va + size, next;
	int ret;

	if (!size || (va | size) & (AGX_UAT_PAGE - 1) || end < va)
		return -EINVAL;
	ret = agx_space_split_locked(s, va) ?: agx_space_split_locked(s, end);
	if (ret)
		return ret;

	for (; va < end; va = next) {
		struct agx_fill *f;
		u64 *pte;

		next = min(end, ALIGN_DOWN(va, AGX_UAT_BLOCK) + AGX_UAT_BLOCK);
		ret = agx_uat_walk(s, va, AGX_UAT_LEAF - 1, false, &pte);
		if (ret == -ENOENT || (!ret && !*pte))
			continue;
		if (ret)
			return ret;
		f = agx_uat_fill(s->uat, *pte & AGX_PTE_ADDR);
		if (f) {
			WRITE_ONCE(*pte, 0);
			agx_uat_fill_put(s->uat, f);
			continue;
		}
		ret = agx_uat_walk(s, va, AGX_UAT_LEAF, false, &pte);
		if (ret)
			return ret;
		memset64(pte, 0, (next - va) / AGX_UAT_PAGE);
	}
	return 0;
}

static int agx_space_fill_locked(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot)
{
	u64 start = va, end = va + size, value = pa | prot | s->uat->leaf | AGX_PTE_VALID, next;
	struct agx_fill *f = NULL;
	int ret = 0;

	if (!size || (va | pa | size) & (AGX_UAT_PAGE - 1) || end < va || pa & ~AGX_UAT_OAS ||
	    prot & (AGX_PTE_ADDR | AGX_PTE_VALID | AGX_PTE_NG))
		return -EINVAL;

	for (; va < end; va = next) {
		u64 *pte;
		u64 n;

		next = min(end, ALIGN_DOWN(va, AGX_UAT_BLOCK) + AGX_UAT_BLOCK);
		n = (next - va) / AGX_UAT_PAGE;
		ret = agx_uat_walk(s, va, AGX_UAT_LEAF - 1, true, &pte);
		if (ret)
			break;
		if (!*pte && n == AGX_UAT_PTES) {
			if (!f)
				f = agx_uat_new_fill(s->uat, value);
			if (!f) {
				ret = -ENOMEM;
				break;
			}
			f->refs++;
			dma_wmb();
			WRITE_ONCE(*pte, f->pa | AGX_PTE_VALID);
			continue;
		}
		ret = agx_uat_walk(s, va, AGX_UAT_LEAF, true, &pte);
		if (!ret && memchr_inv(pte, 0, n * sizeof(*pte)))
			ret = -EEXIST;
		if (ret)
			break;
		dma_wmb();
		memset64(pte, value, n);
	}
	if (ret && va > start)
		agx_space_unmap_locked(s, start, va - start);
	return ret;
}

void agx_uat_take_dead(struct agx_uat *uat, struct list_head *dead)
{
	mutex_lock(&uat->lock);
	list_splice_init(&uat->dead, dead);
	mutex_unlock(&uat->lock);
}

void agx_uat_free_dead(struct agx_uat *uat, struct list_head *dead)
{
	struct agx_fill *f, *next;

	list_for_each_entry_safe(f, next, dead, node) {
		if (uat->free)
			uat->free(uat->ctx, f->cpu, f->pa);
		kfree(f);
	}
}

void agx_uat_destroy(struct agx_uat *uat)
{
	unsigned long index;
	void *entry;

	xa_for_each(&uat->tables, index, entry) {
		if (xa_pointer_tag(entry) == AGX_TABLE_FILL)
			list_add(&((struct agx_fill *)xa_untag_pointer(entry))->node, &uat->dead);
		else if (xa_pointer_tag(entry) == AGX_TABLE_OWN && uat->free)
			uat->free(uat->ctx, xa_untag_pointer(entry), (u64)index * AGX_UAT_PAGE);
	}
	agx_uat_free_dead(uat, &uat->dead);
	INIT_LIST_HEAD(&uat->dead);
	xa_destroy(&uat->tables);
	uat->nr_tables = 0;
}

static int agx_space_translate_locked(struct agx_space *s, u64 va, u64 *pa)
{
	u64 *pte;
	int ret;

	ret = agx_uat_walk(s, va, AGX_UAT_LEAF, false, &pte);
	if (ret)
		return ret;
	if ((*pte & AGX_PTE_VALID) != AGX_PTE_VALID)
		return -ENOENT;
	*pa = (*pte & AGX_PTE_ADDR) | (va & (AGX_UAT_PAGE - 1));
	return 0;
}

int agx_space_new(struct agx_uat *uat, struct agx_space *s, u64 base, unsigned int level)
{
	int ret;

	mutex_lock(&uat->lock);
	ret = agx_space_new_locked(uat, s, base, level);
	mutex_unlock(&uat->lock);
	return ret;
}

int agx_space_borrow(struct agx_uat *uat, struct agx_space *s, void *cpu, u64 pa, u64 base,
		     unsigned int level)
{
	int ret;

	mutex_lock(&uat->lock);
	ret = agx_space_borrow_locked(uat, s, cpu, pa, base, level);
	mutex_unlock(&uat->lock);
	return ret;
}

int agx_space_map(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot)
{
	int ret;

	mutex_lock(&s->uat->lock);
	ret = agx_space_map_locked(s, va, pa, size, prot);
	mutex_unlock(&s->uat->lock);
	return ret;
}

int agx_space_fill(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot)
{
	int ret;

	mutex_lock(&s->uat->lock);
	ret = agx_space_fill_locked(s, va, pa, size, prot);
	mutex_unlock(&s->uat->lock);
	return ret;
}

int agx_space_unmap(struct agx_space *s, u64 va, u64 size)
{
	int ret;

	mutex_lock(&s->uat->lock);
	ret = agx_space_unmap_locked(s, va, size);
	mutex_unlock(&s->uat->lock);
	return ret;
}

int agx_space_translate(struct agx_space *s, u64 va, u64 *pa)
{
	int ret;

	mutex_lock(&s->uat->lock);
	ret = agx_space_translate_locked(s, va, pa);
	mutex_unlock(&s->uat->lock);
	return ret;
}

void agx_uat_flush_global(u64 va, u64 size)
{
	u64 off;

	wmb();
	dsb(sy);
	for (off = 0; off < size; off += AGX_UAT_PAGE)
		__tlbi(vaae1os, ((va + off) >> 12) & GENMASK_ULL(43, 0));
	dsb(sy);
	isb();
}
