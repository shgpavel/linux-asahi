// SPDX-License-Identifier: GPL-2.0-only

#include <linux/capability.h>
#include <linux/module.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>
#include <uapi/drm/asahi_drm.h>

#include "agx_device.h"
#include "agx_uapi.h"

#define AGX_DRM_VM_START	0x4000ULL
#define AGX_DRM_VM_END		0x3ffffff8000ULL
#define AGX_DRM_USC_BASE	(1ULL << 40)
#define AGX_DRM_GEM_MAX		SZ_4G
#define AGX_DRM_CMDBUF_MAX	SZ_1M
#define AGX_DRM_SYNCS_MAX	4096
#define AGX_DRM_BINDS_MAX	4096
#define AGX_DRM_COMMANDS	64
#define AGX_DRM_ATTACHMENTS	16
#define AGX_SGX_ID		0xd04000

static bool unprivileged;
module_param(unprivileged, bool, 0644);
MODULE_PARM_DESC(unprivileged, "let programs without CAP_SYS_ADMIN use the GPU (default 0)");

bool agx_root_only(void)
{
	return !READ_ONCE(unprivileged);
}

struct agx_gem {
	struct drm_gem_shmem_object shmem;
	struct agx_usage *usage;
};

static struct agx_device *to_agx(struct drm_device *drm)
{
	return container_of(drm, struct agx_device, drm);
}

static int agx_ioctl_get_params(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_device *adev = to_agx(drm);
	struct drm_asahi_get_params *a = data;
	struct drm_asahi_params_global p = {
		.gpu_generation = 16,
		.gpu_variant = 'G',
		.gpu_revision = (readl(adev->sgx + AGX_SGX_ID) >> 8) & 0xff,
		.chip_id = 0x8132,
		.num_dies = 1,
		.num_clusters_total = 1,
		.num_cores_per_cluster = 10,
		.max_frequency_khz = adev->board.freq_high[agx_board_top_state(&adev->board)] * 1000,
		.core_masks = { 0x3ff },
		.vm_start = AGX_DRM_VM_START,
		.vm_end = AGX_DRM_VM_END,
		.vm_kernel_min_size = AGX_VM_KERNEL_MIN,
		.max_commands_per_submission = AGX_DRM_COMMANDS,
		.max_attachments = AGX_DRM_ATTACHMENTS,
		.command_timestamp_frequency_hz = NSEC_PER_SEC,
		.features = (adev->fw->ops->soft_faults() ? DRM_ASAHI_FEATURE_SOFT_FAULTS : 0) |
			    DRM_ASAHI_FEATURE_FRAGMENT_BARRIER |
			    DRM_ASAHI_FEATURE_SCRATCH_SIZE,
	};

	if (a->param_group || a->pad || !a->size)
		return -EINVAL;
	if (copy_to_user(u64_to_user_ptr(a->pointer), &p, min_t(u64, a->size, sizeof(p))))
		return -EFAULT;
	return 0;
}

static int agx_ioctl_get_time(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asahi_get_time *a = data;

	if (a->flags)
		return -EINVAL;
	a->gpu_timestamp = agx_now_ns();
	return 0;
}

static int agx_ioctl_vm_create(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_vm_create *a = data;
	struct agx_vm *vm;
	u32 id;
	int ret;

	vm = agx_vm_create(to_agx(drm), f->usage, a->kernel_start, a->kernel_end);
	if (IS_ERR(vm))
		return PTR_ERR(vm);
	ret = xa_alloc(&f->vms, &id, vm, xa_limit_32b, GFP_KERNEL);
	if (ret) {
		agx_vm_put(vm);
		return ret;
	}
	a->vm_id = id;
	return 0;
}

static int agx_ioctl_vm_destroy(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_vm_destroy *a = data;
	struct agx_vm *vm;

	if (a->pad)
		return -EINVAL;
	vm = xa_erase(&f->vms, a->vm_id);
	if (!vm)
		return -ENOENT;
	agx_vm_put(vm);
	return 0;
}

static struct agx_vm *agx_vm_get(struct agx_file *f, u32 id)
{
	struct agx_vm *vm;

	xa_lock(&f->vms);
	vm = xa_load(&f->vms, id);
	if (vm)
		kref_get(&vm->ref);
	xa_unlock(&f->vms);
	return vm;
}

