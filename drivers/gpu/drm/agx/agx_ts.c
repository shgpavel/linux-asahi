// SPDX-License-Identifier: GPL-2.0-only

#include <linux/dma-resv.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <asm/tlbflush.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>

#include "agx_device.h"
#include "agx_uapi.h"

#define AGX_TS_RETRY_MS	20

static void agx_ts_flush(void)
{
	wmb();
	dsb(sy);
	__tlbi(aside1os, 0);
	dsb(sy);
	isb();
}

static int agx_ts_place(struct agx_device *adev, struct agx_usage *usage, struct agx_ts *ts, u64 range)
{
	u32 others = AGX_TIMESTAMP_SIZE / AGX_TIMESTAMP_SLICE - 1;
	u64 start = 0, end = AGX_TIMESTAMP_SIZE;

	if (usage->user) {
		start = (__kuid_val(usage->user->uid) % others + 1) * AGX_TIMESTAMP_SLICE;
		end = start + AGX_TIMESTAMP_SLICE;
	}
	return drm_mm_insert_node_in_range(&adev->ts_space, &ts->node, range, AGX_UAT_PAGE, 0,
					   start, end, DRM_MM_INSERT_LOW);
}

static int agx_ts_try_bind(struct agx_device *adev, struct agx_usage *usage, struct drm_file *file,
			   u32 handle, u64 offset, u64 range, struct agx_ts **out)
{
	struct sg_dma_page_iter it;
	struct drm_gem_object *obj;
	struct sg_table *sgt;
	struct agx_ts *ts;
	u64 first = offset / AGX_UAT_PAGE, last = (offset + range) / AGX_UAT_PAGE, mapped = 0;
	int ret = 0;

	if (!range || (offset | range) & (AGX_UAT_PAGE - 1) || offset + range < offset)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, handle);
	if (!obj)
		return -ENOENT;
	if (drm_gem_is_imported(obj) || offset + range > obj->size) {
		ret = -EINVAL;
		goto put;
	}
	sgt = agx_gem_pages(obj, usage);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto put;
	}
	ret = agx_charge(usage, AGX_RES_STAMPS, range);
	if (ret)
		goto put;
	ret = agx_charge(usage, AGX_RES_STAMP_COUNT, 1);
	if (ret)
		goto uncharge;
	ts = kzalloc(sizeof(*ts), GFP_KERNEL_ACCOUNT);
	if (!ts) {
		ret = -ENOMEM;
		goto uncharge_count;
	}
	ret = drm_gem_vmap(obj, &ts->map);
	if (ret)
		goto free;
	ts->cpu = ts->map.vaddr + offset;

	mutex_lock(&adev->arena_lock);
	ret = agx_ts_place(adev, usage, ts, range);
	if (ret)
		goto unlock;
	ts->va = AGX_TIMESTAMP_BASE + ts->node.start;
	for_each_sgtable_dma_page(sgt, &it, first) {
		if (first + mapped >= last)
			break;
		ret = agx_space_map(&adev->fw_space, ts->va + mapped * AGX_UAT_PAGE,
				    sg_page_iter_dma_address(&it), AGX_UAT_PAGE,
				    AGX_PROT_FW_SHARED_RW);
		if (ret)
			break;
		mapped++;
	}
	if (!ret && first + mapped != last)
		ret = -EINVAL;
	if (ret) {
		if (mapped) {
			agx_space_unmap(&adev->fw_space, ts->va, mapped * AGX_UAT_PAGE);
			agx_uat_flush_global(ts->va, mapped * AGX_UAT_PAGE);
		}
		drm_mm_remove_node(&ts->node);
		goto unlock;
	}
	mutex_unlock(&adev->arena_lock);
	agx_ts_flush();

	kref_init(&ts->ref);
	kref_get(&usage->ref);
	ts->usage = usage;
	ts->adev = adev;
	ts->obj = obj;
	ts->size = range;
	*out = ts;
	return 0;

unlock:
	mutex_unlock(&adev->arena_lock);
	drm_gem_vunmap(obj, &ts->map);
free:
	kfree(ts);
uncharge_count:
	agx_uncharge(usage, AGX_RES_STAMP_COUNT, 1);
