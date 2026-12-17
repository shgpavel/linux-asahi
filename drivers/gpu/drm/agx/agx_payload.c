// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_payload.h"
#include "agx_uat.h"

#define AGX_PAYLOAD_WRITE	BIT(2)
#define AGX_PAYLOAD_KNOWN	(BIT(1) | BIT(2))
#define AGX_PAYLOAD_MAX		SZ_16M

struct agx_payload_chunk {
	__le32 object;
	__le32 pad;
	__le64 offset;
	__le64 size;
	__le64 data;
} __packed;

void *agx_payload_cpu(const struct agx_payload *p, u64 va, u64 len)
{
	unsigned int i;

	for (i = 0; i < p->nr_binds; i++) {
		const struct agx_payload_bind *b = &p->binds[i];
		u64 bva = le64_to_cpu(b->va), range = le64_to_cpu(b->range);

		if (va >= bva && va + len <= bva + range)
			return p->cpu[le32_to_cpu(b->object)] + le64_to_cpu(b->offset) + (va - bva);
	}
	return NULL;
}

int agx_payload_load(struct agx_device *adev, const struct firmware *fw, u32 magic,
		     size_t head_size, struct agx_payload *p)
{
	const struct agx_payload_head *h = (const void *)fw->data;
	const struct agx_payload_chunk *chunks;
	const __le64 *sizes;
	unsigned int i, nr_chunks;
	size_t need;
	dma_addr_t dma;

	if (fw->size < head_size || head_size < sizeof(*h) || le32_to_cpu(h->magic) != magic ||
	    le32_to_cpu(h->version) != 1)
		return -EINVAL;
	p->head = h;
	p->nr_objects = le32_to_cpu(h->nr_objects);
	p->nr_binds = le32_to_cpu(h->nr_binds);
	nr_chunks = le32_to_cpu(h->nr_chunks);
	if (p->nr_objects > 256 || p->nr_binds > 256 || nr_chunks > 4096)
		return -EINVAL;
	need = head_size + p->nr_objects * sizeof(u64) + p->nr_binds * sizeof(*p->binds) +
	       nr_chunks * sizeof(*chunks);
	if (fw->size < need)
		return -EINVAL;
	sizes = (const void *)fw->data + head_size;
	p->binds = (const void *)(sizes + p->nr_objects);
	chunks = (const void *)(p->binds + p->nr_binds);

	p->cpu = devm_kcalloc(adev->dev, p->nr_objects, sizeof(*p->cpu), GFP_KERNEL);
	p->size = devm_kcalloc(adev->dev, p->nr_objects, sizeof(*p->size), GFP_KERNEL);
	p->pa = devm_kcalloc(adev->dev, p->nr_objects, sizeof(*p->pa), GFP_KERNEL);
	if (!p->cpu || !p->size || !p->pa)
		return -ENOMEM;
	for (i = 0; i < p->nr_objects; i++) {
		p->size[i] = le64_to_cpu(sizes[i]);
		if (!p->size[i] || p->size[i] % AGX_UAT_PAGE || p->size[i] > AGX_PAYLOAD_MAX)
			return -EINVAL;
		p->cpu[i] = dma_alloc_coherent(adev->dev, p->size[i], &dma, GFP_KERNEL);
		if (!p->cpu[i])
			return -ENOMEM;
		p->pa[i] = dma;
	}
	for (i = 0; i < nr_chunks; i++) {
		const struct agx_payload_chunk *k = &chunks[i];
		u32 o = le32_to_cpu(k->object);
		u64 off = le64_to_cpu(k->offset), n = le64_to_cpu(k->size);
		u64 data = le64_to_cpu(k->data);

		if (o >= p->nr_objects || off + n > p->size[o] || data + n > fw->size)
			return -EINVAL;
		memcpy(p->cpu[o] + off, fw->data + data, n);
	}
	return 0;
}

int agx_payload_map(struct agx_device *adev, struct agx_payload *p, u32 context)
{
	unsigned int i;
	int ret;

	for (i = 0; i < p->nr_binds; i++) {
		const struct agx_payload_bind *b = &p->binds[i];
		u32 o = le32_to_cpu(b->object), flags = le32_to_cpu(b->flags);
		u64 off = le64_to_cpu(b->offset), range = le64_to_cpu(b->range);
		u64 va = le64_to_cpu(b->va);

		if (o >= p->nr_objects || flags & ~AGX_PAYLOAD_KNOWN || off + range > p->size[o] ||
		    (off | range | va) % AGX_UAT_PAGE)
			return -EINVAL;
		ret = agx_space_map(&adev->ctx1_low, va, p->pa[o] + off, range,
				    flags & AGX_PAYLOAD_WRITE ? AGX_PROT_GPU_SHARED_RW :
								AGX_PROT_GPU_SHARED_RO);
		if (ret) {
			dev_err(adev->dev, "cannot map %#llx+%#llx: %d\n", va, range, ret);
			return ret;
		}
		p->nr_mapped = i + 1;
	}
	wmb();
	dsb(sy);
	__tlbi(aside1os, AGX_ASID(context));
	dsb(sy);
	isb();
	return 0;
}

void agx_payload_free(struct agx_device *adev, struct agx_payload *p, u32 context)
{
	unsigned int i;

	for (i = 0; i < p->nr_mapped; i++) {
		agx_space_unmap(&adev->ctx1_low, le64_to_cpu(p->binds[i].va),
				le64_to_cpu(p->binds[i].range));
		agx_uat_flush_global(le64_to_cpu(p->binds[i].va), le64_to_cpu(p->binds[i].range));
	}
	p->nr_mapped = 0;
	for (i = 0; i < p->nr_objects; i++)
		if (p->cpu && p->cpu[i])
			dma_free_coherent(adev->dev, p->size[i], p->cpu[i], p->pa[i]);
}
