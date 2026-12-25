// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitops.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/dma-mapping.h>
#include <linux/interval_tree.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <asm/tlbflush.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_device.h"
#include "agx_render.h"
#include "agx_uapi.h"

#define AGX_VM_START		0x4000ULL
#define AGX_VM_END		0x3ffffff8000ULL
#define AGX_VM_TABLES		8
#define AGX_VM_TABLE_L1		SZ_64G

struct agx_alloc {
	struct list_head node;
	u64 va;
	size_t size;
	struct agx_backing *backing;
};

struct agx_mapping {
	struct list_head node;
	struct drm_gem_object *obj;
	struct dma_fence *closing;
	struct interval_tree_node range;
	u64 va;
	u64 size;
};

static void *agx_vm_table_alloc(void *ctx, u64 *pa)
{
	struct agx_vm *vm = ctx;
	dma_addr_t dma;
	void *cpu;

	if (agx_charge(vm->usage, AGX_RES_MEMORY, AGX_UAT_PAGE))
		return NULL;
	cpu = dma_alloc_coherent(vm->adev->dev, AGX_UAT_PAGE, &dma, GFP_KERNEL);
	if (!cpu)
		agx_uncharge(vm->usage, AGX_RES_MEMORY, AGX_UAT_PAGE);
	*pa = dma;
	return cpu;
}

static void agx_vm_table_free(void *ctx, void *cpu, u64 pa)
{
	struct agx_vm *vm = ctx;

	dma_free_coherent(vm->adev->dev, AGX_UAT_PAGE, cpu, pa);
	agx_uncharge(vm->usage, AGX_RES_MEMORY, AGX_UAT_PAGE);
}

static void agx_vm_flush(struct agx_vm *vm)
{
	LIST_HEAD(dead);

	agx_uat_take_dead(&vm->uat, &dead);
	wmb();
	dsb(sy);
	if (vm->slot) {
		__tlbi(aside1os, AGX_ASID(vm->slot));
		dsb(sy);
		isb();
	}
	agx_uat_free_dead(&vm->uat, &dead);
}

static struct agx_backing *agx_vm_backing(struct agx_vm *vm, size_t size)
{
	struct agx_backing *b;

	if (!agx_room_take(vm->usage, size))
		return NULL;
	if (agx_charge(vm->usage, AGX_RES_MEMORY, size)) {
		agx_room_give(vm->usage, size);
		return NULL;
	}
	b = agx_backing_alloc(vm->adev, size);
	if (!b)
		agx_uncharge(vm->usage, AGX_RES_MEMORY, size);
	agx_room_give(vm->usage, size);
	return b;
}

static void agx_vm_backing_free(struct agx_vm *vm, struct agx_alloc *a)
{
	agx_backing_free(vm->adev, a->backing);
	agx_uncharge(vm->usage, AGX_RES_MEMORY, a->size);
	kfree(a);
}

static int agx_vm_alloc_one(struct agx_vm *vm, u64 va, size_t size, u64 prot, void **cpu)
{
	struct agx_alloc *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->size = ALIGN(size, AGX_UAT_PAGE);
	a->va = va;
	a->backing = agx_vm_backing(vm, a->size);
	if (!a->backing) {
		kfree(a);
		return -ENOMEM;
	}
	ret = agx_backing_map(&vm->low, va, a->backing, 0, a->size, prot);
	if (ret) {
		agx_vm_flush(vm);
		agx_vm_backing_free(vm, a);
		return ret;
	}
	ret = xa_insert(&vm->allocs, va / AGX_UAT_PAGE, a, GFP_KERNEL);
	if (ret) {
		agx_space_unmap(&vm->low, va, a->size);
		agx_vm_flush(vm);
		agx_vm_backing_free(vm, a);
		return ret;
	}
	vm->owned += a->size;
	if (cpu)
		*cpu = a->backing->cpu;
	return 0;
}

