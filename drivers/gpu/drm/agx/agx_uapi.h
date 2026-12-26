/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_UAPI_H__
#define __AGX_UAPI_H__

#include <linux/iosys-map.h>
#include <linux/dma-fence.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/xarray.h>
#include <drm/gpu_scheduler.h>

#include "agx_lane.h"
#include "agx_render.h"
#include "agx_uat.h"

#define AGX_VM_FIRST_SLOT	2
#define AGX_VM_LAST_SLOT	63
#define AGX_QUEUE_WORKS		8
#define AGX_QUEUE_EVENTS	32
#define AGX_CLIENT_BASE		0x7200000000ULL
#define AGX_CLIENT_STRIDE	0x40000
#define AGX_CLIENT_SLOTS	1024
#define AGX_VM_KERNEL_MIN	0x60000000ULL

struct agx_device;
struct drm_file;
struct drm_gem_object;

enum agx_engine {
	AGX_ENGINE_VERTEX,
	AGX_ENGINE_FRAGMENT,
	AGX_ENGINE_COMPUTE,
	AGX_NR_ENGINES,
};

enum agx_res {
	AGX_RES_SPACES,
	AGX_RES_QUEUES,
	AGX_RES_STAMPS,
	AGX_RES_STAMP_COUNT,
	AGX_RES_MEMORY,
	AGX_RES_TOTAL,
	AGX_NR_RES,
};

struct agx_user {
	struct list_head node;
	struct agx_device *adev;
	kuid_t uid;
	u32 trial_gen;
	unsigned long trial_spent;
	unsigned int files;
	unsigned int nr_events;
	unsigned int nr_leased;
	atomic64_t used[AGX_NR_RES];
};

struct agx_usage {
	struct kref ref;
	struct agx_user *user;
	atomic64_t used[AGX_NR_RES];
	unsigned int nr_events;
	unsigned int nr_leased;
	atomic64_t busy_ns[AGX_NR_ENGINES];
	char comm[TASK_COMM_LEN];
	pid_t pid;
	unsigned int strikes;
	unsigned long strike_at;
	bool banned;
	bool closed;
	bool gone;
	unsigned long gone_at;
	u32 trial_gen;
	u32 dropped_gen;
};

struct agx_vm {
	struct kref ref;
	struct agx_device *adev;
	struct agx_usage *usage;
	struct mutex lock;
	struct agx_uat uat;
	struct agx_space low;
	struct agx_space high;
	struct xarray allocs;
	struct list_head maps;
	struct rb_root_cached tree;
	struct agx_pool pool;
	struct agx_rctx *rctx;
	u32 pool_id;
	u64 kernel_start;
	u64 kernel_end;
	u32 slot;
	DECLARE_BITMAP(clients, AGX_CLIENT_SLOTS);
	atomic_t busy;
	wait_queue_head_t idle;
	spinlock_t jobs_lock;
	struct list_head jobs;
	u64 job_seq;
	wait_queue_head_t oldest;
	struct work_struct topup;
	struct work_struct reap;
	struct delayed_work trim;
	unsigned long idle_since;
	size_t owned;
};

enum agx_trial {
	AGX_TRIAL_NONE,
	AGX_TRIAL_DUE,
	AGX_TRIAL_SLOW,
};

struct agx_queue {
	struct kref ref;
	struct kref mem;
	struct agx_device *adev;
	struct agx_vm *vm;
	struct agx_lane lane;
	struct agx_work work[AGX_QUEUE_WORKS];
	struct agx_rlanes *rlanes;
	unsigned int next_work;
	unsigned int event;
	unsigned int holders;
	struct drm_gpu_scheduler sched;
	struct drm_sched_entity entity;
	struct mutex submit_lock;
	struct dma_fence *last[2];
	struct dma_fence *timed;
	atomic_t pending;
	wait_queue_head_t room;
	struct agx_usage *usage;
	u64 done_ns;
	u64 compute_context;
	bool lost;
	enum agx_trial trial;
	u32 trial_gen;
	bool stuck;
	struct list_head node;
	struct work_struct release;
};

