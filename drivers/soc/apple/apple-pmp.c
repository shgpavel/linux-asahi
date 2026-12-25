// SPDX-License-Identifier: GPL-2.0-only OR MIT

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/irq_work.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/apple/pmp.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define PMP_EP			0x20
#define PMP_CPU_CONTROL		0x44
#define PMP_CPU_RUN		BIT(4)
#define PMP_BOOTARGS_OFFSET	0x22c
#define PMP_BOOTARGS_SIZE	0x230

#define PMP_MSG_OPC		GENMASK_ULL(55, 48)
#define PMP_MSG_IOVA		GENMASK_ULL(47, 0)
#define PMP_MSG_MALLOC_SIZE	GENMASK_ULL(23, 0)
#define PMP_MSG_INDEX		GENMASK_ULL(15, 0)
#define PMP_MSG_ACK		1

#define PMP_DESC_NAME		0x30
#define PMP_DESC_SIZE		0x40
#define PMP_DESC_KEY		0x48
#define PMP_DESC_LEN		0x4c
#define PMP_DONE_ACK		8
#define PMP_MAX_KEYS		4096

#define PMP_EVENT_ENABLES	2
#define PMP_EVENT_REQUEST	BIT(1)
#define PMP_VOTE_DCS		GENMASK(3, 0)
#define PMP_VOTE_SOC		GENMASK(7, 4)
#define PMP_VOTE_TICK_MS	20
#define PMP_VOTE_WINDOW		5
#define PMP_VOTE_HOLD_MS	80
#define PMP_VOTE_SETTLE_MS	40
#define PMP_VOTE_REPEAT_MS	1000
#define PMP_VOTE_LOW_CHECKS	3
#define PMP_STATE_TARGET	0x58
#define PMP_STATE_REAL		0x60

#define PMP_FOURCC(a, b, c, d)	((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))

enum pmp_voter {
	PMP_VOTER_GPU,
	PMP_VOTER_CPU,
	PMP_NR_VOTERS,
};

enum pmp_opc {
	PMP_GET_IOVA_TABLE = 0x10,
	PMP_MALLOC = 0x12,
	PMP_FREE = 0x14,
	PMP_SET_BUF = 0x30,
	PMP_REGISTER_IOREG = 0x32,
	PMP_SET_IOREG = 0x34,
	PMP_ADVERTISE_DONE = 0x36,
};

struct pmp_alloc {
	struct list_head node;
	void *cpu;
	dma_addr_t iova;
	size_t size;
};

struct apple_pmp {
	struct device *dev;
	void __iomem *pmp;
	resource_size_t pmp_size;
	void __iomem *asc;
	struct apple_rtkit *rtk;
	struct mutex lock;
	struct list_head allocs;
	dma_addr_t value_buf;
	bool have_value_buf;
	u32 *sizes;
	unsigned int nsizes;
	unsigned int adverts;
	unsigned int unknown;
	void __iomem *perf_vote;
	void __iomem *events;
	void __iomem *perf_state;
	spinlock_t busy_lock;
	struct delayed_work vote_work;
	u64 busy_since, busy_ns, hot_until;
	u64 window[PMP_VOTE_WINDOW];
	unsigned int slot;
	struct mutex vote_lock;
	struct delayed_work cpu_work;
	u64 cpu_until;
	u32 votes[PMP_NR_VOTERS];
	u32 vote;
	u64 check_at;
	unsigned int low, repeats;
	bool busy, ticking, started, cpu_voting;
};

static struct apple_pmp *vote_pmp;
static atomic_t cpu_clusters_busy;

static int pmp_vote_param_set(const char *text, const struct kernel_param *kp)
{
	unsigned int v;
	int ret = kstrtouint(text, 0, &v);

	if (ret)
		return ret;
	if (v > 0x3f || (v & 0xf) > 5)
		return -EINVAL;
	WRITE_ONCE(*(unsigned int *)kp->arg, v);
	return 0;
}

static const struct kernel_param_ops pmp_vote_ops = {
	.set = pmp_vote_param_set,
	.get = param_get_uint,
};

static unsigned int gpu_vote = 0x35;
module_param_cb(gpu_vote, &pmp_vote_ops, &gpu_vote, 0644);
MODULE_PARM_DESC(gpu_vote, "memory/fabric vote while the GPU is busy: low nibble DCS 0..5, high nibble SoC 0..3 (0 = off, default 0x35)");