int agx_vm_unalloc(void *ctx, u64 va, size_t size)
{
	struct agx_vm *vm = ctx;
	struct agx_alloc *a, *at;
	unsigned long page;
	LIST_HEAD(gone);

	xa_for_each_range(&vm->allocs, page, a, DIV_ROUND_UP(va, AGX_UAT_PAGE),
			  (va + size - 1) / AGX_UAT_PAGE) {
		if (a->va + a->size > va + size)
			continue;
		xa_erase(&vm->allocs, page);
		agx_space_unmap(&vm->low, a->va, a->size);
		vm->owned -= a->size;
		list_add(&a->node, &gone);
	}
	if (list_empty(&gone))
		return 0;
	agx_vm_flush(vm);
	list_for_each_entry_safe(a, at, &gone, node)
		agx_vm_backing_free(vm, a);
	return 0;
}

int agx_vm_alloc(void *ctx, u64 va, size_t size, u64 prot, void **cpu)
{
	struct agx_vm *vm = ctx;
	size_t off;
	int ret;

	if (cpu)
		return agx_vm_alloc_one(vm, va, size, prot, cpu);
	for (off = 0; off < size; off += AGX_UAT_PAGE) {
		ret = agx_vm_alloc_one(vm, va + off, AGX_UAT_PAGE, prot, NULL);
		if (ret) {
			if (off)
				agx_vm_unalloc(vm, va, off);
			return ret;
		}
	}
	return 0;
}

int agx_pool_id_get(struct agx_device *adev)
{
	unsigned int id;

	mutex_lock(&adev->arena_lock);
	id = find_next_zero_bit(adev->pool_ids, AGX_LAST_POOL_ID, AGX_FIRST_POOL_ID);
	if (id < AGX_LAST_POOL_ID)
		set_bit(id, adev->pool_ids);
	mutex_unlock(&adev->arena_lock);
	return id < AGX_LAST_POOL_ID ? id : -ENOSPC;
}

void agx_pool_id_put(struct agx_device *adev, u32 id)
{
	mutex_lock(&adev->arena_lock);
	clear_bit(id, adev->pool_ids);
	mutex_unlock(&adev->arena_lock);
}

static bool agx_vm_grown(const struct agx_vm *vm)
{
	return (vm->rctx && agx_rctx_grown(vm->rctx)) ||
	       (vm->pool_id && vm->pool.mapped > vm->pool.initial);
}

static void agx_vm_trim_after(struct agx_vm *vm, unsigned long delay)
{
	if (READ_ONCE(agx_shrink_ms) && agx_vm_grown(vm))
		queue_delayed_work(system_dfl_wq, &vm->trim, delay);
}

static void agx_vm_trim(struct work_struct *work)
{
	struct agx_vm *vm = container_of(to_delayed_work(work), struct agx_vm, trim);
	unsigned long wait = msecs_to_jiffies(READ_ONCE(agx_shrink_ms)), idle, left = wait;

	mutex_lock(&vm->lock);
	if (wait && !atomic_read(&vm->busy)) {
		idle = jiffies - READ_ONCE(vm->idle_since);
		if (idle < wait) {
			left = wait - idle;
		} else {
			if (vm->rctx && agx_rctx_grown(vm->rctx))
				agx_rctx_shrink(vm->adev, vm->rctx);
			if (vm->pool_id && vm->pool.mapped > vm->pool.initial)
				agx_cdm_pool_shrink(vm->adev, &vm->pool, agx_vm_unalloc, vm);
		}
	}
	agx_vm_trim_after(vm, left);
	mutex_unlock(&vm->lock);
}

void agx_vm_reserve(struct agx_vm *vm, u32 frame)
{
	if (!vm->rctx)
		return;
	agx_rctx_reserve(vm->adev, vm->rctx, frame);
	agx_vm_trim_after(vm, msecs_to_jiffies(READ_ONCE(agx_shrink_ms)));
}

static void agx_vm_topup(struct work_struct *work)
{
	struct agx_vm *vm = container_of(work, struct agx_vm, topup);

	mutex_lock(&vm->lock);
	agx_vm_reserve(vm, 0);
	mutex_unlock(&vm->lock);
	agx_vm_put(vm);
}

static void agx_vm_reserve_wanted(void *ctx)
{
	struct agx_vm *vm = ctx;

	if (kref_get_unless_zero(&vm->ref) && !queue_work(system_dfl_wq, &vm->topup))
		agx_vm_put(vm);
}

