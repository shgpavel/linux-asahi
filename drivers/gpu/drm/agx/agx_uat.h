/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_UAT_H__
#define __AGX_UAT_H__

#include <linux/bits.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/xarray.h>

#define AGX_UAT_PAGE		0x4000ULL
#define AGX_UAT_BLOCK	BIT_ULL(25)
#define AGX_UAT_TOP_LEVEL	0
#define AGX_UAT_MID_LEVEL	1

#define AGX_PTE_VALID		3ULL
#define AGX_PTE_CACHED		(0ULL << 2)
#define AGX_PTE_DEVICE		(1ULL << 2)
#define AGX_PTE_UNCACHED	(2ULL << 2)
#define AGX_PTE_AP_FW		(1ULL << 6)
#define AGX_PTE_AP_GPU		(2ULL << 6)
#define AGX_PTE_AF		BIT_ULL(10)
#define AGX_PTE_NG		BIT_ULL(11)
#define AGX_PTE_PXN		BIT_ULL(53)
#define AGX_PTE_UXN		BIT_ULL(54)
#define AGX_PTE_GPU		BIT_ULL(55)
#define AGX_PTE_ADDR		GENMASK_ULL(41, 14)
#define AGX_ASID(n)		((u64)(n) << 48)

#define AGX_PROT_FW_RO		(AGX_PTE_AP_FW | AGX_PTE_GPU | AGX_PTE_AF)
#define AGX_PROT_FW_RW		(AGX_PROT_FW_RO | AGX_PTE_UXN)
#define AGX_PROT_GPU_RO		(AGX_PTE_AP_GPU | AGX_PTE_GPU | AGX_PTE_AF)
#define AGX_PROT_GPU_RW		(AGX_PROT_GPU_RO | AGX_PTE_UXN)

#define AGX_PROT_FW_PRIV_RW	(AGX_PROT_FW_RW | AGX_PTE_CACHED)
#define AGX_PROT_FW_SHARED_RO	(AGX_PROT_FW_RO | AGX_PTE_UNCACHED)
#define AGX_PROT_FW_SHARED_RW	(AGX_PROT_FW_RW | AGX_PTE_UNCACHED)
#define AGX_PROT_FW_MMIO_RO	(AGX_PROT_FW_RO | AGX_PTE_DEVICE)
#define AGX_PROT_FW_MMIO_RW	(AGX_PROT_FW_RW | AGX_PTE_DEVICE)
#define AGX_PROT_GPU_SHARED_RO	(AGX_PROT_GPU_RO | AGX_PTE_UNCACHED)
#define AGX_PROT_GPU_SHARED_RW	(AGX_PROT_GPU_RW | AGX_PTE_UNCACHED)

struct agx_uat {
	void *(*alloc)(void *ctx, u64 *pa);
	void (*free)(void *ctx, void *cpu, u64 pa);
	void *ctx;
	u64 leaf;
	struct xarray tables;
	struct list_head dead;
	unsigned int nr_tables;
	struct mutex lock;
};

struct agx_space {
	struct agx_uat *uat;
	u64 *top;
	u64 top_pa;
	u64 base;
	unsigned int level;
};

int agx_space_new(struct agx_uat *uat, struct agx_space *s, u64 base, unsigned int level);
int agx_space_borrow(struct agx_uat *uat, struct agx_space *s, void *cpu, u64 pa, u64 base,
		     unsigned int level);
int agx_space_map(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot);
int agx_space_fill(struct agx_space *s, u64 va, u64 pa, u64 size, u64 prot);
int agx_space_unmap(struct agx_space *s, u64 va, u64 size);
void agx_uat_init(struct agx_uat *uat);
void agx_uat_flush_global(u64 va, u64 size);
void agx_uat_take_dead(struct agx_uat *uat, struct list_head *dead);
void agx_uat_free_dead(struct agx_uat *uat, struct list_head *dead);
void agx_uat_destroy(struct agx_uat *uat);
int agx_space_translate(struct agx_space *s, u64 va, u64 *pa);

#endif