static unsigned int gpu_vote_percent = 40;
module_param(gpu_vote_percent, uint, 0644);
MODULE_PARM_DESC(gpu_vote_percent, "GPU busy share of a 100 ms window that raises the vote (default 40)");

static unsigned int cpu_vote = 0x35;
module_param_cb(cpu_vote, &pmp_vote_ops, &cpu_vote, 0644);
MODULE_PARM_DESC(cpu_vote, "memory/fabric vote while a CPU cluster runs at high clocks (0 = off, default 0x35)");

static void pmp_request(struct apple_pmp *pmp, u32 value)
{
	writel(value, pmp->perf_vote);
	readl(pmp->perf_vote);
}

static void pmp_enable_requests(struct apple_pmp *pmp)
{
	unsigned int i;

	pmp_request(pmp, 0);
	for (i = 0; i < PMP_EVENT_ENABLES; i++) {
		writel(readl(pmp->events + 4 * i) | PMP_EVENT_REQUEST, pmp->events + 4 * i);
		readl(pmp->events + 4 * i);
	}
}

static bool pmp_below(u32 state, u32 vote)
{
	return (state & PMP_VOTE_DCS) < (vote & PMP_VOTE_DCS) ||
	       (state & PMP_VOTE_SOC) < (vote & PMP_VOTE_SOC);
}

static void pmp_check_vote(struct apple_pmp *pmp)
{
	u64 now = ktime_get_ns();
	u32 real;

	guard(mutex)(&pmp->vote_lock);
	if (!pmp->perf_state || !pmp->vote || now < pmp->check_at)
		return;
	real = readl(pmp->perf_state + PMP_STATE_REAL);
	if (!pmp_below(real, pmp->vote)) {
		pmp->low = 0;
		return;
	}
	if (++pmp->low < PMP_VOTE_LOW_CHECKS)
		return;
	if (is_power_of_2(++pmp->repeats))
		dev_warn(pmp->dev, "memory/fabric state %#x (target %#x) below the vote %#x, events %#x %#x, asking again (%u times so far)\n",
			 real, readl(pmp->perf_state + PMP_STATE_TARGET), pmp->vote,
			 readl(pmp->events), readl(pmp->events + 4), pmp->repeats);
	pmp_enable_requests(pmp);
	pmp_request(pmp, pmp->vote);
	pmp->low = 0;
	pmp->check_at = now + PMP_VOTE_REPEAT_MS * NSEC_PER_MSEC;
}

static void pmp_vote(struct apple_pmp *pmp, enum pmp_voter voter, u32 vote)
{
	u32 value = 0;
	unsigned int i;

	guard(mutex)(&pmp->vote_lock);
	pmp->votes[voter] = vote;
	for (i = 0; i < PMP_NR_VOTERS; i++)
		value = max(value & PMP_VOTE_SOC, pmp->votes[i] & PMP_VOTE_SOC) |
			max(value & PMP_VOTE_DCS, pmp->votes[i] & PMP_VOTE_DCS);
	if (value == pmp->vote)
		return;
	if (!pmp->started) {
		pmp_enable_requests(pmp);
		pmp->started = true;
	}
	pmp_request(pmp, value);
	pmp->vote = value;
	pmp->low = 0;
	pmp->check_at = max(pmp->check_at, ktime_get_ns() + PMP_VOTE_SETTLE_MS * NSEC_PER_MSEC);
}