static bool agx_vm_hold(void *ctx)
{
	struct agx_vm *vm = ctx;

	return kref_get_unless_zero(&vm->ref);
}

static void agx_vm_reserve_held(void *ctx)
{
	struct agx_vm *vm = ctx;

	mutex_lock(&vm->lock);
	agx_vm_reserve(vm, 0);
	mutex_unlock(&vm->lock);
	agx_vm_put(vm);
}

int agx_vm_compute(struct agx_vm *vm, u32 frame)
{
	struct agx_device *adev = vm->adev;
	int id, ret;

	if (!vm->pool_id) {
		id = agx_pool_id_get(adev);
		if (id < 0)
			return id;
		ret = agx_cdm_pool_init(adev, &vm->pool, agx_vm_alloc, vm, id);
		if (ret) {
			agx_vm_unalloc(vm, AGX_CDM_DIRECTORY,
				       AGX_CDM_BUFFERS + AGX_POOL_SPAN - AGX_CDM_DIRECTORY);
			agx_pool_id_put(adev, id);
			return ret;
		}
		agx_vm_flush(vm);
		vm->pool_id = id;
	}
	ret = agx_pool_reserve(adev, &vm->pool, agx_vm_alloc, vm, &adev->cdm_lock, frame,
			       max(READ_ONCE(agx_scratch_threads), AGX_CDM_THREADS));
	agx_vm_trim_after(vm, msecs_to_jiffies(READ_ONCE(agx_shrink_ms)));
	return ret;
}

int agx_vm_render(struct agx_vm *vm, struct agx_rctx **out)
{
	struct agx_rctx *c;
	int id, ret;

	if (vm->rctx) {
		*out = vm->rctx;
		return 0;
	}
	if (vm->kernel_start < AGX_RENDER_RESERVED_END || vm->kernel_start % AGX_TVB_ID_UNIT ||
	    vm->kernel_start + AGX_RENDER_PRIVATE_SIZE > AGX_CONTEXT_BASE + AGX_RENDER_SPAN ||
	    vm->kernel_start + AGX_RENDER_PRIVATE_SIZE > vm->kernel_end)
		return -EOPNOTSUPP;
	c = kzalloc(sizeof(*c), GFP_KERNEL_ACCOUNT);
	if (!c)
		return -ENOMEM;
	id = agx_pool_id_get(vm->adev);
	if (id < 0) {
		kfree(c);
		return id;
	}
	ret = agx_rctx_init(vm->adev, c, &vm->low, agx_vm_alloc, vm, vm->kernel_start,
			    min(vm->kernel_end, AGX_CONTEXT_BASE + AGX_RENDER_SPAN), vm->slot, id);
	if (ret) {
		agx_vm_unalloc(vm, AGX_RENDER_RESERVED,
			       AGX_RENDER_RESERVED_END - AGX_RENDER_RESERVED);
		agx_vm_unalloc(vm, vm->kernel_start, vm->kernel_end - vm->kernel_start);
		agx_vm_unalloc(vm, AGX_RP_BUFFERS, AGX_POOL_SPAN);
		agx_pool_id_put(vm->adev, id);
		kfree(c);
		return ret;
	}
	c->reserve_wanted = agx_vm_reserve_wanted;
	c->hold = agx_vm_hold;
	c->reserve_held = agx_vm_reserve_held;
	c->free = agx_vm_unalloc;
	vm->rctx = c;
	*out = c;
	return 0;
}

int agx_vm_client(struct agx_vm *vm, u64 *va)
{
	unsigned long slot = find_first_zero_bit(vm->clients, AGX_CLIENT_SLOTS);

	if (slot >= AGX_CLIENT_SLOTS)
		return -ENOSPC;
	set_bit(slot, vm->clients);
	*va = AGX_CLIENT_BASE + (u64)slot * AGX_CLIENT_STRIDE;
	return 0;
}

void agx_vm_client_put(struct agx_vm *vm, u64 va)
{
	agx_vm_unalloc(vm, va, AGX_CLIENT_STRIDE);
	clear_bit((va - AGX_CLIENT_BASE) / AGX_CLIENT_STRIDE, vm->clients);
}

