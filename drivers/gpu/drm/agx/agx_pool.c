// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/string.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_pool.h"

static u64 agx_pool_page(const struct agx_pool *p, u32 i)
{
	return p->buffers_va + i / AGX_POOL_BUFFER_PAGES * AGX_POOL_BUFFER_STRIDE +
	       i % AGX_POOL_BUFFER_PAGES * AGX_POOL_PAGE;
}

static u32 agx_pool_extend(struct agx_pool *p, agx_client_alloc alloc, void *ctx, u32 want)
{
	u32 n;

	for (n = p->mapped; n < want; n++) {
		u64 va = p->buffers_va + n * AGX_POOL_BUFFER_STRIDE;

		if (alloc(ctx, va, AGX_POOL_BUFFER_SIZE, AGX_PROT_GPU_SHARED_RW, NULL))
			break;
		p->table[n * AGX_POOL_ROW_WORDS] = cpu_to_le64(va | (u64)AGX_POOL_BUFFER_PAGES << 52);
	}
	return n;
}

void agx_pool_restart(struct agx_device *adev, struct agx_pool *p)
{
	struct agx_compute_pool d = {
		.directory = p->directory_va,
		.table = p->table_va,
		.shared_state = p->shared_state_va,
		.entries = AGX_POOL_ENTRIES,
		.pages = p->mapped * AGX_POOL_BUFFER_PAGES,
		.buffers = p->mapped,
		.id = p->id,
	};
	u32 i;

	for (i = 0; i < d.pages; i++)
		p->directory[i] = cpu_to_le64(agx_pool_page(p, i));
	memset(p->support, 0, AGX_UAT_PAGE);
	memset(p->shared_state, 0, AGX_UAT_PAGE);
	adev->fw->ops->compute_support(p->support, &d);
	p->buffers = p->mapped;
	p->submitted = 0;
}

int agx_pool_setup(struct agx_device *adev, struct agx_pool *p, agx_client_alloc alloc, void *ctx,
		   u32 buffers)
{
	int ret;

	ret = alloc(ctx, p->directory_va, AGX_POOL_DIRECTORY_SIZE, AGX_PROT_GPU_SHARED_RW,
		    (void **)&p->directory) ?:
	      alloc(ctx, p->table_va, AGX_POOL_TABLE_SIZE, AGX_PROT_GPU_SHARED_RW, (void **)&p->table);
	if (ret)
		return ret;
	p->mapped = agx_pool_extend(p, alloc, ctx, buffers);
	if (p->mapped < buffers)
		return -ENOMEM;
	p->initial = buffers;
	agx_pool_restart(adev, p);
	return 0;
}

int agx_pool_reserve(struct agx_device *adev, struct agx_pool *p, agx_client_alloc alloc, void *ctx,
		     struct mutex *lock, u32 frame, u32 threads)
{
	u32 want = min_t(u64, DIV_ROUND_UP_ULL((u64)frame * threads, AGX_POOL_BUFFER_SIZE),
			 AGX_POOL_MAX_BUFFERS), n;

	if (want <= p->mapped)
		return 0;
	n = agx_pool_extend(p, alloc, ctx, want);
	mutex_lock(lock);
	p->mapped = n;
	if (!p->submitted)
		agx_pool_restart(adev, p);
	mutex_unlock(lock);
	return n < want ? -ENOMEM : 0;
}

u32 agx_pool_grown(const struct agx_pool *p, u64 *rows)
{
	*rows = p->mapped > p->buffers ? p->table_va + p->buffers * AGX_POOL_ROW_WORDS * sizeof(u64) : 0;
	return (p->mapped - p->buffers) * AGX_POOL_ROW_WORDS;
}

bool agx_pool_unloaded(struct agx_device *adev, const struct agx_pool *p)
{
	bool unloaded = adev->fw->ops->pool_unloaded(p->support, p->submitted);

	if (!unloaded)
		dev_dbg(adev->dev, "pool %u: idle, but still loaded after %u works\n", p->id,
			p->submitted);
	return unloaded;
}

void agx_pool_drain(struct agx_device *adev, const struct agx_pool *p)
{
	bool unloaded;

	if (read_poll_timeout(agx_pool_unloaded, unloaded, unloaded || READ_ONCE(adev->wedged), 5,
			      20000, false, adev, p))
		dev_warn_ratelimited(adev->dev, "pool %u: still loaded after its last of %u works\n", p->id,
			 p->submitted);
}

u32 agx_pool_shrink(struct agx_pool *p)
{
	u32 buffers = p->mapped;

	p->mapped = p->initial;
	return buffers;
}

void agx_pool_unmap(const struct agx_pool *p, agx_client_free free, void *ctx, u32 buffers)
{
	if (buffers > p->mapped)
		free(ctx, p->buffers_va + p->mapped * AGX_POOL_BUFFER_STRIDE,
		     (buffers - p->mapped) * AGX_POOL_BUFFER_STRIDE);
}