static void pmp_vote_work(struct work_struct *work)
{
	struct apple_pmp *pmp = container_of(to_delayed_work(work), struct apple_pmp, vote_work);
	u64 now = ktime_get_ns(), sum = 0, need;
	unsigned int i, percent = READ_ONCE(gpu_vote_percent);
	unsigned long flags;
	bool hot, busy;
	u32 want;

	spin_lock_irqsave(&pmp->busy_lock, flags);
	if (pmp->busy) {
		pmp->busy_ns += now - pmp->busy_since;
		pmp->busy_since = now;
	}
	pmp->window[pmp->slot] = pmp->busy_ns;
	pmp->busy_ns = 0;
	pmp->slot = (pmp->slot + 1) % PMP_VOTE_WINDOW;
	busy = pmp->busy;
	spin_unlock_irqrestore(&pmp->busy_lock, flags);

	for (i = 0; i < PMP_VOTE_WINDOW; i++)
		sum += pmp->window[i];
	need = (u64)percent * PMP_VOTE_WINDOW * PMP_VOTE_TICK_MS * NSEC_PER_MSEC / 100;
	hot = sum && sum >= need;
	if (hot)
		pmp->hot_until = now + PMP_VOTE_HOLD_MS * NSEC_PER_MSEC;
	want = (hot || now < pmp->hot_until) ? READ_ONCE(gpu_vote) : 0;
	pmp_vote(pmp, PMP_VOTER_GPU, want);
	pmp_check_vote(pmp);

	spin_lock_irqsave(&pmp->busy_lock, flags);
	if (want || pmp->busy || busy || sum)
		mod_delayed_work(system_percpu_wq, &pmp->vote_work, msecs_to_jiffies(PMP_VOTE_TICK_MS));
	else
		pmp->ticking = false;
	spin_unlock_irqrestore(&pmp->busy_lock, flags);
}

void apple_pmp_gpu_busy(bool busy)
{
	struct apple_pmp *pmp = smp_load_acquire(&vote_pmp);
	unsigned long flags;
	u64 now;

	if (!pmp)
		return;
	now = ktime_get_ns();
	spin_lock_irqsave(&pmp->busy_lock, flags);
	if (busy && !pmp->busy) {
		pmp->busy = true;
		pmp->busy_since = now;
	} else if (!busy && pmp->busy) {
		pmp->busy = false;
		pmp->busy_ns += now - pmp->busy_since;
	}
	if (busy && !pmp->ticking) {
		pmp->ticking = true;
		mod_delayed_work(system_percpu_wq, &pmp->vote_work, msecs_to_jiffies(PMP_VOTE_TICK_MS));
	}
	spin_unlock_irqrestore(&pmp->busy_lock, flags);
}
EXPORT_SYMBOL_GPL(apple_pmp_gpu_busy);

static void pmp_cpu_work(struct work_struct *work)
{
	struct apple_pmp *pmp = container_of(to_delayed_work(work), struct apple_pmp, cpu_work);
	u64 now = ktime_get_ns();

	WRITE_ONCE(pmp->cpu_voting, false);
	smp_mb();
	if (atomic_read(&cpu_clusters_busy))
		pmp->cpu_until = now + PMP_VOTE_HOLD_MS * NSEC_PER_MSEC;
	if (now >= pmp->cpu_until) {
		pmp_vote(pmp, PMP_VOTER_CPU, 0);
		return;
	}
	WRITE_ONCE(pmp->cpu_voting, true);
	pmp_vote(pmp, PMP_VOTER_CPU, READ_ONCE(cpu_vote));
	pmp_check_vote(pmp);
	mod_delayed_work(system_percpu_wq, &pmp->cpu_work, msecs_to_jiffies(PMP_VOTE_TICK_MS));
}

static void pmp_cpu_irq_work(struct irq_work *work)
{
	struct apple_pmp *pmp = smp_load_acquire(&vote_pmp);

	if (pmp && !READ_ONCE(pmp->cpu_voting))
		mod_delayed_work(system_percpu_wq, &pmp->cpu_work, 0);
}

static DEFINE_IRQ_WORK(cpu_irq_work, pmp_cpu_irq_work);

void apple_pmp_cpu_busy(bool busy)
{
	if (!busy)
		atomic_dec(&cpu_clusters_busy);
	else if (atomic_inc_return(&cpu_clusters_busy) == 1)
		irq_work_queue(&cpu_irq_work);
}
EXPORT_SYMBOL_GPL(apple_pmp_cpu_busy);

static const char *const pmp_monitors[] = {
	"dcs-monitor", "disp-monitor", "dispext0-monitor", "dispext1-monitor",
};

static u64 pmp_reply(enum pmp_opc opc, u64 low)
{
	return FIELD_PREP(PMP_MSG_OPC, opc | PMP_MSG_ACK) | low;
}

static struct pmp_alloc *pmp_find(struct apple_pmp *pmp, dma_addr_t iova)
{
	struct pmp_alloc *a;

