// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_uat.h"
#include "agx_uapi.h"

#define AGX_SGX_BOOT_ENABLE0	0x1000104
#define AGX_SGX_BOOT_ENABLE1	0x1000108
#define AGX_SGX_BOOT_MODE	0xd06030
#define AGX_SGX_BOOT_MODE_VALUE	6
#define AGX_NR_EPS		256
#define AGX_SHOWN_WORDS		8
#define AGX_SETTLE_MS		500
#define AGX_STATUS_WORDS	8
#define AGX_CRASH_HEADER	0x20
#define AGX_CRASH_SECTION	0x10
#define AGX_CRASH_LINE		16
#define AGX_CRASH_LINES		256
#define AGX_FW_VA_BASE		0xfffffc0000000000ULL
#define AGX_ROOT_ENTRIES	64
#define AGX_TABLE_ENTRIES	2048

static void agx_dump_crashlog(struct agx_device *adev, const u8 *log, size_t size)
{
	size_t off = AGX_CRASH_HEADER, i, lines = 0;

	while (off + AGX_CRASH_SECTION <= size && lines < AGX_CRASH_LINES) {
		u32 fourcc = get_unaligned_le32(log + off);
		u32 len = get_unaligned_le32(log + off + 12);

		if (len < AGX_CRASH_SECTION || len > size - off)
			break;
		dev_info(adev->dev, "crash log %c%c%c%c at %#zx, %u bytes\n", fourcc >> 24,
			 (fourcc >> 16) & 0xff, (fourcc >> 8) & 0xff, fourcc & 0xff, off, len);
		for (i = AGX_CRASH_SECTION; i < len && lines < AGX_CRASH_LINES; i += AGX_CRASH_LINE) {
			size_t n = min_t(size_t, AGX_CRASH_LINE, len - i);

			if (!memchr_inv(log + off + i, 0, n))
				continue;
			dev_info(adev->dev, "  +%#05zx: %*ph\n", i - AGX_CRASH_SECTION, (int)n,
				 log + off + i);
			lines++;
		}
		off += len;
	}
}

static void agx_rtkit_crashed(void *cookie, const void *log, size_t size)
{
	struct agx_device *adev = cookie;

	WRITE_ONCE(adev->crashed, true);
	if (READ_ONCE(adev->registered))
		agx_uapi_kick(adev);
	dev_err(adev->dev, "GPU firmware crashed, %zu-byte crash log\n", size);
	if (log)
		agx_dump_crashlog(adev, log, size);
}

static void agx_rtkit_message(void *cookie, u8 ep, u64 msg)
{
	struct agx_device *adev = cookie;

	atomic_inc(&adev->messages);
	if (ep == AGX_EP_FIRMWARE && READ_ONCE(adev->registered)) {
		agx_uapi_kick(adev);
		return;
	}
	dev_info_ratelimited(adev->dev, "endpoint %#x sent %#018llx\n", ep, msg);
}

static bool agx_rtkit_message_early(void *cookie, u8 ep, u64 msg)
{
	struct agx_device *adev = cookie;

	if (ep != AGX_EP_FIRMWARE || !READ_ONCE(adev->registered))
		return false;
	atomic_inc(&adev->messages);
	agx_uapi_kick(adev);
	return true;
}

static bool agx_in_region(struct agx_device *adev, enum agx_region region,
			  dma_addr_t iova, size_t size)
{
	struct resource *r = &adev->region[region];
	u64 start = r->start, len = resource_size(r);

	return size && iova >= start && size <= len && iova - start <= len - size;
}

