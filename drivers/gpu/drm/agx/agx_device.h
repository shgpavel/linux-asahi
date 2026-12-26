/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_DEVICE_H__
#define __AGX_DEVICE_H__

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/bits.h>
#include <linux/debugfs.h>
#include <linux/ioport.h>
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include <drm/drm_device.h>
#include <drm/drm_mm.h>

#include "agx_board.h"
#include "agx_fw.h"
#include "agx_uat.h"

#define AGX_ASC_CPU_CONTROL	0x44
#define AGX_ASC_CPU_RUN		BIT(4)
#define AGX_ASC_CPU_STATUS	0x48
#define AGX_EP_FIRMWARE		0x20
#define AGX_EP_DOORBELL		0x21

struct agx_cdm;
struct agx_rdr;
struct agx_rfw;
struct dentry;
struct agx_fw;
struct apple_rtkit;
struct device;

enum agx_region {
	AGX_REGION_TTBS,
	AGX_REGION_PAGETABLES,
	AGX_REGION_L2,
	AGX_REGION_HANDOFF,
	AGX_REGION_FW_TEXT,
	AGX_REGION_FW_DATA,
	AGX_REGION_FW_SHARED_RO,
	AGX_NR_REGIONS,
};

enum agx_stop {
	AGX_STOP_PROBE,
	AGX_STOP_TRANSPORT,
	AGX_STOP_INIT,
	AGX_STOP_CONTROL,
	AGX_STOP_FLIST,
	AGX_STOP_BARRIER,
	AGX_STOP_COMPUTE,
	AGX_STOP_DISPATCH,
	AGX_STOP_RENDER,
	AGX_STOP_UAPI,
	AGX_NR_STOPS,
};

enum agx_rx {
	AGX_RX_EVENT,
	AGX_RX_LOG,
	AGX_RX_TRACE,
	AGX_RX_STATS,
	AGX_NR_RX,
};

#define AGX_EVENT_RING_SIZE	0x8000
#define AGX_FIRST_POOL_ID	3
#define AGX_LAST_POOL_ID	122
#define AGX_NR_POOL_IDS		(AGX_LAST_POOL_ID + 1)
#define AGX_TIMESTAMP_BASE	0xfffffc2300000000ULL
#define AGX_TIMESTAMP_SIZE	0x4000000ULL
#define AGX_TIMESTAMP_SLICE	0x800000ULL
#define AGX_EVENT_ENTRIES	256
#define AGX_TRACE_RING_SIZE	0xc000
#define AGX_TRACE_ENTRIES	512
#define AGX_TRACE_ENTRY		0x48
#define AGX_TRACE_HIST		8192
#define AGX_GROW_QUEUE		64
#define AGX_LOG_RING_SIZE	0x2c000

enum agx_arena {
	AGX_ARENA_RO,
	AGX_ARENA_RW,
	AGX_ARENA_PRIV,
	AGX_NR_ARENAS,
};