	list_for_each_entry_reverse(a, &pmp->allocs, node)
		if (a->iova == iova)
			return a;
	return NULL;
}

static int pmp_malloc(struct apple_pmp *pmp, size_t size, u64 *reply)
{
	struct pmp_alloc *a;

	if (!size)
		return -EINVAL;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->cpu = dma_alloc_coherent(pmp->dev, size, &a->iova, GFP_KERNEL);
	if (!a->cpu) {
		kfree(a);
		return -ENOMEM;
	}
	a->size = size;
	list_add_tail(&a->node, &pmp->allocs);
	*reply = pmp_reply(PMP_MALLOC, a->iova);
	return 0;
}

static int pmp_free(struct apple_pmp *pmp, dma_addr_t iova, u64 *reply)
{
	struct pmp_alloc *a = pmp_find(pmp, iova);

	if (!a)
		return -ENOENT;
	if (pmp->have_value_buf && pmp->value_buf == iova)
		pmp->have_value_buf = false;
	list_del(&a->node);
	dma_free_coherent(pmp->dev, a->size, a->cpu, a->iova);
	kfree(a);
	*reply = pmp_reply(PMP_FREE, 0);
	return 0;
}

static int pmp_set_buf(struct apple_pmp *pmp, dma_addr_t iova, u64 *reply)
{
	struct pmp_alloc *a = pmp_find(pmp, iova);

	if (!a || a->size < sizeof(u64))
		return -ENOENT;
	pmp->value_buf = get_unaligned_le64(a->cpu);
	pmp->have_value_buf = true;
	*reply = pmp_reply(PMP_SET_BUF, 0);
	return 0;
}

static struct pmp_alloc *pmp_value_buf(struct apple_pmp *pmp)
{
	return pmp->have_value_buf ? pmp_find(pmp, pmp->value_buf) : NULL;
}

static int pmp_store_size(struct apple_pmp *pmp, u32 key, u32 size)
{
	if (key >= PMP_MAX_KEYS)
		return -ERANGE;
	if (key >= pmp->nsizes) {
		unsigned int n = max(key + 1, pmp->nsizes * 2);
		u32 *sizes = krealloc_array(pmp->sizes, n, sizeof(*sizes), GFP_KERNEL);

		if (!sizes)
			return -ENOMEM;
		memset(sizes + pmp->nsizes, 0, (n - pmp->nsizes) * sizeof(*sizes));
		pmp->sizes = sizes;
		pmp->nsizes = n;
	}
	pmp->sizes[key] = size;
	return 0;
}

static bool pmp_is_monitor(const char *name)
{
	return match_string(pmp_monitors, ARRAY_SIZE(pmp_monitors), name) >= 0;
}

static int pmp_register_ioreg(struct apple_pmp *pmp, dma_addr_t iova, u64 *reply)
{
	struct pmp_alloc *desc = pmp_find(pmp, iova);
	struct pmp_alloc *val;
	const void *prop;
	char name[PMP_DESC_NAME + 1];
	char *propname;
	u32 size, key;
	int len, ret;

	if (!desc || desc->size < PMP_DESC_LEN)
		return -ENOENT;
	memcpy(name, desc->cpu, PMP_DESC_NAME);
	name[PMP_DESC_NAME] = 0;
	size = get_unaligned_le32(desc->cpu + PMP_DESC_SIZE);
	key = get_unaligned_le32(desc->cpu + PMP_DESC_KEY);

	if (size == sizeof(u32) && pmp_is_monitor(name)) {
		val = pmp_value_buf(pmp);
		if (!val || val->size < sizeof(u32))
			return -ENOENT;
		put_unaligned_le32(1, val->cpu);
	} else if (!size) {
		propname = kasprintf(GFP_KERNEL, "apple,tunable-%s", name);
		if (!propname)
			return -ENOMEM;
		prop = of_get_property(pmp->dev->of_node, propname, &len);
		kfree(propname);
		if (prop) {
			val = pmp_value_buf(pmp);
			if (!val)
				return -ENOENT;
			if (len > val->size)
				return -E2BIG;
			memcpy(val->cpu, prop, len);
			size = len;
		} else {
			pmp->unknown++;
			dev_dbg(pmp->dev, "no value for %s\n", name);
		}
	}

	ret = pmp_store_size(pmp, key, size);
	if (ret)
		return ret;
	pmp->adverts++;
	*reply = pmp_reply(PMP_REGISTER_IOREG, size);
	return 0;
}