static int agx_ioctl_vm_bind(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_vm_bind *a = data;
	struct drm_asahi_gem_bind_op op;
	struct agx_vm *vm;
	u32 i;
	int ret = 0;

	if (a->pad || !a->num_binds || a->num_binds > AGX_DRM_BINDS_MAX ||
	    a->stride < offsetofend(struct drm_asahi_gem_bind_op, addr) || a->stride > PAGE_SIZE)
		return -EINVAL;
	vm = agx_vm_get(f, a->vm_id);
	if (!vm)
		return -ENOENT;
	for (i = 0; i < a->num_binds && !ret; i++) {
		ret = copy_struct_from_user(&op, sizeof(op),
					    u64_to_user_ptr(a->userptr + (u64)i * a->stride),
					    a->stride);
		if (!ret)
			ret = agx_vm_bind(vm, file, op.flags, op.handle, op.offset, op.range,
					  op.addr);
		if (!ret && fatal_signal_pending(current))
			ret = -EINTR;
		cond_resched();
	}
	agx_vm_put(vm);
	return ret;
}

static int agx_ioctl_gem_create(struct drm_device *drm, void *data, struct drm_file *file)
{
	u32 known = DRM_ASAHI_GEM_WRITEBACK | DRM_ASAHI_GEM_VM_PRIVATE;
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_gem_create *a = data;
	struct drm_gem_shmem_object *shmem;
	int ret;

	if (a->flags & ~known || a->pad || !a->size || a->size > AGX_DRM_GEM_MAX ||
	    (!(a->flags & DRM_ASAHI_GEM_VM_PRIVATE) && a->vm_id))
		return -EINVAL;
	if (agx_charge(f->usage, AGX_RES_TOTAL, ALIGN(a->size, PAGE_SIZE)))
		return -ENOMEM;
	shmem = drm_gem_shmem_create(drm, ALIGN(a->size, PAGE_SIZE));
	if (IS_ERR(shmem)) {
		agx_uncharge(f->usage, AGX_RES_TOTAL, ALIGN(a->size, PAGE_SIZE));
		return PTR_ERR(shmem);
	}
	kref_get(&f->usage->ref);
	container_of(shmem, struct agx_gem, shmem)->usage = f->usage;
	shmem->map_wc = !(a->flags & DRM_ASAHI_GEM_WRITEBACK);
	ret = drm_gem_handle_create(file, &shmem->base, &a->handle);
	drm_gem_object_put(&shmem->base);
	return ret;
}

static int agx_ioctl_gem_mmap_offset(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_asahi_gem_mmap_offset *a = data;
	struct drm_gem_object *obj;
	int ret;

	if (a->flags)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj)
		return -ENOENT;
	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		a->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
	return ret;
}

static int agx_ioctl_gem_bind_object(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_gem_bind_object *a = data;
	struct agx_ts *ts;
	u32 id;
	int ret;

	if (a->vm_id || a->pad)
		return -EINVAL;
	switch (a->op) {
	case DRM_ASAHI_BIND_OBJECT_OP_BIND:
		if (a->flags != DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS)
			return -EINVAL;
		ret = agx_ts_bind(to_agx(drm), f->usage, file, a->handle, a->offset, a->range, &ts);
		if (ret)
			return ret;
		ret = xa_alloc(&f->objects, &id, ts, xa_limit_32b, GFP_KERNEL);
		if (ret) {
			agx_ts_put(ts);
			return ret;
		}
		a->object_handle = id;
		return 0;
	case DRM_ASAHI_BIND_OBJECT_OP_UNBIND:
		if (a->handle || a->offset || a->range ||
		    (a->flags && a->flags != DRM_ASAHI_BIND_OBJECT_USAGE_TIMESTAMPS))
			return -EINVAL;
		ts = xa_erase(&f->objects, a->object_handle);
		if (!ts)
			return -ENOENT;
		agx_ts_put(ts);
		return 0;
	}
	return -EINVAL;
}