void agx_vm_memory(struct agx_vm *vm, u64 *owned, u64 *mapped)
{
	struct agx_mapping *m;

	mutex_lock(&vm->lock);
	*owned += vm->owned;
	list_for_each_entry(m, &vm->maps, node)
		*mapped += m->size;
	mutex_unlock(&vm->lock);
}

static struct agx_mapping *agx_mapping_new(struct agx_vm *vm)
{
	struct agx_mapping *m;

	if (agx_charge(vm->usage, AGX_RES_MEMORY, sizeof(*m)))
		return NULL;
	m = kzalloc(sizeof(*m), GFP_KERNEL_ACCOUNT);
	if (!m)
		agx_uncharge(vm->usage, AGX_RES_MEMORY, sizeof(*m));
	return m;
}

static void agx_mapping_free(struct agx_vm *vm, struct agx_mapping *m)
{
	if (!m)
		return;
	kfree(m);
	agx_uncharge(vm->usage, AGX_RES_MEMORY, sizeof(*m));
}

static void agx_mapping_place(struct agx_vm *vm, struct agx_mapping *m, u64 va, u64 size)
{
	m->va = va;
	m->size = size;
	m->range.start = va;
	m->range.last = va + size - 1;
	interval_tree_insert(&m->range, &vm->tree);
}

static void agx_vm_maps_put(struct agx_vm *vm, struct list_head *maps)
{
	struct agx_mapping *m, *mt;

	list_for_each_entry_safe(m, mt, maps, node) {
		dma_fence_put(m->closing);
		drm_gem_object_put(m->obj);
		agx_mapping_free(vm, m);
	}
}

static struct dma_fence *agx_vm_reap_closed(struct agx_vm *vm)
{
	struct agx_mapping *m, *mt;
	struct dma_fence *wait = NULL;
	LIST_HEAD(gone);

	mutex_lock(&vm->lock);
	list_for_each_entry_safe(m, mt, &vm->maps, node) {
		if (!m->closing)
			continue;
		if (!dma_fence_is_signaled(m->closing)) {
			if (!wait)
				wait = dma_fence_get(m->closing);
			continue;
		}
		if (!agx_space_unmap(&vm->low, m->va, m->size)) {
			interval_tree_remove(&m->range, &vm->tree);
			list_move(&m->node, &gone);
		}
	}
	if (!list_empty(&gone))
		agx_vm_flush(vm);
	mutex_unlock(&vm->lock);
	agx_vm_maps_put(vm, &gone);
	return wait;
}

static void agx_vm_reap(struct work_struct *work)
{
	struct agx_vm *vm = container_of(work, struct agx_vm, reap);
	struct dma_fence *wait;

	while ((wait = agx_vm_reap_closed(vm))) {
		dma_fence_wait(wait, false);
		dma_fence_put(wait);
	}
	agx_vm_put(vm);
}

static struct dma_fence *agx_vm_last(struct agx_vm *vm)
{
	struct dma_fence *all = dma_fence_get_stub(), *merged;
	struct agx_device *adev = vm->adev;
	struct agx_queue *q;
	unsigned int i;

	mutex_lock(&adev->queues_lock);
	list_for_each_entry(q, &adev->queues, node) {
		if (q->vm != vm)
			continue;
		mutex_lock(&q->submit_lock);
		for (i = 0; all && i < ARRAY_SIZE(q->last); i++) {
			if (!q->last[i])
				continue;
			merged = dma_fence_unwrap_merge(all, q->last[i]);
			dma_fence_put(all);
			all = merged;
		}
		mutex_unlock(&q->submit_lock);
		if (!all)
			break;
	}
	mutex_unlock(&adev->queues_lock);
	return all;
}

void agx_vm_close(struct agx_vm *vm, struct drm_gem_object *obj)
{
	struct dma_fence *fence = agx_vm_last(vm), *wait;
	struct agx_mapping *m;

	if (!fence)
		return;
	mutex_lock(&vm->lock);
	list_for_each_entry(m, &vm->maps, node)
		if (m->obj == obj && !m->closing)
			m->closing = dma_fence_get(fence);
	mutex_unlock(&vm->lock);
	dma_fence_put(fence);

	wait = agx_vm_reap_closed(vm);
	if (!wait)
		return;
	dma_fence_put(wait);
	kref_get(&vm->ref);
	if (!queue_work(system_dfl_wq, &vm->reap))
		agx_vm_put(vm);
}

