// SPDX-License-Identifier: GPL-2.0-only

#include <linux/errno.h>
#include <linux/string.h>
#include <linux/xarray.h>

#include <asm/barrier.h>
#include <asm/tlbflush.h>

#include "agx_uat.h"

#define AGX_UAT_LEAF	2
#define AGX_UAT_OAS	GENMASK_ULL(41, 0)

static const struct {
	u8 shift;
	u16 entries;
} agx_uat_level[] = { { 36, 64 }, { 25, 2048 }, { 14, 2048 } };

void agx_uat_init(struct agx_uat *uat)
{
	mutex_init(&uat->lock);
	xa_init(&uat->tables);
	uat->nr_tables = 0;
	uat->leaf = 0;
}

static u64 *agx_uat_cpu(struct agx_uat *uat, u64 pa)
{
	return xa_untag_pointer(xa_load(&uat->tables, pa / AGX_UAT_PAGE));
}

static int agx_uat_add(struct agx_uat *uat, u64 *cpu, u64 pa, bool borrowed)
{
	int ret;

	if (pa & ~AGX_PTE_ADDR || pa & (AGX_UAT_PAGE - 1))
		return -EINVAL;
	ret = xa_insert(&uat->tables, pa / AGX_UAT_PAGE, xa_tag_pointer(cpu, borrowed), GFP_KERNEL);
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
	if (agx_uat_add(uat, cpu, *pa, false)) {
		if (uat->free)
			uat->free(uat->ctx, cpu, *pa);
		return NULL;
	}
	return cpu;
}

static int agx_uat_walk(struct agx_space *s, u64 va, bool alloc, u64 **pte)
{
	unsigned int level = s->level;
	u64 *table = s->top;
	u64 idx;

	if (va < s->base)
		return -ERANGE;
	idx = (va - s->base) >> agx_uat_level[level].shift;
	if (idx >= agx_uat_level[level].entries)
		return -ERANGE;

	for (; level < AGX_UAT_LEAF; level++) {
		u64 entry = table[idx];
		u64 *next;
		u64 pa;

		if (!entry) {
			if (!alloc)
				return -ENOENT;
			next = agx_uat_new_table(s->uat, &pa);
			if (!next)
				return -ENOMEM;
			table[idx] = pa | AGX_PTE_VALID;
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
	ret = agx_uat_add(uat, cpu, pa, true);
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

	for (off = 0; off < size; off += AGX_UAT_PAGE) {
		u64 *pte;

		ret = agx_uat_walk(s, va + off, true, &pte);
		if (ret)
			return ret;
		if (*pte)
			return -EEXIST;
		*pte = (pa + off) | prot | s->uat->leaf | AGX_PTE_VALID;
	}
	return 0;
}

static int agx_space_unmap_locked(struct agx_space *s, u64 va, u64 size)
{
	u64 off;
	int ret;

	if (!size || (va | size) & (AGX_UAT_PAGE - 1) || va + size < va)
		return -EINVAL;

	for (off = 0; off < size; off += AGX_UAT_PAGE) {
		u64 *pte;

		ret = agx_uat_walk(s, va + off, false, &pte);
		if (ret == -ENOENT)
			continue;
		if (ret)
			return ret;
		*pte = 0;
	}
	return 0;
}

void agx_uat_destroy(struct agx_uat *uat)
{
	unsigned long index;
	void *entry;

	xa_for_each(&uat->tables, index, entry)
		if (!xa_pointer_tag(entry) && uat->free)
			uat->free(uat->ctx, xa_untag_pointer(entry), (u64)index * AGX_UAT_PAGE);
	xa_destroy(&uat->tables);
	uat->nr_tables = 0;
}

static int agx_space_translate_locked(struct agx_space *s, u64 va, u64 *pa)
{
	u64 *pte;
	int ret;

	ret = agx_uat_walk(s, va, false, &pte);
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
