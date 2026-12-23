// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/tlbflush.h>

#include "agx_device.h"
#include "agx_fw.h"
#include "agx_lane.h"
#include "agx_payload.h"
#include "agx_uat.h"

#define AGX_CDM_CONTEXT		1
#define AGX_CDM_UUID		2
#define AGX_CDM_POOL_ID		3
#define AGX_CDM_JOBS		4
#define AGX_CDM_CLIENT		0x7200000000ULL
#define AGX_CDM_CLIENT_STRIDE	0x40000
#define AGX_CDM_STREAM		0x7205200000ULL
#define AGX_CDM_STREAM_END	0x40000000
#define AGX_CDM_TIMEOUT_MS	3000

#define AGX_DISPATCH_FW		"agx/dispatch.bin"
#define AGX_DISPATCH_MAGIC	0x44584741
#define AGX_DISPATCH_SEED2	0x0badc0de
#define AGX_DISPATCH_HASH	0x9e3779b1
#define AGX_DISPATCH_SHOWN	4

struct agx_cdm {
	struct agx_lane lane;
	struct agx_pool pool;
	struct agx_work work[AGX_CDM_JOBS];
	void *stream;
	void *times;
	u64 times_va;
};

static int agx_cdm_client_alloc(void *ctx, u64 va, size_t size, u64 prot, void **cpu)
{
	struct agx_device *adev = ctx;

	if (cpu)
		return agx_alloc_at(adev, &adev->ctx1_low, va, size, prot, cpu, NULL);
	return agx_alloc_pages(adev, &adev->ctx1_low, va, size, prot);
}