static void agx_vm_ttb(struct agx_vm *vm, bool on)
{
	__le64 *ttbs = vm->adev->ttbs;

	ttbs[2 * vm->slot] = cpu_to_le64(on ? vm->low.top_pa | AGX_ASID(vm->slot) | 1 : 0);
	ttbs[2 * vm->slot + 1] = cpu_to_le64(on ? vm->high.top_pa | AGX_ASID(vm->slot) | 1 : 0);
	agx_vm_flush(vm);
}

static void agx_vm_free(struct agx_vm *vm)
{
	struct agx_alloc *a;
	unsigned long page;

	if (vm->rctx)
		agx_rctx_fini(vm->adev, vm->rctx);
	if (vm->pool_id)
		agx_cdm_pool_fini(vm->adev, &vm->pool);
	agx_vm_maps_put(vm, &vm->maps);
	xa_for_each(&vm->allocs, page, a)
		agx_vm_backing_free(vm, a);
	xa_destroy(&vm->allocs);
	if (vm->rctx) {
		agx_pool_id_put(vm->adev, vm->rctx->id);
		kfree(vm->rctx);
	}
	if (vm->pool_id)
		agx_pool_id_put(vm->adev, vm->pool_id);
	if (vm->slot >= AGX_VM_FIRST_SLOT) {
		mutex_lock(&vm->adev->arena_lock);
		clear_bit(vm->slot, &vm->adev->vm_slots);
		mutex_unlock(&vm->adev->arena_lock);
	}
	agx_uat_destroy(&vm->uat);
	agx_uncharge(vm->usage, AGX_RES_SPACES, 1);
	agx_usage_put(vm->usage);
	mutex_destroy(&vm->lock);
	kfree(vm);
}

struct agx_vm *agx_vm_create(struct agx_device *adev, struct agx_usage *usage, u64 kernel_start,
			     u64 kernel_end)
{
	struct agx_vm *vm;
	int ret;

	if ((kernel_start | kernel_end) & (AGX_UAT_PAGE - 1) || kernel_start < AGX_VM_START ||
	    kernel_end > AGX_VM_END || kernel_end <= kernel_start ||
	    kernel_end - kernel_start < AGX_VM_KERNEL_MIN ||
	    (kernel_start < AGX_POOL_END && kernel_end > AGX_POOL_START))
		return ERR_PTR(-EINVAL);

	ret = agx_charge(usage, AGX_RES_SPACES, 1);
	if (ret)
		return ERR_PTR(ret);
	vm = kzalloc(sizeof(*vm), GFP_KERNEL_ACCOUNT);
	if (!vm) {
		agx_uncharge(usage, AGX_RES_SPACES, 1);
		return ERR_PTR(-ENOMEM);
	}
	kref_get(&usage->ref);
	vm->usage = usage;
	kref_init(&vm->ref);
	mutex_init(&vm->lock);
	xa_init(&vm->allocs);
	INIT_LIST_HEAD(&vm->maps);
	vm->tree = RB_ROOT_CACHED;
	init_waitqueue_head(&vm->idle);
	INIT_WORK(&vm->topup, agx_vm_topup);
	INIT_WORK(&vm->reap, agx_vm_reap);
	INIT_DELAYED_WORK(&vm->trim, agx_vm_trim);
	vm->adev = adev;
	vm->kernel_start = kernel_start;
	vm->kernel_end = kernel_end;
	agx_uat_init(&vm->uat);
	vm->uat.leaf = AGX_PTE_NG;
	vm->uat.alloc = agx_vm_table_alloc;
	vm->uat.free = agx_vm_table_free;
	vm->uat.ctx = vm;

	ret = agx_space_new(&vm->uat, &vm->low, 0, AGX_UAT_TOP_LEVEL) ?:
	      agx_space_new(&vm->uat, &vm->high, 0, AGX_UAT_TOP_LEVEL);
	if (ret) {
		agx_vm_free(vm);
		return ERR_PTR(ret);
	}
	return vm;
}

