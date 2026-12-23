// SPDX-License-Identifier: GPL-2.0-only

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "fw_27_0_1.h"

static const struct {
	u64 mask;
	u32 first;
	u32 last;
} fw27_priorities[AGX_NR_PRIORITIES] = {
	{ 0xffffffffffff0000, 1, 1 },
	{ 0xffffffff00000000, 0, 0 },
	{ 0xffff000000000000, 0, 2 },
	{ 0x0000000000000000, 0, 3 },
};

int fw27_queue(void *out, const struct agx_queue_va *va)
{
	struct fw27_queue *q = out;

	if (va->priority >= AGX_NR_PRIORITIES)
		return -EINVAL;

	memset(q, 0, sizeof(*q));
	q->pointers = cpu_to_le64(va->pointers);
	q->ring = cpu_to_le64(va->ring);
	q->jobs = cpu_to_le64(va->jobs);
	q->private = cpu_to_le64(va->private);
	q->unk_2c = cpu_to_le32(U32_MAX);
	q->priority[0] = cpu_to_le32(va->preempt ? va->priority : 0);
	q->priority[1] = cpu_to_le32(va->priority);
	q->priority_mask = cpu_to_le64(fw27_priorities[va->priority].mask);
	q->priority_first = cpu_to_le32(fw27_priorities[va->priority].first);
	q->priority_last = cpu_to_le32(va->compute ? 1 : fw27_priorities[va->priority].last);
	q->unk_48 = cpu_to_le32(U32_MAX);
	q->uuid = cpu_to_le32(va->uuid);
	q->context = cpu_to_le64(va->context);
	return 0;
}

void fw27_queue_pointers(void *out, u32 capacity, u32 write)
{
	struct fw27_queue_pointers *p = out;

	memset(p, 0, sizeof(*p));
	p->write = cpu_to_le32(write);
	p->capacity = cpu_to_le32(capacity);
}

void fw27_queue_write(void *pointers, u32 write)
{
	volatile __le32 *w = pointers + offsetof(struct fw27_queue_pointers, write);

	*w = cpu_to_le32(write);
}

u32 fw27_queue_read(const void *pointers)
{
	const volatile __le32 *r = pointers + offsetof(struct fw27_queue_pointers, read);

	return le32_to_cpu(*r);
}

u32 fw27_queue_done(const void *pointers)
{
	const volatile __le32 *d = pointers + offsetof(struct fw27_queue_pointers, done);

	return le32_to_cpu(*d);
}

u32 fw27_notifier_pending(const void *notifier)
{
	const volatile __le32 *p = notifier + offsetof(struct fw27_notifier, pending);

	return le32_to_cpu(*p);
}

void fw27_queue_context(void *out)
{
	struct fw27_queue_context *c = out;

	memset(c, 0, sizeof(*c));
	c->slot = cpu_to_le16(U16_MAX);
	c->unk_5 = 1;
	c->unk_26 = 2;
	c->unk_33 = 0xff;
}

bool fw27_context_state(const void *context, u8 state[AGX_NR_CONTEXT_STATE])
{
	const struct fw27_queue_context *c = context;
	u16 slot = le16_to_cpu(READ_ONCE(c->slot));

	if (slot == U16_MAX)
		return false;
	state[0] = READ_ONCE(c->unk_26);
	state[1] = slot & 0xff;
	state[2] = slot >> 8;
	state[3] = READ_ONCE(c->unk_4);
	return true;
}

void fw27_queue_jobs(void *out, u64 self)
{
	struct fw27_queue_jobs *j = out;

	memset(j, 0, sizeof(*j));
	j->self = cpu_to_le64(self);
}

void fw27_barrier(void *out, const struct agx_wait *wait)
{
	struct fw27_barrier *b = out;

	memset(b, 0, sizeof(*b));
	b->kind = cpu_to_le32(FW27_ITEM_WAIT);
	b->stamp = cpu_to_le64(wait->stamp);
	b->value = cpu_to_le32(wait->value);
	b->event = cpu_to_le32(wait->event);
	b->stamp_self = cpu_to_le32(wait->stamp_self);
	b->uuid = cpu_to_le32(wait->uuid);
}