struct agx_ts {
	struct kref ref;
	struct agx_device *adev;
	struct agx_usage *usage;
	struct drm_gem_object *obj;
	struct drm_mm_node node;
	struct iosys_map map;
	void *cpu;
	u64 va;
	u64 size;
	struct llist_node dead;
};

struct agx_job {
	struct drm_sched_job base;
	struct agx_queue *q;
	struct dma_fence *done;
	struct agx_cdm_args args;
	struct agx_cdm_ticket ticket;
	struct agx_rargs rargs;
	struct agx_rticket rticket;
	struct agx_ts *ts[4];
	u16 barrier[2];
	bool render;
	bool leased;
	struct list_head flight;
	unsigned long since;
	bool passed;
	bool tiled;
	u64 published_ns;
	u64 seen_ns;
	u64 end_ns;
	struct list_head vm_node;
	u64 vm_seq;
	bool counted;
	bool done_init;
	bool hung;
	bool parked;
	bool victim;
	bool suspect;
	bool tried;
	u8 late;
	int error;
};

struct agx_file {
	struct agx_device *adev;
	struct agx_usage *usage;
	struct xarray vms;
	struct xarray queues;
	struct xarray objects;
};

int agx_uapi_register(struct agx_device *adev);
bool agx_root_only(void);
int agx_uapi_queues_init(struct agx_device *adev);
void agx_uapi_kick(struct agx_device *adev);

struct agx_vm *agx_vm_create(struct agx_device *adev, struct agx_usage *usage, u64 kernel_start,
			     u64 kernel_end);
void agx_vm_put(struct agx_vm *vm);
struct sg_table *agx_gem_pages(struct drm_gem_object *obj, struct agx_usage *u);
void agx_vm_memory(struct agx_vm *vm, u64 *owned, u64 *mapped);
void agx_vm_close(struct agx_vm *vm, struct drm_gem_object *obj);
int agx_vm_bind(struct agx_vm *vm, struct drm_file *file, u32 flags, u32 handle, u64 offset,
		u64 range, u64 addr);
int agx_vm_client(struct agx_vm *vm, u64 *va);
int agx_vm_compute(struct agx_vm *vm, u32 frame);
int agx_vm_activate(struct agx_vm *vm);
void agx_vm_client_put(struct agx_vm *vm, u64 va);
int agx_vm_alloc(void *ctx, u64 va, size_t size, u64 prot, void **cpu);
int agx_vm_unalloc(void *ctx, u64 va, size_t size);
int agx_vm_render(struct agx_vm *vm, struct agx_rctx **out);
void agx_vm_reserve(struct agx_vm *vm, u32 frame);
int agx_pool_id_get(struct agx_device *adev);
void agx_pool_id_put(struct agx_device *adev, u32 id);

struct agx_queue *agx_queue_create(struct agx_device *adev, struct agx_vm *vm,
				   struct agx_usage *usage);
struct agx_usage *agx_usage_new(struct agx_device *adev);
void agx_usage_put(struct agx_usage *u);
bool agx_room_take(struct agx_usage *u, u64 n);
void agx_room_give(struct agx_usage *u, u64 n);
int agx_charge(struct agx_usage *u, enum agx_res r, u64 n);
void agx_uncharge(struct agx_usage *u, enum agx_res r, u64 n);
void agx_queue_put(struct agx_queue *q);
long agx_queue_drain(struct agx_queue *q, long left);
void agx_queue_kill(struct agx_queue *q);
int agx_queue_submit(struct agx_queue *q, struct drm_file *file, const void *cmds, u32 size,
		     const void *syncs, u32 in, u32 out);
int agx_ts_bind(struct agx_device *adev, struct agx_usage *usage, struct drm_file *file, u32 handle,
		u64 offset, u64 range, struct agx_ts **out);
void agx_ts_put(struct agx_ts *ts);
void agx_ts_put_later(struct agx_ts *ts);
void agx_ts_init(struct agx_device *adev);

#endif
