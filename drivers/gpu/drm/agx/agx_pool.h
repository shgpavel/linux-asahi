/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _AGX_POOL_H
#define _AGX_POOL_H

#include <linux/mutex.h>
#include <linux/types.h>

#include "agx_uat.h"

#define AGX_POOL_MIN_BUFFERS	8U
#define AGX_POOL_MAX_BUFFERS	128U
#define AGX_POOL_PAGE		SZ_4K
#define AGX_POOL_BUFFER_PAGES	512U
#define AGX_POOL_BUFFER_SIZE	(AGX_POOL_BUFFER_PAGES * AGX_POOL_PAGE)
#define AGX_POOL_BUFFER_STRIDE	0x208000ULL
#define AGX_POOL_SPAN		(AGX_POOL_MAX_BUFFERS * AGX_POOL_BUFFER_STRIDE)
#define AGX_POOL_ENTRIES	(2 * AGX_POOL_MAX_BUFFERS * AGX_POOL_BUFFER_PAGES)
#define AGX_POOL_DIRECTORY_SIZE	(AGX_POOL_ENTRIES * sizeof(u64))
#define AGX_POOL_ROW_WORDS	8U
#define AGX_POOL_TABLE_SIZE	ALIGN(AGX_POOL_MAX_BUFFERS * AGX_POOL_ROW_WORDS * sizeof(u64), AGX_UAT_PAGE)

struct agx_device;

typedef int (*agx_client_alloc)(void *ctx, u64 va, size_t size, u64 prot, void **cpu);
typedef int (*agx_client_free)(void *ctx, u64 va, size_t size);

struct agx_pool {
	u64 directory_va;
	u64 table_va;
	u64 buffers_va;
	__le64 *directory;
	__le64 *table;
	void *support;
	void *shared_state;
	u64 support_va;
	u64 shared_state_va;
	u32 id;
	u32 initial;
	u32 buffers;
	u32 mapped;
	u32 submitted;
};

int agx_pool_setup(struct agx_device *adev, struct agx_pool *p, agx_client_alloc alloc, void *ctx,
		   u32 buffers);
void agx_pool_drain(struct agx_device *adev, const struct agx_pool *p);
void agx_pool_restart(struct agx_device *adev, struct agx_pool *p);
int agx_pool_reserve(struct agx_device *adev, struct agx_pool *p, agx_client_alloc alloc, void *ctx,
		     struct mutex *lock, u32 frame, u32 threads);
u32 agx_pool_grown(const struct agx_pool *p, u64 *rows);
bool agx_pool_unloaded(struct agx_device *adev, const struct agx_pool *p);
u32 agx_pool_shrink(struct agx_pool *p);
void agx_pool_unmap(const struct agx_pool *p, agx_client_free free, void *ctx, u32 buffers);

#endif