void fw27_dependency(void *out, const struct agx_wait *wait)
{
	struct fw27_dependency *d = out;

	memset(d, 0, sizeof(*d));
	d->kind = cpu_to_le32(FW27_ITEM_WAIT);
	d->stamp[0] = cpu_to_le64(wait->stamp);
	d->stamp[1] = cpu_to_le64(wait->stamp);
	d->value = cpu_to_le32(wait->value);
	d->event = cpu_to_le32(wait->event);
	d->stamp_self = cpu_to_le32(wait->stamp_self);
	d->uuid = cpu_to_le32(wait->uuid);
	d->wait_kind = cpu_to_le32(wait->kind);
}

void fw27_ta_prelude(void *out, const struct agx_render_hw *hw, u32 blocks)
{
	struct fw27_ta_prelude *p = out;

	memset(p, 0, sizeof(*p));
	p->kind = cpu_to_le32(FW27_ITEM_TA_PRELUDE);
	p->context = cpu_to_le32(hw->context);
	p->pool_slot = cpu_to_le32(hw->pool_slot);
	p->blocks = cpu_to_le32(blocks);
	p->pool = cpu_to_le64(hw->pool);
	p->stamp = cpu_to_le32(hw->ta.stamp);
}

void fw27_fragment_prelude(void *out, const struct agx_render_hw *hw)
{
	struct agx_wait wait = {
		.stamp = hw->ta.fw_stamp,
		.value = hw->ta.stamp,
		.event = hw->ta.event,
		.stamp_self = hw->fragment.stamp,
		.uuid = hw->fragment.uuid,
	};

	fw27_dependency(out, &wait);
}

void fw27_channel_msg(void *out, const struct agx_channel_kick *kick)
{
	struct fw27_channel_msg *m = out;

	m->tag = cpu_to_le64(kick->tag);
	m->queue = cpu_to_le64(kick->queue);
	m->stage = cpu_to_le32(kick->stage);
	m->head = cpu_to_le16(kick->head);
	m->event = kick->event;
	m->first = kick->first;
}

void fw27_notifier(void *out, u64 threshold, u32 generation, u32 count, u32 context)
{
	struct fw27_notifier *n = out;

	memset(n, 0, sizeof(*n));
	n->threshold = cpu_to_le64(threshold);
	n->generation = cpu_to_le32(generation);
	n->count = cpu_to_le32(count);
	n->unk_10 = cpu_to_le32(0x50);
	n->context = cpu_to_le32(context);
}

void fw27_notifier_rearm(void *notifier, u64 threshold, u32 generation, u32 count, u32 context)
{
	struct fw27_notifier *n = notifier;

	n->threshold = cpu_to_le64(threshold);
	n->generation = cpu_to_le32(generation);
	n->count = cpu_to_le32(count);
	n->unk_10 = cpu_to_le32(0x50);
	n->context = cpu_to_le32(context);
}

u32 fw27_rx_read(const void *state)
{
	const volatile __le32 *r = state;

	return le32_to_cpu(*r);
}

u32 fw27_rx_write(const void *state)
{
	const volatile __le32 *w = state + FW27_RX_WRITE;

	return le32_to_cpu(*w);
}

void fw27_rx_consume(void *state, u32 read)
{
	volatile __le32 *r = state;

	*r = cpu_to_le32(read);
}

u32 fw27_event_kind(const void *event)
{
	const volatile __le32 *k = event + offsetof(struct fw27_event, kind);

	return le32_to_cpu(*k);
}