static int agx_rtkit_shmem_setup(void *cookie, struct apple_rtkit_shmem *bfr)
{
	struct agx_device *adev = cookie;

	if (!bfr->iova ||
	    (!agx_in_region(adev, AGX_REGION_FW_DATA, bfr->iova, bfr->size) &&
	     !agx_in_region(adev, AGX_REGION_FW_SHARED_RO, bfr->iova, bfr->size))) {
		dev_err(adev->dev, "refused firmware buffer %pad+%#zx outside the firmware's data\n",
			&bfr->iova, bfr->size);
		return -EINVAL;
	}
	bfr->buffer = memremap(bfr->iova, bfr->size, MEMREMAP_WB);
	if (!bfr->buffer)
		return -ENOMEM;
	bfr->is_mapped = true;
	dev_info(adev->dev, "firmware buffer %pad+%#zx\n", &bfr->iova, bfr->size);
	return 0;
}

static void agx_rtkit_shmem_destroy(void *cookie, struct apple_rtkit_shmem *bfr)
{
	if (bfr->buffer)
		memunmap(bfr->buffer);
}

static const struct apple_rtkit_ops agx_rtkit_ops = {
	.quirks = APPLE_RTKIT_QUIRK_EARLY_CRASHLOG,
	.crashed = agx_rtkit_crashed,
	.recv_message = agx_rtkit_message,
	.recv_message_early = agx_rtkit_message_early,
	.shmem_setup = agx_rtkit_shmem_setup,
	.shmem_destroy = agx_rtkit_shmem_destroy,
};

static void agx_log_endpoints(struct agx_device *adev)
{
	char list[3 * AGX_NR_EPS + 1] = "";
	int ep, len = 0;

	for (ep = 0; ep < AGX_NR_EPS; ep++)
		if (apple_rtkit_has_endpoint(adev->rtk, ep))
			len += scnprintf(list + len, sizeof(list) - len, " %02x", ep);
	dev_info(adev->dev, "endpoints:%s\n", list);
}

static void agx_observe_region(struct agx_device *adev, enum agx_region region)
{
	struct resource *r = &adev->region[region];
	size_t words = resource_size(r) / sizeof(u64), nonzero = 0, n;
	const u64 *map;

	if (region == AGX_REGION_HANDOFF)
		map = adev->handoff;
	else
		map = memremap(r->start, resource_size(r), MEMREMAP_WC);
	if (!map) {
		dev_warn(adev->dev, "cannot map %s\n", agx_region_names[region]);
		return;
	}
	for (n = 0; n < words; n++) {
		u64 v = READ_ONCE(map[n]);

		if (!v)
			continue;
		if (nonzero++ < AGX_SHOWN_WORDS)
			dev_info(adev->dev, "%s +%#zx: %#018llx\n",
				 agx_region_names[region], n * sizeof(u64), v);
	}
	dev_info(adev->dev, "%s: %zu of %zu words nonzero\n",
		 agx_region_names[region], nonzero, words);
	if (map != adev->handoff)
		memunmap((void *)map);
}

static const u64 *agx_pt_table(struct resource *r, const u64 *pt, u64 entry)
{
	u64 pa = entry & AGX_PTE_ADDR;

	if ((entry & AGX_PTE_VALID) != AGX_PTE_VALID || pa < r->start || pa > r->end)
		return NULL;
	return pt + (pa - r->start) / sizeof(u64);
}

int agx_doorbell(struct agx_device *adev, u64 msg)
{
	ktime_t end = ktime_add_ms(ktime_get(), 2000);
	int ret;

	for (;;) {
		ret = apple_rtkit_send_message(adev->rtk, AGX_EP_DOORBELL, msg, NULL, false);
		if ((ret != -ETIMEDOUT && ret != -ERESTARTSYS && ret != -EINTR) ||
		    ktime_after(ktime_get(), end))
			break;
		dev_warn_ratelimited(adev->dev, "doorbell send failed (%d), retrying\n", ret);
		usleep_range(1000, 2000);
	}
	return ret;
}