int agx_vm_activate(struct agx_vm *vm)
{
	struct agx_device *adev = vm->adev;
	unsigned int slot;

	if (vm->slot)
		return 0;
	mutex_lock(&adev->arena_lock);
	slot = find_next_zero_bit(&adev->vm_slots, AGX_VM_LAST_SLOT + 1, AGX_VM_FIRST_SLOT);
	if (slot <= AGX_VM_LAST_SLOT)
		set_bit(slot, &adev->vm_slots);
	mutex_unlock(&adev->arena_lock);
	if (slot > AGX_VM_LAST_SLOT)
		return -ENOSPC;
	vm->slot = slot;
	agx_vm_ttb(vm, true);
	return 0;
}

static void agx_vm_release(struct kref *ref)
{
	struct agx_vm *vm = container_of(ref, struct agx_vm, ref);

	cancel_delayed_work_sync(&vm->trim);
	if (vm->rctx)
		agx_pool_drain(vm->adev, &vm->rctx->pool);
	if (vm->pool_id)
		agx_pool_drain(vm->adev, &vm->pool);
	if (vm->slot)
		agx_vm_ttb(vm, false);
	agx_vm_free(vm);
}

void agx_vm_put(struct agx_vm *vm)
{
	kref_put(&vm->ref, agx_vm_release);
}

static bool agx_vm_reserved(struct agx_vm *vm, u64 addr, u64 end)
{
	return addr < AGX_VM_START || end > AGX_VM_END ||
	       (addr < vm->kernel_end && end > vm->kernel_start) ||
	       (addr < AGX_POOL_END && end > AGX_POOL_START) ||
	       (addr < AGX_RENDER_RESERVED_END && end > AGX_RENDER_RESERVED);
}

static int agx_vm_clear(struct agx_vm *vm, u64 addr, u64 end)
{
	struct interval_tree_node *range = interval_tree_iter_first(&vm->tree, addr, end - 1);
	struct agx_mapping *spare;
	LIST_HEAD(gone);
	int ret = 0;

	if (!range)
		return 0;
	spare = agx_mapping_new(vm);
	if (!spare)
		return -ENOMEM;

	for (; range; range = interval_tree_iter_first(&vm->tree, addr, end - 1)) {
		struct agx_mapping *m = container_of(range, struct agx_mapping, range);
		u64 va = m->va, m_end = va + m->size;
		u64 lo = max(va, addr), hi = min(m_end, end);

		ret = agx_space_unmap(&vm->low, lo, hi - lo);
		if (ret)
			break;
		interval_tree_remove(range, &vm->tree);
		if (va < addr && m_end > end) {
			spare->obj = m->obj;
			spare->closing = dma_fence_get(m->closing);
			drm_gem_object_get(m->obj);
			agx_mapping_place(vm, spare, end, m_end - end);
			list_add(&spare->node, &vm->maps);
			spare = NULL;
			agx_mapping_place(vm, m, va, addr - va);
		} else if (va < addr) {
			agx_mapping_place(vm, m, va, addr - va);
		} else if (m_end > end) {
			agx_mapping_place(vm, m, end, m_end - end);
		} else {
			list_move(&m->node, &gone);
		}
	}
	agx_mapping_free(vm, spare);
	agx_vm_flush(vm);
	agx_vm_maps_put(vm, &gone);
	return ret;
}

static int agx_vm_map_single(struct agx_vm *vm, struct sg_table *sgt, u64 offset, u64 range,
			     u64 addr, u64 prot)
{
	struct sg_dma_page_iter it;

	for_each_sgtable_dma_page(sgt, &it, offset / AGX_UAT_PAGE)
		return agx_space_fill(&vm->low, addr, sg_page_iter_dma_address(&it), range, prot);
	return -EINVAL;
}