bool fw27_grow_request(const void *event, struct agx_grow_req *r)
{
	const struct fw27_event *e = event;

	if (le32_to_cpu(e->kind) != FW27_EVENT_GROW)
		return false;
	r->context = le32_to_cpu(e->arg[0]);
	r->slot = le32_to_cpu(e->arg[1]);
	r->counter = le32_to_cpu(e->arg[2]);
	r->subpipe = le32_to_cpu(e->arg[3]);
	r->halt = le64_to_cpu(e->halt_count);
	return true;
}

bool fw27_recovery_event(const void *event, u64 *count, u32 *culprit)
{
	const struct fw27_event *e = event;

	if (le32_to_cpu(e->kind) != FW27_EVENT_RESTART)
		return false;
	*count = le32_to_cpu(e->arg[0]) | (u64)le32_to_cpu(e->arg[1]) << 32;
	*culprit = le32_to_cpu(e->arg[2]);
	return true;
}

bool fw27_recovery_host(const void *status_b)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)(status_b + FW27_SB_RECOVERY_HOST)));
}

u64 fw27_recovery_count(const void *status_b)
{
	return le64_to_cpu(READ_ONCE(*(const __le64 *)(status_b + FW27_SB_RECOVERY_COUNT)));
}

u32 fw27_recovery_state(const void *status_b)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)(status_b + FW27_SB_RECOVERY_STATE)));
}

void fw27_recovery_set_state(void *status_b, u32 state)
{
	WRITE_ONCE(*(__le32 *)(status_b + FW27_SB_RECOVERY_STATE), cpu_to_le32(state));
}

u32 fw27_recovery_reason(const void *status_b)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)(status_b + FW27_SB_RECOVERY_REASON)));
}

u32 fw27_recovery_fault(const void *status_b)
{
	return le32_to_cpu(READ_ONCE(*(const __le32 *)(status_b + FW27_SB_RECOVERY_FAULT)));
}

bool fw27_recovery_victim(const void *status_b, u32 i, struct agx_victim *v)
{
	const __le32 *e = status_b + FW27_SB_VICTIMS + i * 8;
	u32 flags = le32_to_cpu(READ_ONCE(e[0]));

	if (!(flags & BIT(0)))
		return false;
	v->guilty = flags & BIT(1);
	v->slot = (flags >> 4) & 0x7f;
	v->stamp = le32_to_cpu(READ_ONCE(e[1]));
	return true;
}

u64 fw27_recovery_stop(u64 count)
{
	return FW27_STOP_MSG << 48 | (count & GENMASK_ULL(43, 0));
}

void fw27_recovery_rebuild(void *status_b)
{
	WRITE_ONCE(*(__le32 *)(status_b + FW27_SB_REBUILD), cpu_to_le32(1));
}

bool fw27_powered(const void *power)
{
	const struct fw27_power *p = power;

	return le32_to_cpu(READ_ONCE(p->state));
}

void fw27_recovery_clear(void *const *subpipe)
{
	memset(subpipe[0] + FW27_TA_RECORDS, 0, FW27_NR_SLOT_RECORDS * FW27_TA_RECORD);
	memset(subpipe[0] + FW27_TA_PARTIAL, 0, FW27_TA_PROGRESS - FW27_TA_PARTIAL);
	memset(subpipe[0] + FW27_TA_PROGRESS, 0, FW27_PROGRESS_SIZE);
	memset(subpipe[1] + FW27_3D_RECORDS, 0, FW27_NR_SLOT_RECORDS * FW27_3D_RECORD);
	memset(subpipe[1] + FW27_3D_PARTIAL, 0, FW27_3D_PROGRESS - FW27_3D_PARTIAL);
	memset(subpipe[1] + FW27_3D_PROGRESS, 0, FW27_PROGRESS_SIZE);
	memset(subpipe[2] + FW27_CDM_RECORDS, 0, FW27_NR_SLOT_RECORDS * FW27_CDM_RECORD);
	memset(subpipe[2] + FW27_CDM_PROGRESS, 0, FW27_PROGRESS_SIZE);
}