struct agx_device {
	struct drm_device drm;
	struct device *dev;
	const struct agx_fw *fw;
	struct agx_board board;
	struct resource region[AGX_NR_REGIONS];
	void __iomem *asc;
	void __iomem *sgx;
	u32 asc_control;
	struct apple_rtkit *rtk;
	void *handoff;
	struct agx_uat uat;
	struct agx_uat ctx_uat;
	struct agx_space fw_space;
	struct agx_space ctx_low;
	struct agx_space ctx_high;
	struct agx_space ctx1_low;
	struct agx_space ctx1_high;
	u64 arena[AGX_NR_ARENAS];
	void *status_a;
	void *status_b;
	void *region_c;
	spinlock_t submit_lock;
	void *control_ring;
	void *work_ring[AGX_NR_WORK_CHANNELS];
	void *flist;
	void *aux;
	struct agx_cdm *cdm;
	struct agx_rdr *rdr;
	struct agx_rfw *rfw[AGX_NR_POOL_IDS];
	struct agx_pool_pages {
		void *support;
		void *shared_state;
		u64 support_va;
		u64 shared_state_va;
		struct agx_pool *pool;
	} pool_pages[AGX_NR_POOL_IDS];
	void *slot_table;
	u64 subpipe_state[4];
	void *subpipe[4];
	struct debugfs_blob_wrapper subpipe_blob[4];
	void *log_ring;
	void *rx_state[AGX_NR_RX];
	void *event_ring;
	void *trace_ring;
	struct list_head free_lanes;
	struct list_head free_works;
	struct list_head free_rworks;
	atomic_t contexts_destroyed;
	atomic_t contexts_unbound;
	void *trace_hist;
	u32 trace_kept;
	u32 partial_renders;
	bool opening_event;
	void *timestamps;
	u64 timestamps_va;
	struct drm_mm ts_space;
	void *boot_pointers;
	u64 boot_queue;
	atomic_t messages;
	struct mutex arena_lock;
	__le64 *ttbs;
	struct workqueue_struct *release_wq;
	struct mutex ts_lock;
	struct llist_head ts_dead;
	struct llist_head ts_unmapped;
	struct delayed_work ts_work;
	struct mutex cdm_lock;
	struct mutex render_lock;
	struct mutex control_lock;
	u32 control_epoch;
	u32 render_epochs[2];
	u32 render_count;
	u32 nr_rworks;
	DECLARE_BITMAP(pool_ids, AGX_NR_POOL_IDS);
	u32 cdm_count;
	u32 cdm_epoch;
	u32 nr_works;
	unsigned long vm_slots;
	unsigned long queue_events;
	u64 slot_lane[128];
	struct dma_fence *lease_fence;
	u64 lease_context;
	u64 lease_seqno;
	u32 next_uuid;
	spinlock_t flight_lock;
	struct list_head flight;
	u32 nr_flight;
	unsigned long finished_at[2];
	unsigned long tiled_at;
	const struct agx_usage *long_user;
	unsigned long long_end;
	unsigned long long_other;
	wait_queue_head_t flight_wq;
	struct delayed_work done_work;
	struct delayed_work hang_work;
	struct hrtimer settle_timer;
	u64 settle_ns;
	unsigned long stopped_at;
	struct workqueue_struct *done_wq;
	struct workqueue_struct *submit_wq;
	struct workqueue_struct *grow_wq;
	struct work_struct grow_work;
	struct agx_grow_req grows[AGX_GROW_QUEUE];
	struct work_struct recovery_work;
	struct list_head parked;
	struct agx_job *publishing;
	bool publish_missed;
	struct list_head users;
	spinlock_t users_lock;
	atomic64_t room_taken;
	unsigned int nr_leased;
	unsigned long lease_poor;
	struct list_head queues;
	struct mutex queues_lock;
	struct rw_semaphore publish_sem;
	u32 recovery_culprit;
	u64 recovery_event;
	u64 recovery_handled;
	bool recovery_forced;
	int recovery_error;
	struct agx_usage *trial;
	u32 trial_gen;
	unsigned long trial_end;
	unsigned long trial_window;
	unsigned long trial_start;
	struct agx_queue *trial_queue;
	unsigned int trial_stuck;
	unsigned int trial_users;
	struct agx_usage *trial_only;
	bool trial_guilty;
	bool trial_hang;
	bool trial_over;
	bool trial_slow;
	bool flight_busy;
	u32 recoveries;
	u32 grow_head;
	u32 grow_tail;
	u32 render_resets;
	bool registered;
	struct dentry *debugfs;
	struct debugfs_blob_wrapper status_blob;
	struct debugfs_blob_wrapper log_blob;
	struct debugfs_blob_wrapper power_blob;
	void *power;
	struct delayed_work boot_work;
	enum agx_stop stop;
	bool crashed;
	bool wedged;
};

extern const char * const agx_region_names[AGX_NR_REGIONS];
extern const char * const agx_stop_names[AGX_NR_STOPS];

extern bool agx_dump_on_timeout;

int agx_boot(struct agx_device *adev, enum agx_stop stop);
int agx_init(struct agx_device *adev);
#define AGX_CONTROL_MSG_MAX	0x40
int agx_control(struct agx_device *adev);
int agx_control_post(struct agx_device *adev, const void *msg, u32 *target);
int agx_control_rekick(struct agx_device *adev);
int agx_control_stop(struct agx_device *adev, u64 stop);
int agx_control_wait(struct agx_device *adev, u32 target, unsigned int ms);
int agx_flist(struct agx_device *adev);
int agx_barrier(struct agx_device *adev);
int agx_compute(struct agx_device *adev);
int agx_dispatch(struct agx_device *adev);
int agx_render(struct agx_device *adev);
int agx_fw_translate(struct agx_device *adev, u64 va, u64 *pa);
int agx_doorbell(struct agx_device *adev, u64 msg);
u64 agx_fw_text(struct agx_device *adev);
int agx_reset_work_cursors(struct agx_device *adev);
extern const struct drm_driver agx_drm_driver;
struct agx_backing {
	unsigned int nr;
	void *cpu;
	struct {
		void *cpu;
		dma_addr_t dma;
	} page[];
};

struct agx_backing *agx_backing_alloc(struct agx_device *adev, size_t size);
void agx_backing_free(struct agx_device *adev, struct agx_backing *b);
u64 agx_backing_pa(const struct agx_backing *b, size_t off);
int agx_backing_map(struct agx_space *s, u64 va, const struct agx_backing *b, size_t off,
		    size_t size, u64 prot);
int agx_alloc_backing_at(struct agx_device *adev, struct agx_space *s, u64 va, size_t size,
			 u64 prot, void **cpu, struct agx_backing **out);
int agx_alloc_at(struct agx_device *adev, struct agx_space *s, u64 va, size_t size, u64 prot,
		 void **cpu, u64 *pa);
int agx_place(struct agx_device *adev, enum agx_arena a, size_t size, void **cpu, u64 *va);
int agx_alloc_pages(struct agx_device *adev, struct agx_space *s, u64 va, size_t size, u64 prot);

#endif