static int agx_vm_map(struct agx_vm *vm, struct drm_gem_object *obj, struct sg_table *sgt,
		      u64 offset, u64 range, u64 addr, u64 prot, bool single)
{
	struct sg_dma_page_iter it;
	struct agx_mapping *m;
	u64 first = offset / AGX_UAT_PAGE, last = (offset + range) / AGX_UAT_PAGE;
	u64 mapped = 0;
	int ret = 0;

	m = agx_mapping_new(vm);
	if (!m)
		return -ENOMEM;

	if (single) {
		ret = agx_vm_map_single(vm, sgt, offset, range, addr, prot);
		if (ret)
			goto fail;
		goto done;
	}
	for_each_sgtable_dma_page(sgt, &it, first) {
		if (first + mapped >= last)
			break;
		ret = agx_space_map(&vm->low, addr + mapped * AGX_UAT_PAGE,
				    sg_page_iter_dma_address(&it), AGX_UAT_PAGE, prot);
		if (ret)
			break;
		mapped++;
	}
	if (!ret && first + mapped != last)
		ret = -EINVAL;
	if (ret) {
		if (mapped)
			agx_space_unmap(&vm->low, addr, mapped * AGX_UAT_PAGE);
		goto fail;
	}
done:
	drm_gem_object_get(obj);
	m->obj = obj;
	agx_mapping_place(vm, m, addr, range);
	list_add(&m->node, &vm->maps);
	agx_vm_flush(vm);
	return 0;
fail:
	agx_vm_flush(vm);
	agx_mapping_free(vm, m);
	return ret;
}

int agx_vm_bind(struct agx_vm *vm, struct drm_file *file, u32 flags, u32 handle, u64 offset,
		u64 range, u64 addr)
{
	u32 known = DRM_ASAHI_BIND_UNBIND | DRM_ASAHI_BIND_READ | DRM_ASAHI_BIND_WRITE |
		    DRM_ASAHI_BIND_SINGLE_PAGE;
	bool single = flags & DRM_ASAHI_BIND_SINGLE_PAGE;
	u64 tables = AGX_VM_TABLES + (single ? range / AGX_VM_TABLE_L1 : range / AGX_UAT_BLOCK);
	struct drm_gem_object *obj;
	u64 end = addr + range;
	struct sg_table *sgt;
	u64 prot;
	int ret;

	if (flags & ~known || (single && flags & DRM_ASAHI_BIND_UNBIND))
		return -EINVAL;
	if (!range || (addr | range | offset) & (AGX_UAT_PAGE - 1) || end < addr ||
	    agx_vm_reserved(vm, addr, end))
		return -EINVAL;

	mutex_lock(&vm->lock);
	if (flags & DRM_ASAHI_BIND_UNBIND) {
		tables = IS_ALIGNED(addr | end, AGX_UAT_BLOCK) ? 0 : 2;
		if (handle || offset) {
			ret = -EINVAL;
		} else if (!agx_room_take(vm->usage, tables * AGX_UAT_PAGE)) {
			ret = -ENOMEM;
		} else {
			ret = agx_vm_clear(vm, addr, end);
			agx_room_give(vm->usage, tables * AGX_UAT_PAGE);
		}
		goto out;
	}
	if (!(flags & (DRM_ASAHI_BIND_READ | DRM_ASAHI_BIND_WRITE))) {
		ret = -EINVAL;
		goto out;
	}
	obj = drm_gem_object_lookup(file, handle);
	if (!obj) {
		ret = -ENOENT;
		goto out;
	}
	if (drm_gem_is_imported(obj) ||
	    (single ? offset + AGX_UAT_PAGE : offset + range) > obj->size ||
	    offset + range < offset) {
		drm_gem_object_put(obj);
		ret = -EINVAL;
		goto out;
	}
	prot = flags & DRM_ASAHI_BIND_WRITE ? AGX_PROT_GPU_SHARED_RW : AGX_PROT_GPU_SHARED_RO;
	sgt = agx_gem_pages(obj, vm->usage);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
	} else if (!agx_room_take(vm->usage, tables * AGX_UAT_PAGE)) {
		ret = -ENOMEM;
	} else {
		ret = agx_vm_clear(vm, addr, end) ?:
		      agx_vm_map(vm, obj, sgt, offset, range, addr, prot, single);
		agx_room_give(vm->usage, tables * AGX_UAT_PAGE);
	}
	drm_gem_object_put(obj);
out:
	mutex_unlock(&vm->lock);
	return ret;
}