static int agx_cdm_setup(struct agx_device *adev)
{
	struct agx_cdm *c;
	__le32 *stream;
	unsigned int n;
	int ret;

	c = devm_kzalloc(adev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	ret = agx_cdm_pool_init(adev, &c->pool, agx_cdm_client_alloc, adev, AGX_CDM_POOL_ID) ?:
	      agx_lane_init(adev, &c->lane, AGX_CDM_UUID, AGX_LANE_EVENT(0)) ?:
	      agx_cdm_client_alloc(adev, AGX_CDM_STREAM, AGX_UAT_PAGE, AGX_PROT_GPU_SHARED_RO,
				   &c->stream);
	if (ret)
		return ret;
	for (n = 0; n < AGX_CDM_JOBS; n++) {
		ret = agx_work_init(adev, &c->work[n], agx_cdm_client_alloc, adev,
				    AGX_CDM_CLIENT + n * AGX_CDM_CLIENT_STRIDE);
		if (ret)
			return ret;
	}
	stream = c->stream;
	stream[0] = cpu_to_le32(AGX_CDM_STREAM_END);
	stream[1] = 0;
	c->times = adev->timestamps;
	c->times_va = adev->timestamps_va;
	adev->cdm = c;
	return 0;
}

struct agx_cdm_stream {
	u64 start;
	u64 end;
	u64 samplers;
	u32 nr_samplers;
};

static int agx_cdm_run(struct agx_device *adev, const struct agx_cdm_stream *stream, u64 *t0,
		       u64 *t1)
{
	struct agx_cdm *c = adev->cdm;
	unsigned int n = c->lane.published;
	struct agx_cdm_args a = {
		.lane = &c->lane,
		.pool = &c->pool,
		.stream = stream->start,
		.stream_end = stream->end,
		.samplers = stream->samplers,
		.nr_samplers = stream->nr_samplers,
		.context = AGX_CDM_CONTEXT,
	};
	struct agx_cdm_ticket t;
	struct agx_cdm_state s;
	void *times;
	ktime_t start;
	int ret;

	if (n == AGX_CDM_JOBS)
		return -ENOSPC;
	a.work = &c->work[n];
	a.time_start = c->times_va + n * 2 * sizeof(u64);
	a.time_end = a.time_start + sizeof(u64);
	times = c->times + n * 2 * sizeof(u64);
	memset(times, 0, 2 * sizeof(u64));
	start = ktime_get();
	ret = agx_cdm_publish(adev, &a, &t);
	if (ret)
		return ret;
	while (!agx_cdm_released(adev, &a, &t, &s)) {
		if (READ_ONCE(adev->crashed))
			return -EIO;
		if (ktime_ms_delta(ktime_get(), start) > AGX_CDM_TIMEOUT_MS) {
			agx_cdm_report(adev, &a, &s, "stalled");
			return -ETIMEDOUT;
		}
		usleep_range(500, 1000);
	}
	agx_cdm_report(adev, &a, &s, "released");
	*t0 = le64_to_cpu(READ_ONCE(*(__le64 *)times));
	*t1 = le64_to_cpu(READ_ONCE(*(__le64 *)(times + 8)));
	if (*t1 < *t0) {
		dev_err(adev->dev, "compute job %u ended at %llu ns, before its start at %llu ns\n",
			n, *t1, *t0);
		return -EPROTO;
	}
	dev_info(adev->dev, "firmware retired compute job %u in %lld ms\n", n,
		 ktime_ms_delta(ktime_get(), start));
	return 0;
}

int agx_compute(struct agx_device *adev)
{
	struct agx_cdm_stream empty = {
		.start = AGX_CDM_STREAM,
		.end = AGX_CDM_STREAM + 2 * sizeof(u32),
	};
	u64 t0, t1;
	int ret;

	ret = agx_cdm_setup(adev);
	if (ret)
		return ret;
	return agx_cdm_run(adev, &empty, &t0, &t1);
}

struct agx_dispatch_head {
	struct agx_payload_head h;
	__le64 stream;
	__le64 stream_end;
	__le64 samplers;
	__le32 nr_samplers;
	__le32 pad1;
	__le64 out;
	__le32 words;
	__le32 seed;
	__le64 seed_va;
	__le64 guard_lo;
	__le64 guard_hi;
	__le32 guard_words;
	__le32 guard;
} __packed;

static int agx_dispatch_check(struct agx_device *adev, struct agx_payload *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	u32 words = le32_to_cpu(h->words), guard_words = le32_to_cpu(h->guard_words);
	u32 guard = le32_to_cpu(h->guard);
	const __le32 *out, *lo, *hi;
	unsigned int i, bad = 0, bad_guard = 0;

	out = agx_payload_cpu(d, le64_to_cpu(h->out), words * sizeof(u32));
	lo = agx_payload_cpu(d, le64_to_cpu(h->guard_lo), guard_words * sizeof(u32));
	hi = agx_payload_cpu(d, le64_to_cpu(h->guard_hi), guard_words * sizeof(u32));
	if (!out || !lo || !hi)
		return -EINVAL;
	for (i = 0; i < words; i++) {
		u32 want = (i * AGX_DISPATCH_HASH) ^ seed, got = le32_to_cpu(READ_ONCE(out[i]));

		if (got != want && bad++ < AGX_DISPATCH_SHOWN)
			dev_err(adev->dev, "word %u is %#010x, not %#010x\n", i, got, want);
	}
	for (i = 0; i < guard_words; i++) {
		bad_guard += le32_to_cpu(READ_ONCE(lo[i])) != guard;
		bad_guard += le32_to_cpu(READ_ONCE(hi[i])) != guard;
	}
	if (bad || bad_guard) {
		dev_err(adev->dev, "seed %#x: %u of %u words wrong, %u guard words changed\n", seed,
			bad, words, bad_guard);
		return -EPROTO;
	}
	return 0;
}

static int agx_dispatch_reset(struct agx_payload *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	u32 words = le32_to_cpu(h->words);
	__le32 *out, *s;
	unsigned int i;

	out = agx_payload_cpu(d, le64_to_cpu(h->out), words * sizeof(u32));
	s = agx_payload_cpu(d, le64_to_cpu(h->seed_va), sizeof(u32));
	if (!out || !s)
		return -EINVAL;
	for (i = 0; i < words; i++)
		out[i] = h->guard;
	*s = cpu_to_le32(seed);
	return 0;
}

static int agx_dispatch_once(struct agx_device *adev, struct agx_payload *d, u32 seed)
{
	const struct agx_dispatch_head *h = d->head;
	struct agx_cdm_stream stream = {
		.start = le64_to_cpu(h->stream),
		.end = le64_to_cpu(h->stream_end),
		.samplers = le64_to_cpu(h->samplers),
		.nr_samplers = le32_to_cpu(h->nr_samplers),
	};
	u64 t0, t1;
	int ret;

	ret = agx_dispatch_reset(d, seed) ?:
	      agx_cdm_run(adev, &stream, &t0, &t1) ?:
	      agx_dispatch_check(adev, d, seed);
	if (ret)
		return ret;
	dev_info(adev->dev, "dispatch with seed %#x: all %u words right, guards intact, %llu ns on the GPU\n",
		 seed, le32_to_cpu(h->words), t1 - t0);
	return 0;
}

int agx_dispatch(struct agx_device *adev)
{
	struct agx_payload d = {};
	const struct agx_dispatch_head *h;
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, AGX_DISPATCH_FW, adev->dev);
	if (ret)
		return ret;
	ret = agx_payload_load(adev, fw, AGX_DISPATCH_MAGIC, sizeof(*h), &d) ?:
	      agx_payload_map(adev, &d, AGX_CDM_CONTEXT);
	if (!ret) {
		h = d.head;
		ret = agx_dispatch_once(adev, &d, le32_to_cpu(h->seed)) ?:
		      agx_dispatch_once(adev, &d, AGX_DISPATCH_SEED2);
	}
	if (!ret)
		agx_payload_free(adev, &d, AGX_CDM_CONTEXT);
	release_firmware(fw);
	return ret;
}
