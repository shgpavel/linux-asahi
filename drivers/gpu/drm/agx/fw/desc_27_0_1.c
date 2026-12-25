// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/string.h>

#include "fw_27_0_1.h"

static u64 fw27_init_message(u64 root)
{
	return FW27_MSG_INIT << 48 | (root & GENMASK_ULL(43, 0));
}

static u64 fw27_work_kick(u32 priority, enum agx_stage stage)
{
	return FW27_MSG_WORK << 48 | (priority & 7) << 2 | stage;
}

static u64 fw27_control_kick(void)
{
	return FW27_MSG_CONTROL << 48 | 0x11;
}

static const struct agx_fw_sizes fw27_sizes = {
	.root = sizeof(struct fw27_root),
	.main = sizeof(struct fw27_main),
	.hwdata = sizeof(struct fw27_hwdata),
	.power = sizeof(struct fw27_power),
	.region_c = sizeof(struct fw27_region_c),
	.status_a = sizeof(struct fw27_status_a),
	.status_b = sizeof(struct fw27_status_b),
	.extra0 = sizeof(struct fw27_extra0),
	.control_ring = FW27_CTRL_ENTRIES * sizeof(struct fw27_control),
	.nr_victims = FW27_NR_VICTIMS,
	.handoff = sizeof(struct fw27_handoff),
	.queue = sizeof(struct fw27_queue),
	.queue_pointers = sizeof(struct fw27_queue_pointers),
	.queue_context = sizeof(struct fw27_queue_context),
	.queue_jobs = sizeof(struct fw27_queue_jobs),
	.channel_msg = sizeof(struct fw27_channel_msg),
	.control_msg = sizeof(struct fw27_control),
	.event_msg = sizeof(struct fw27_event),
	.item = sizeof(struct fw27_barrier),
	.notifier = sizeof(struct fw27_notifier),
	.flist = sizeof(struct fw27_flist),
	.compute_entry = sizeof(struct fw27_compute_entry),
	.ta_work = sizeof(struct fw27_ta_work),
	.fragment_work = sizeof(struct fw27_fragment_work),
	.compute_work = sizeof(struct fw27_compute_work),
	.ta_microsequence = sizeof(struct fw27_ta_msq),
	.fragment_microsequence = sizeof(struct fw27_fragment_msq),
	.compute_microsequence = sizeof(struct fw27_compute_msq),
	.compute_support = sizeof(struct fw27_compute_support),
	.compute_regs = offsetof(struct fw27_compute_work, regs),
	.ta_regs = offsetof(struct fw27_ta_work, regs),
	.fragment_regs = offsetof(struct fw27_fragment_work, regs),
	.compute_regs_size = sizeof_field(struct fw27_compute_work, regs),
};

static const struct agx_fw_ops fw27_ops = {
	.windows = fw27_windows,
	.handoff = fw27_handoff,
	.handoff_ready = fw27_handoff_ready,
	.init_acked = fw27_init_acked,
	.status_clear = fw27_status_clear,
	.submit_begin = fw27_submit_begin,
	.submit_end = fw27_submit_end,
	.flist_cursor = fw27_flist_cursor,
	.queue_read = fw27_queue_read,
	.queue_done = fw27_queue_done,
	.rx_read = fw27_rx_read,
	.rx_write = fw27_rx_write,
	.rx_consume = fw27_rx_consume,
	.event_kind = fw27_event_kind,
	.grow_request = fw27_grow_request,
	.recovery_event = fw27_recovery_event,
	.recovery_host = fw27_recovery_host,
	.recovery_count = fw27_recovery_count,
	.recovery_state = fw27_recovery_state,
	.recovery_set_state = fw27_recovery_set_state,
	.recovery_reason = fw27_recovery_reason,
	.recovery_fault = fw27_recovery_fault,
	.recovery_victim = fw27_recovery_victim,
	.recovery_stop = fw27_recovery_stop,
	.recovery_rebuild = fw27_recovery_rebuild,
	.soft_faults = fw27_soft_faults,
	.recovery_clear = fw27_recovery_clear,
	.notifier_pending = fw27_notifier_pending,
	.graph = fw27_graph,
	.map_notify = fw27_map_notify,
	.init_message = fw27_init_message,
	.work_kick = fw27_work_kick,
	.control_kick = fw27_control_kick,
	.control_nop = fw27_control_nop,
	.opening_flist = fw27_opening_flist,
	.opening_control = fw27_opening_control,
	.context_state = fw27_context_state,
	.destroy_context = fw27_destroy_context,
	.grow_reply = fw27_grow_reply,
	.queue = fw27_queue,
	.queue_pointers = fw27_queue_pointers,
	.queue_write = fw27_queue_write,
	.queue_context = fw27_queue_context,
	.queue_jobs = fw27_queue_jobs,
	.barrier = fw27_barrier,
	.dependency = fw27_dependency,
	.ta_prelude = fw27_ta_prelude,
	.fragment_prelude = fw27_fragment_prelude,
	.channel_msg = fw27_channel_msg,
	.notifier = fw27_notifier,
	.notifier_rearm = fw27_notifier_rearm,
	.render_check = fw27_render_check,
	.ta_work = fw27_ta_work,
	.fragment_work = fw27_fragment_work,
	.ta_microsequence = fw27_ta_microsequence,
	.fragment_microsequence = fw27_fragment_microsequence,
	.compute_check = fw27_compute_check,
	.compute_entry = fw27_compute_entry,
	.compute_work = fw27_compute_work,
	.compute_microsequence = fw27_compute_microsequence,
	.compute_support = fw27_compute_support,
	.pool_unloaded = fw27_pool_unloaded,
	.tvb_page = fw27_tvb_page,
	.buffer_descriptor = fw27_buffer_descriptor,
};

static const struct agx_fw fw27_b000 = {
	.name = "27.0.1 b000",
	.uuid = "F0160C04-0B3C-326C-AAE7-09530AB8A7C0",
	.build = "mBoot-20457.1.29",
	.private_va = 0xfffffc0000000000,
	.private_size = 0x2000000000,
	.sizes = &fw27_sizes,
	.ops = &fw27_ops,
};

const struct agx_fw *agx_fw_find(const char *uuid)
{
	return strcmp(uuid, fw27_b000.uuid) ? NULL : &fw27_b000;
}