static int agx_ioctl_queue_create(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_queue_create *a = data;
	struct agx_queue *q;
	struct agx_vm *vm;
	u32 id;
	int ret;

	if (a->flags || a->priority > DRM_ASAHI_PRIORITY_MEDIUM ||
	    a->usc_exec_base != AGX_DRM_USC_BASE)
		return -EINVAL;
	if (READ_ONCE(to_agx(drm)->wedged))
		return -ENODEV;
	vm = agx_vm_get(f, a->vm_id);
	if (!vm)
		return -ENOENT;
	q = agx_queue_create(to_agx(drm), vm, f->usage);
	agx_vm_put(vm);
	if (IS_ERR(q))
		return PTR_ERR(q);
	ret = xa_alloc(&f->queues, &id, q, xa_limit_32b, GFP_KERNEL);
	if (ret) {
		agx_queue_put(q);
		return ret;
	}
	a->queue_id = id;
	return 0;
}

static int agx_ioctl_queue_destroy(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_queue_destroy *a = data;
	struct agx_queue *q;

	if (a->pad)
		return -EINVAL;
	q = xa_erase(&f->queues, a->queue_id);
	if (!q)
		return -ENOENT;
	agx_queue_drain(q, HZ);
	agx_queue_put(q);
	return 0;
}

static int agx_ioctl_submit(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct drm_asahi_submit *a = data;
	void *cmds = NULL, *syncs = NULL;
	u32 nsyncs = a->in_sync_count + a->out_sync_count;
	struct agx_queue *q;
	int ret;

	if (a->flags || a->pad || !a->cmdbuf_size || a->cmdbuf_size > AGX_DRM_CMDBUF_MAX ||
	    a->in_sync_count > AGX_DRM_SYNCS_MAX || a->out_sync_count > AGX_DRM_SYNCS_MAX)
		return -EINVAL;
	if (READ_ONCE(to_agx(drm)->wedged))
		return -ENODEV;

	cmds = memdup_user(u64_to_user_ptr(a->cmdbuf), a->cmdbuf_size);
	if (IS_ERR(cmds))
		return PTR_ERR(cmds);
	if (nsyncs) {
		syncs = memdup_array_user(u64_to_user_ptr(a->syncs), nsyncs,
					  sizeof(struct drm_asahi_sync));
		if (IS_ERR(syncs)) {
			kfree(cmds);
			return PTR_ERR(syncs);
		}
	}

	xa_lock(&f->queues);
	q = xa_load(&f->queues, a->queue_id);
	if (q)
		kref_get(&q->ref);
	xa_unlock(&f->queues);
	ret = q ? agx_queue_submit(q, file, cmds, a->cmdbuf_size, syncs, a->in_sync_count,
				   a->out_sync_count) : -ENOENT;
	if (q)
		agx_queue_put(q);
	kfree(syncs);
	kfree(cmds);
	return ret;
}

static const struct drm_ioctl_desc agx_ioctls[] = {
	DRM_IOCTL_DEF_DRV(ASAHI_GET_PARAMS, agx_ioctl_get_params, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_GET_TIME, agx_ioctl_get_time, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_VM_CREATE, agx_ioctl_vm_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_VM_DESTROY, agx_ioctl_vm_destroy, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_VM_BIND, agx_ioctl_vm_bind, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_GEM_CREATE, agx_ioctl_gem_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_GEM_MMAP_OFFSET, agx_ioctl_gem_mmap_offset, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_GEM_BIND_OBJECT, agx_ioctl_gem_bind_object, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_QUEUE_CREATE, agx_ioctl_queue_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_QUEUE_DESTROY, agx_ioctl_queue_destroy, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ASAHI_SUBMIT, agx_ioctl_submit, DRM_RENDER_ALLOW),
};

static int agx_drm_open(struct drm_device *drm, struct drm_file *file)
{
	struct agx_file *f;

	if (agx_root_only() && !capable(CAP_SYS_ADMIN))
		return -EACCES;
	f = kzalloc(sizeof(*f), GFP_KERNEL_ACCOUNT);
	if (!f)
		return -ENOMEM;
	f->usage = agx_usage_new(to_agx(drm));
	if (!f->usage) {
		kfree(f);
		return -ENOMEM;
	}
	f->adev = to_agx(drm);
	xa_init_flags(&f->vms, XA_FLAGS_ALLOC1);
	xa_init_flags(&f->queues, XA_FLAGS_ALLOC1);
	xa_init_flags(&f->objects, XA_FLAGS_ALLOC1);
	file->driver_priv = f;
	return 0;
}