uncharge:
	agx_uncharge(usage, AGX_RES_STAMPS, range);
put:
	drm_gem_object_put(obj);
	return ret;
}

static void agx_ts_unmap(struct agx_ts *ts)
{
	struct agx_device *adev = ts->adev;

	lockdep_assert_held(&adev->arena_lock);
	agx_space_unmap(&adev->fw_space, ts->va, ts->size);
	agx_uat_flush_global(ts->va, ts->size);
	drm_mm_remove_node(&ts->node);
	agx_uncharge(ts->usage, AGX_RES_STAMPS, ts->size);
}

static void agx_ts_free(struct agx_ts *ts)
{
	drm_gem_object_put(ts->obj);
	agx_uncharge(ts->usage, AGX_RES_STAMP_COUNT, 1);
	agx_usage_put(ts->usage);
	kfree(ts);
}

static void agx_ts_reclaim(struct agx_device *adev)
{
	struct agx_ts *ts, *next;

	mutex_lock(&adev->ts_lock);
	llist_for_each_entry_safe(ts, next, llist_del_all(&adev->ts_dead), dead) {
		mutex_lock(&adev->arena_lock);
		agx_ts_unmap(ts);
		mutex_unlock(&adev->arena_lock);
		llist_add(&ts->dead, &adev->ts_unmapped);
	}
	mutex_unlock(&adev->ts_lock);
}

static void agx_ts_work(struct work_struct *work)
{
	struct agx_device *adev = container_of(to_delayed_work(work), struct agx_device, ts_work);
	struct agx_ts *ts, *next;
	bool again = false;

	agx_ts_reclaim(adev);
	llist_for_each_entry_safe(ts, next, llist_del_all(&adev->ts_unmapped), dead) {
		if (!dma_resv_trylock(ts->obj->resv)) {
			llist_add(&ts->dead, &adev->ts_unmapped);
			again = true;
			continue;
		}
		drm_gem_shmem_vunmap_locked(to_drm_gem_shmem_obj(ts->obj), &ts->map);
		dma_resv_unlock(ts->obj->resv);
		agx_ts_free(ts);
		cond_resched();
	}
	if (again)
		queue_delayed_work(adev->release_wq, &adev->ts_work, msecs_to_jiffies(AGX_TS_RETRY_MS));
}

void agx_ts_init(struct agx_device *adev)
{
	mutex_init(&adev->ts_lock);
	init_llist_head(&adev->ts_dead);
	init_llist_head(&adev->ts_unmapped);
	INIT_DELAYED_WORK(&adev->ts_work, agx_ts_work);
}

int agx_ts_bind(struct agx_device *adev, struct agx_usage *usage, struct drm_file *file, u32 handle,
		u64 offset, u64 range, struct agx_ts **out)
{
	int ret = agx_ts_try_bind(adev, usage, file, handle, offset, range, out);

	if (ret != -ENOSPC)
		return ret;
	agx_ts_reclaim(adev);
	mod_delayed_work(adev->release_wq, &adev->ts_work, 0);
	return agx_ts_try_bind(adev, usage, file, handle, offset, range, out);
}

static void agx_ts_release(struct kref *ref)
{
	struct agx_ts *ts = container_of(ref, struct agx_ts, ref);

	mutex_lock(&ts->adev->arena_lock);
	agx_ts_unmap(ts);
	mutex_unlock(&ts->adev->arena_lock);
	drm_gem_vunmap(ts->obj, &ts->map);
	agx_ts_free(ts);
}

static void agx_ts_release_later(struct kref *ref)
{
	struct agx_ts *ts = container_of(ref, struct agx_ts, ref);
	struct agx_device *adev = ts->adev;

	llist_add(&ts->dead, &adev->ts_dead);
	mod_delayed_work(adev->release_wq, &adev->ts_work, 0);
}

void agx_ts_put(struct agx_ts *ts)
{
	if (ts)
		kref_put(&ts->ref, agx_ts_release);
}

void agx_ts_put_later(struct agx_ts *ts)
{
	if (ts)
		kref_put(&ts->ref, agx_ts_release_later);
}
