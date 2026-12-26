// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cred.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uidgid.h>

#include "agx_device.h"
#include "agx_uapi.h"

#define AGX_SPACES_PER_FILE	16
#define AGX_SPACES_PER_USER	40
#define AGX_QUEUES_PER_FILE	256
#define AGX_QUEUES_PER_USER	768
#define AGX_STAMPS_PER_FILE	SZ_4M
#define AGX_STAMPS_PER_USER	AGX_TIMESTAMP_SLICE
#define AGX_STAMP_COUNT_PER_FILE	4096
#define AGX_STAMP_COUNT_PER_USER	16384
#define AGX_KEEP_FREE		16

static u64 agx_limit(enum agx_res r, bool user)
{
	u64 ram = (u64)totalram_pages() << PAGE_SHIFT;

	switch (r) {
	case AGX_RES_SPACES:
		return user ? AGX_SPACES_PER_USER : AGX_SPACES_PER_FILE;
	case AGX_RES_QUEUES:
		return user ? AGX_QUEUES_PER_USER : AGX_QUEUES_PER_FILE;
	case AGX_RES_STAMPS:
		return user ? AGX_STAMPS_PER_USER : AGX_STAMPS_PER_FILE;
	case AGX_RES_STAMP_COUNT:
		return user ? AGX_STAMP_COUNT_PER_USER : AGX_STAMP_COUNT_PER_FILE;
	case AGX_RES_MEMORY:
		return user ? ram / 2 : ram / 4;
	case AGX_RES_TOTAL:
		return ram / 4 * 3;
	default:
		return 0;
	}
}

static bool agx_take(atomic64_t *used, u64 n, u64 limit)
{
	if (atomic64_add_return(n, used) <= limit)
		return true;
	atomic64_sub(n, used);
	return false;
}

static int agx_charge_one(struct agx_usage *u, enum agx_res r, u64 n)
{
	if (!agx_take(&u->used[r], n, agx_limit(r, false)))
		return -ENOSPC;
	if (u->user && !agx_take(&u->user->used[r], n, agx_limit(r, true))) {
		atomic64_sub(n, &u->used[r]);
		return -ENOSPC;
	}
	return 0;
}

static void agx_uncharge_one(struct agx_usage *u, enum agx_res r, u64 n)
{
	atomic64_sub(n, &u->used[r]);
	if (u->user)
		atomic64_sub(n, &u->user->used[r]);
}

bool agx_room_take(struct agx_usage *u, u64 n)
{
	u64 keep = ((u64)totalram_pages() << PAGE_SHIFT) / AGX_KEEP_FREE;
	atomic64_t *taken;

	if (!n || !u || !u->user)
		return true;
	taken = &u->user->adev->room_taken;
	if (atomic64_add_return(n, taken) + keep <= (u64)si_mem_available() << PAGE_SHIFT)
		return true;
	atomic64_sub(n, taken);
	return false;
}

void agx_room_give(struct agx_usage *u, u64 n)
{
	if (u && u->user)
		atomic64_sub(n, &u->user->adev->room_taken);
}

int agx_charge(struct agx_usage *u, enum agx_res r, u64 n)
{
	int ret;

	ret = agx_charge_one(u, r, n);
	if (ret || r != AGX_RES_MEMORY)
		return ret;
	ret = agx_charge_one(u, AGX_RES_TOTAL, n);
	if (ret)
		agx_uncharge_one(u, r, n);
	return ret;
}

void agx_uncharge(struct agx_usage *u, enum agx_res r, u64 n)
{
	agx_uncharge_one(u, r, n);
	if (r == AGX_RES_MEMORY)
		agx_uncharge_one(u, AGX_RES_TOTAL, n);
}

static struct agx_user *agx_user_get(struct agx_device *adev, kuid_t uid)
{
	struct agx_user *user, *fresh;

	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL_ACCOUNT);
	if (!fresh)
		return NULL;
	spin_lock(&adev->users_lock);
	list_for_each_entry(user, &adev->users, node) {
		if (uid_eq(user->uid, uid)) {
			user->files++;
			spin_unlock(&adev->users_lock);
			kfree(fresh);
			return user;
		}
	}
	fresh->adev = adev;
	fresh->uid = uid;
	fresh->files = 1;
	list_add(&fresh->node, &adev->users);
	spin_unlock(&adev->users_lock);
	return fresh;
}

static void agx_user_put(struct agx_user *user)
{
	struct agx_device *adev = user->adev;
	bool last;

	spin_lock(&adev->users_lock);
	last = !--user->files;
	if (last)
		list_del(&user->node);
	spin_unlock(&adev->users_lock);
	if (last)
		kfree(user);
}

struct agx_usage *agx_usage_new(struct agx_device *adev)
{
	struct agx_usage *u;

	u = kzalloc(sizeof(*u), GFP_KERNEL_ACCOUNT);
	if (!u)
		return NULL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID)) {
		u->user = agx_user_get(adev, current_uid());
		if (!u->user) {
			kfree(u);
			return NULL;
		}
	}
	kref_init(&u->ref);
	get_task_comm(u->comm, current);
	u->pid = task_tgid_nr(current);
	u->trial_gen = READ_ONCE(adev->trial_gen) - 1;
	u->dropped_gen = u->trial_gen;
	return u;
}

static void agx_usage_free(struct kref *ref)
{
	struct agx_usage *u = container_of(ref, struct agx_usage, ref);

	if (u->user)
		agx_user_put(u->user);
	kfree(u);
}

void agx_usage_put(struct agx_usage *u)
{
	kref_put(&u->ref, agx_usage_free);
}