int agx_fw_translate(struct agx_device *adev, u64 va, u64 *pa)
{
	struct resource *r = &adev->region[AGX_REGION_PAGETABLES];
	u64 off = va - AGX_FW_VA_BASE;
	const u64 *pt, *l2, *l3;
	int ret = -ENOENT;
	u64 e;

	if (va < AGX_FW_VA_BASE)
		return -EINVAL;
	pt = memremap(r->start, resource_size(r), MEMREMAP_WC);
	if (!pt)
		return -ENOMEM;
	l2 = agx_pt_table(r, pt, READ_ONCE(pt[(off >> 36) % AGX_ROOT_ENTRIES]));
	l3 = l2 ? agx_pt_table(r, pt, READ_ONCE(l2[(off >> 25) % AGX_TABLE_ENTRIES])) : NULL;
	if (l3) {
		e = READ_ONCE(l3[(off >> 14) % AGX_TABLE_ENTRIES]);
		if ((e & AGX_PTE_VALID) == AGX_PTE_VALID) {
			*pa = (e & AGX_PTE_ADDR) | (va & (AGX_UAT_PAGE - 1));
			ret = 0;
		}
	}
	memunmap((void *)pt);
	if (ret)
		ret = agx_space_translate(&adev->fw_space, va, pa);
	return ret;
}

u64 agx_fw_text(struct agx_device *adev)
{
	struct resource *r = &adev->region[AGX_REGION_PAGETABLES];
	u64 text = adev->region[AGX_REGION_FW_TEXT].start, va = 0;
	const u64 *pt, *l2, *l3;
	int i, j, k;

	pt = memremap(r->start, resource_size(r), MEMREMAP_WC);
	if (!pt)
		return 0;
	for (i = 0; !va && i < AGX_ROOT_ENTRIES; i++) {
		l2 = agx_pt_table(r, pt, READ_ONCE(pt[i]));
		for (j = 0; !va && l2 && j < AGX_TABLE_ENTRIES; j++) {
			l3 = agx_pt_table(r, pt, READ_ONCE(l2[j]));
			for (k = 0; !va && l3 && k < AGX_TABLE_ENTRIES; k++) {
				u64 e = READ_ONCE(l3[k]);

				if ((e & AGX_PTE_VALID) == AGX_PTE_VALID && (e & AGX_PTE_ADDR) == text)
					va = AGX_FW_VA_BASE + ((u64)i << 36) + ((u64)j << 25) +
					     ((u64)k << 14);
			}
		}
	}
	memunmap((void *)pt);
	return va;
}

static void agx_log_fw_text(struct agx_device *adev)
{
	u64 va = agx_fw_text(adev);

	if (va)
		dev_info(adev->dev, "firmware text at VA %#llx\n", va);
}