static void agx_drm_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct agx_queue *q;
	struct agx_vm *vm;
	struct agx_ts *ts;
	unsigned long id;
	bool killed = current->flags & PF_EXITING && current->exit_code == SIGKILL;
	long left = killed ? 0 : HZ;

	f->usage->gone_at = jiffies + left;
	smp_store_release(&f->usage->gone, true);
	xa_for_each(&f->queues, id, q)
		left = agx_queue_drain(q, left);
	xa_for_each(&f->queues, id, q)
		agx_queue_kill(q);
	xa_for_each(&f->queues, id, q)
		agx_queue_put(q);
	wait_event_timeout(f->adev->flight_wq,
			   !atomic64_read(&f->usage->used[AGX_RES_QUEUES]), HZ / 2);
	xa_destroy(&f->queues);
	xa_for_each(&f->vms, id, vm)
		agx_vm_put(vm);
	xa_destroy(&f->vms);
	xa_for_each(&f->objects, id, ts)
		agx_ts_put(ts);
	xa_destroy(&f->objects);
	agx_usage_put(f->usage);
	kfree(f);
}

static int agx_drm_release(struct inode *inode, struct file *filp)
{
	struct drm_file *file = filp->private_data;
	struct agx_file *f = file->driver_priv;

	WRITE_ONCE(f->usage->closed, true);
	return drm_release(inode, filp);
}

static const struct file_operations agx_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = agx_drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.get_unmapped_area = drm_gem_get_unmapped_area,
	.mmap = drm_gem_mmap,
	.show_fdinfo = drm_show_fdinfo,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

static struct agx_vm *agx_vm_next(struct agx_file *f, unsigned long *id)
{
	struct agx_vm *vm;

	xa_lock(&f->vms);
	vm = xa_find(&f->vms, id, ULONG_MAX, XA_PRESENT);
	if (vm)
		kref_get(&vm->ref);
	xa_unlock(&f->vms);
	return vm;
}

static void agx_drm_show_fdinfo(struct drm_printer *p, struct drm_file *file)
{
	static const char * const engines[AGX_NR_ENGINES] = {
		[AGX_ENGINE_VERTEX] = "vertex",
		[AGX_ENGINE_FRAGMENT] = "fragment",
		[AGX_ENGINE_COMPUTE] = "compute",
	};
	struct agx_file *f = file->driver_priv;
	struct drm_memory_stats kernel = {};
	u64 owned = 0, mapped = 0;
	struct agx_vm *vm;
	unsigned long id;
	unsigned int i;

	for (i = 0; i < AGX_NR_ENGINES; i++)
		drm_printf(p, "drm-engine-%s:\t%lld ns\n", engines[i],
			   atomic64_read(&f->usage->busy_ns[i]));
	drm_show_memory_stats(p, file);
	for (id = 0; (vm = agx_vm_next(f, &id)); id++) {
		agx_vm_memory(vm, &owned, &mapped);
		agx_vm_put(vm);
	}
	kernel.private = owned;
	kernel.resident = owned;
	drm_print_memory_stats(p, &kernel, DRM_GEM_OBJECT_RESIDENT, "kernel");
	drm_fdinfo_print_size(p, "asahi", "mapped", "memory", mapped);
}

static enum drm_gem_object_status agx_gem_status(struct drm_gem_object *obj)
{
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);

	return READ_ONCE(shmem->sgt) || READ_ONCE(shmem->pages) ? DRM_GEM_OBJECT_RESIDENT : 0;
}

static void agx_gem_close(struct drm_gem_object *obj, struct drm_file *file)
{
	struct agx_file *f = file->driver_priv;
	struct agx_vm *vm;
	unsigned long id;

	if (READ_ONCE(f->usage->closed))
		return;
	for (id = 0; (vm = agx_vm_next(f, &id)); id++) {
		agx_vm_close(vm, obj);
		agx_vm_put(vm);
	}
}

static struct agx_usage *agx_gem_usage(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_shmem_obj(obj), struct agx_gem, shmem)->usage;
}

