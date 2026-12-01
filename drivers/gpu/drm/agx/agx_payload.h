/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __AGX_PAYLOAD_H__
#define __AGX_PAYLOAD_H__

#include <linux/types.h>

struct agx_device;
struct firmware;

struct agx_payload_head {
	__le32 magic;
	__le32 version;
	__le32 nr_objects;
	__le32 nr_binds;
	__le32 nr_chunks;
	__le32 pad;
} __packed;

struct agx_payload_bind {
	__le32 object;
	__le32 flags;
	__le64 offset;
	__le64 range;
	__le64 va;
} __packed;

struct agx_payload {
	const void *head;
	const struct agx_payload_bind *binds;
	unsigned int nr_objects;
	unsigned int nr_binds;
	unsigned int nr_mapped;
	void **cpu;
	u64 *size;
	u64 *pa;
};

int agx_payload_load(struct agx_device *adev, const struct firmware *fw, u32 magic,
		     size_t head_size, struct agx_payload *p);
int agx_payload_map(struct agx_device *adev, struct agx_payload *p, u32 context);
void agx_payload_free(struct agx_device *adev, struct agx_payload *p, u32 context);
void *agx_payload_cpu(const struct agx_payload *p, u64 va, u64 len);

#endif