static int pmp_set_ioreg(struct apple_pmp *pmp, u32 key, u64 *reply)
{
	if (key >= pmp->nsizes)
		return -ENOENT;
	*reply = pmp_reply(PMP_SET_IOREG, pmp->sizes[key]);
	return 0;
}

static int pmp_handle(struct apple_pmp *pmp, u64 msg, u64 *reply)
{
	u64 iova = FIELD_GET(PMP_MSG_IOVA, msg);

	switch (FIELD_GET(PMP_MSG_OPC, msg)) {
	case PMP_GET_IOVA_TABLE:
		*reply = pmp_reply(PMP_GET_IOVA_TABLE, 0);
		return 0;
	case PMP_MALLOC:
		return pmp_malloc(pmp, FIELD_GET(PMP_MSG_MALLOC_SIZE, msg), reply);
	case PMP_FREE:
		return pmp_free(pmp, iova, reply);
	case PMP_SET_BUF:
		return pmp_set_buf(pmp, iova, reply);
	case PMP_REGISTER_IOREG:
		return pmp_register_ioreg(pmp, iova, reply);
	case PMP_SET_IOREG:
		return pmp_set_ioreg(pmp, FIELD_GET(PMP_MSG_INDEX, msg), reply);
	case PMP_ADVERTISE_DONE:
		dev_info(pmp->dev, "properties advertised: %u, %u without a value\n",
			 pmp->adverts, pmp->unknown);
		*reply = pmp_reply(PMP_ADVERTISE_DONE, PMP_DONE_ACK);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static void pmp_recv_message(void *cookie, u8 ep, u64 msg)
{
	struct apple_pmp *pmp = cookie;
	u64 reply;
	int ret;

	if (ep != PMP_EP) {
		dev_warn(pmp->dev, "message on endpoint 0x%02x: %#llx\n", ep, msg);
		return;
	}

	mutex_lock(&pmp->lock);
	ret = pmp_handle(pmp, msg, &reply);
	mutex_unlock(&pmp->lock);
	if (ret) {
		dev_err(pmp->dev, "cannot answer %#llx: %d\n", msg, ret);
		return;
	}
	ret = apple_rtkit_send_message(pmp->rtk, PMP_EP, reply, NULL, false);
	if (ret)
		dev_err(pmp->dev, "cannot send %#llx: %d\n", reply, ret);
}

static void pmp_crashed(void *cookie, const void *crashlog, size_t size)
{
	struct apple_pmp *pmp = cookie;

	dev_err(pmp->dev, "PMP firmware crashed\n");
}

static const struct apple_rtkit_ops pmp_rtkit_ops = {
	.crashed = pmp_crashed,
	.recv_message = pmp_recv_message,
};

static int pmp_patch_bootargs(struct apple_pmp *pmp, const u32 (*patch)[2], int n)
{
	u32 off = readl(pmp->pmp + PMP_BOOTARGS_OFFSET);
	u32 size = readl(pmp->pmp + PMP_BOOTARGS_SIZE);
	u32 pos = 0;
	u8 *args;
	int i;

	if (!size || off > pmp->pmp_size || size > pmp->pmp_size - off)
		return -EINVAL;
	args = kmalloc(size, GFP_KERNEL);
	if (!args)
		return -ENOMEM;
	memcpy_fromio(args, pmp->pmp + off, size);

	while (pos + 8 <= size) {
		u32 key = get_unaligned_le32(args + pos);
		u32 len = get_unaligned_le32(args + pos + 4);

		pos += 8;
		if (len > size - pos)
			break;
		for (i = 0; i < n; i++) {
			u64 v = patch[i][1];

			if (patch[i][0] != key)
				continue;
			memcpy(args + pos, &v, min_t(u32, len, sizeof(v)));
		}
		pos += len;
	}

	memcpy_toio(pmp->pmp + off, args, size);
	kfree(args);
	return 0;
}

static int apple_pmp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct apple_pmp *pmp;
	struct resource *res;
	u32 patch[3][2];
	u32 v;
	int n = 0, ret;

	pmp = devm_kzalloc(dev, sizeof(*pmp), GFP_KERNEL);
	if (!pmp)
		return -ENOMEM;
	pmp->dev = dev;
	INIT_LIST_HEAD(&pmp->allocs);
	ret = devm_mutex_init(dev, &pmp->lock);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, pmp);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(42));
	if (ret)
		return ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pmp");
	pmp->pmp = devm_ioremap_resource(dev, res);
	if (IS_ERR(pmp->pmp))
		return PTR_ERR(pmp->pmp);
	pmp->pmp_size = resource_size(res);
	pmp->asc = devm_platform_ioremap_resource_byname(pdev, "asc");
	if (IS_ERR(pmp->asc))
		return PTR_ERR(pmp->asc);
	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "perf-vote") &&
	    platform_get_resource_byname(pdev, IORESOURCE_MEM, "event-config")) {
		pmp->perf_vote = devm_platform_ioremap_resource_byname(pdev, "perf-vote");
		if (IS_ERR(pmp->perf_vote))
			return PTR_ERR(pmp->perf_vote);
		pmp->events = devm_platform_ioremap_resource_byname(pdev, "event-config");
		if (IS_ERR(pmp->events))
			return PTR_ERR(pmp->events);
	}
	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "perf-state")) {
		pmp->perf_state = devm_platform_ioremap_resource_byname(pdev, "perf-state");
		if (IS_ERR(pmp->perf_state))
			return PTR_ERR(pmp->perf_state);
	}
	spin_lock_init(&pmp->busy_lock);
	INIT_DELAYED_WORK(&pmp->vote_work, pmp_vote_work);
	INIT_DELAYED_WORK(&pmp->cpu_work, pmp_cpu_work);
	ret = devm_mutex_init(dev, &pmp->vote_lock);
	if (ret)
		return ret;

	if (of_property_read_u32(np, "apple,board-id", &v))
		return dev_err_probe(dev, -EINVAL, "no board ID\n");
	patch[n][0] = PMP_FOURCC('B', 'D', 'I', 'D');
	patch[n++][1] = v;
	if (of_property_read_u32(np, "apple,dram-vendor-id", &v))
		return dev_err_probe(dev, -EINVAL, "no DRAM vendor ID\n");
	patch[n][0] = PMP_FOURCC('D', 'V', 'I', 'D');
	patch[n++][1] = v;
	if (!of_property_read_u32(np, "apple,dram-capacity", &v)) {
		patch[n][0] = PMP_FOURCC('D', 'C', 'A', 'P');
		patch[n++][1] = v;
	}
	ret = pmp_patch_bootargs(pmp, patch, n);
	if (ret)
		return dev_err_probe(dev, ret, "cannot patch the boot arguments\n");

	pmp->rtk = devm_apple_rtkit_init(dev, pmp, NULL, 0, &pmp_rtkit_ops);
	if (IS_ERR(pmp->rtk))
		return dev_err_probe(dev, PTR_ERR(pmp->rtk), "cannot set up RTKit\n");

	writel(readl(pmp->asc + PMP_CPU_CONTROL) | PMP_CPU_RUN, pmp->asc + PMP_CPU_CONTROL);
	ret = apple_rtkit_wake(pmp->rtk);
	if (ret)
		return dev_err_probe(dev, ret, "PMP did not boot\n");
	ret = apple_rtkit_start_ep(pmp->rtk, PMP_EP);
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the PMP endpoint\n");

	if (pmp->perf_vote) {
		smp_store_release(&vote_pmp, pmp);
		queue_delayed_work(system_percpu_wq, &pmp->cpu_work, 0);
	}
	dev_info(dev, "PMP running%s\n", pmp->perf_vote ? ", memory/fabric votes enabled" : "");
	return 0;
}

static const struct of_device_id apple_pmp_of_match[] = {
	{ .compatible = "apple,t8132-pmp-v2" },
	{}
};
MODULE_DEVICE_TABLE(of, apple_pmp_of_match);

static struct platform_driver apple_pmp_driver = {
	.driver = {
		.name = "apple-pmp",
		.of_match_table = apple_pmp_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = apple_pmp_probe,
};
module_platform_driver(apple_pmp_driver);

MODULE_DESCRIPTION("Apple power management co-processor");
MODULE_LICENSE("Dual MIT/GPL");