static void agx_gem_free(struct drm_gem_object *obj)
{
	struct agx_usage *usage = agx_gem_usage(obj);
	u64 size = obj->size;

	drm_gem_shmem_object_free(obj);
	if (!usage)
		return;
	agx_uncharge(usage, AGX_RES_TOTAL, size);
	agx_usage_put(usage);
}

static u64 agx_gem_missing(struct drm_gem_object *obj)
{
	return drm_gem_is_imported(obj) || READ_ONCE(to_drm_gem_shmem_obj(obj)->pages) ? 0 : obj->size;
}

static int agx_gem_pin_for(struct drm_gem_object *obj, struct agx_usage *u)
{
	u64 n = agx_gem_missing(obj);
	int ret;

	if (!agx_room_take(u, n))
		return -ENOMEM;
	ret = drm_gem_shmem_object_pin(obj);
	agx_room_give(u, n);
	return ret;
}

static int agx_gem_pin(struct drm_gem_object *obj)
{
	return agx_gem_pin_for(obj, agx_gem_usage(obj));
}

static int agx_gem_hold(struct drm_gem_object *obj, struct agx_usage *u)
{
	int ret;

	ret = dma_resv_lock_interruptible(obj->resv, NULL);
	if (ret)
		return ret;
	ret = agx_gem_pin_for(obj, u);
	dma_resv_unlock(obj->resv);
	return ret;
}

struct sg_table *agx_gem_pages(struct drm_gem_object *obj, struct agx_usage *u)
{
	struct drm_gem_shmem_object *shmem = to_drm_gem_shmem_obj(obj);
	struct sg_table *sgt;
	int ret;

	ret = agx_gem_hold(obj, u);
	if (ret)
		return ERR_PTR(ret);
	sgt = drm_gem_shmem_get_pages_sgt(shmem);
	drm_gem_shmem_unpin(shmem);
	return sgt;
}

static int agx_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct agx_usage *u = agx_gem_usage(obj);
	u64 n = agx_gem_missing(obj);
	int ret;

	if (!agx_room_take(u, n))
		return -ENOMEM;
	ret = drm_gem_shmem_object_vmap(obj, map);
	agx_room_give(u, n);
	return ret;
}

static int agx_gem_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	int ret;

	if (drm_gem_is_imported(obj))
		return drm_gem_shmem_object_mmap(obj, vma);
	ret = agx_gem_hold(obj, agx_gem_usage(obj));
	if (ret)
		return ret;
	ret = drm_gem_shmem_object_mmap(obj, vma);
	drm_gem_shmem_unpin(to_drm_gem_shmem_obj(obj));
	return ret;
}

static const struct drm_gem_object_funcs agx_gem_funcs = {
	.free = agx_gem_free,
	.close = agx_gem_close,
	.status = agx_gem_status,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = agx_gem_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = agx_gem_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = agx_gem_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

static struct drm_gem_object *agx_gem_create_object(struct drm_device *drm, size_t size)
{
	struct agx_gem *gem = kzalloc(sizeof(*gem), GFP_KERNEL_ACCOUNT);

	BUILD_BUG_ON(offsetof(struct agx_gem, shmem));
	if (!gem)
		return ERR_PTR(-ENOMEM);
	gem->shmem.base.funcs = &agx_gem_funcs;
	return &gem->shmem.base;
}

const struct drm_driver agx_drm_driver = {
	.driver_features = DRIVER_RENDER | DRIVER_GEM | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
	.open = agx_drm_open,
	.postclose = agx_drm_postclose,
	.show_fdinfo = agx_drm_show_fdinfo,
	.ioctls = agx_ioctls,
	.num_ioctls = ARRAY_SIZE(agx_ioctls),
	.fops = &agx_fops,
	.gem_create_object = agx_gem_create_object,
	.gem_prime_import = drm_gem_shmem_prime_import_no_map,
	.name = "asahi",
	.desc = "Apple AGX (T8132)",
	.major = 0,
	.minor = 0,
};

int agx_uapi_register(struct agx_device *adev)
{
	int ret;

	ret = agx_uapi_queues_init(adev);
	if (ret)
		return ret;
	ret = drm_dev_register(&adev->drm, 0);
	if (ret)
		return ret;
	adev->registered = true;
	return 0;
}