static void agx_observe(struct agx_device *adev)
{
	u64 receipt;
	bool ready;

	ready = adev->fw->ops->handoff_ready(adev->handoff, &receipt);
	dev_info(adev->dev, "ASC control %#x status %#x; handoff +8 %#llx%s\n",
		 readl(adev->asc + AGX_ASC_CPU_CONTROL), readl(adev->asc + AGX_ASC_CPU_STATUS),
		 receipt, ready ? ", the firmware's receipt" : "");
	if (adev->status_a) {
		const volatile __le32 *a = adev->status_a;
		u32 w[AGX_STATUS_WORDS];
		int i;

		for (i = 0; i < AGX_STATUS_WORDS; i++)
			w[i] = le32_to_cpu(a[i]);
		dev_info(adev->dev, "status A: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}
	agx_observe_region(adev, AGX_REGION_HANDOFF);
	agx_observe_region(adev, AGX_REGION_TTBS);
	agx_observe_region(adev, AGX_REGION_L2);
	agx_observe_region(adev, AGX_REGION_PAGETABLES);
	agx_log_fw_text(adev);
}

static int agx_wedge(struct agx_device *adev, const char *step, int err)
{
	adev->wedged = true;
	dev_err(adev->dev, "stopped at %s: %pe%s; the GPU stays down until reboot\n",
		step, ERR_PTR(err), READ_ONCE(adev->crashed) ? ", firmware crashed" : "");
	agx_observe(adev);
	return 0;
}

int agx_boot(struct agx_device *adev, enum agx_stop stop)
{
	struct device *dev = adev->dev;
	struct resource *h = &adev->region[AGX_REGION_HANDOFF];
	ktime_t start;
	int ret;

	if (resource_size(h) < adev->fw->sizes->handoff)
		return dev_err_probe(dev, -EINVAL, "handoff region %pR too small\n", h);

	adev->rtk = apple_rtkit_init(dev, adev, NULL, 0, &agx_rtkit_ops);
	if (IS_ERR(adev->rtk))
		return dev_err_probe(dev, PTR_ERR(adev->rtk), "no RTKit\n");

	adev->handoff = memremap(h->start, resource_size(h), MEMREMAP_WC);
	if (!adev->handoff) {
		apple_rtkit_free(adev->rtk);
		return -ENOMEM;
	}
	adev->fw->ops->handoff(adev->handoff);
	wmb();

	writel(readl(adev->sgx + AGX_SGX_BOOT_ENABLE0) | BIT(0), adev->sgx + AGX_SGX_BOOT_ENABLE0);
	writel(readl(adev->sgx + AGX_SGX_BOOT_ENABLE1) | BIT(0), adev->sgx + AGX_SGX_BOOT_ENABLE1);
	writel(AGX_SGX_BOOT_MODE_VALUE, adev->sgx + AGX_SGX_BOOT_MODE);

	__module_get(THIS_MODULE);
	start = ktime_get();
	writel(adev->asc_control | AGX_ASC_CPU_RUN, adev->asc + AGX_ASC_CPU_CONTROL);

	ret = apple_rtkit_boot(adev->rtk);
	if (ret)
		return agx_wedge(adev, "RTKit boot", ret);
	ret = apple_rtkit_start_ep(adev->rtk, AGX_EP_FIRMWARE);
	if (ret)
		return agx_wedge(adev, "endpoint 0x20", ret);
	ret = apple_rtkit_start_ep(adev->rtk, AGX_EP_DOORBELL);
	if (ret)
		return agx_wedge(adev, "endpoint 0x21", ret);

	dev_info(dev, "transport up in %lld ms\n", ktime_ms_delta(ktime_get(), start));
	agx_log_endpoints(adev);

	if (stop >= AGX_STOP_INIT) {
		ret = agx_init(adev);
		if (ret)
			return agx_wedge(adev, "init", ret);
	}
	if (stop >= AGX_STOP_CONTROL) {
		ret = agx_control(adev);
		if (ret)
			return agx_wedge(adev, "control", ret);
	}
	if (stop >= AGX_STOP_FLIST) {
		ret = agx_flist(adev);
		if (ret)
			return agx_wedge(adev, "flist", ret);
	}
	if (stop >= AGX_STOP_BARRIER) {
		ret = agx_barrier(adev);
		if (ret)
			return agx_wedge(adev, "barrier", ret);
	}
	if (stop >= AGX_STOP_COMPUTE) {
		ret = agx_compute(adev);
		if (ret)
			return agx_wedge(adev, "compute", ret);
	}
	if (stop >= AGX_STOP_DISPATCH) {
		ret = agx_dispatch(adev);
		if (ret == -ENOENT && stop > AGX_STOP_DISPATCH)
			dev_info(dev, "no captured dispatch installed, skipping its self-test\n");
		else if (ret)
			return agx_wedge(adev, "dispatch", ret);
	}
	if (stop >= AGX_STOP_RENDER) {
		ret = agx_render(adev);
		if (ret == -ENOENT && stop > AGX_STOP_RENDER)
			dev_info(dev, "no captured render installed, skipping its self-test\n");
		else if (ret)
			return agx_wedge(adev, "render", ret);
	}
	if (stop >= AGX_STOP_UAPI) {
		ret = agx_uapi_register(adev);
		if (ret)
			return agx_wedge(adev, "uapi", ret);
	}

	msleep(AGX_SETTLE_MS);
	agx_observe(adev);
	dev_info(dev, "milestone %s reached, %d firmware messages; stopping here\n",
		 agx_stop_names[stop], atomic_read(&adev->messages));
	return 0;
}
