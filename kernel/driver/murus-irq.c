// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: GPL-2.0-only
/*
 * Murus virtual interrupt test driver.
 *
 * Exposes raw GICv3 IAR/EOI access and the HVC #6 same-VM SGI injection
 * hypercall to the guest test program.  The driver only performs work when
 * the kernel command line contains "murus.irq_test=1"; otherwise it binds no
 * device and leaves the guest untouched.
 */
#include <linux/atomic.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/irqflags.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

#define MURUS_IRQ_IO_MAGIC 0xB8
#define MURUS_IRQ_VERSION 1
#define MURUS_IRQ_HVC 6

#define MURUS_IRQ_SGI_OK        0ULL
#define MURUS_IRQ_SGI_INVALID   (~0ULL)
#define MURUS_IRQ_SGI_NOT_READY (~0ULL - 1ULL)

#define MURUS_IRQ_PRIO_HIGH    0x40
#define MURUS_IRQ_PRIO_DEFAULT 0xA0
#define MURUS_IRQ_PRIO_LOW     0xC0

#define MURUS_IRQ_SGI_HIGH     10
#define MURUS_IRQ_SGI_DEFAULT  9
#define MURUS_IRQ_SGI_LOW      8

#define GICD_CTLR             0x0000
#define GICD_ISENABLER        0x0100
#define GICD_ICENABLER        0x0180
#define GICD_NUM_SPI_WORDS    32

#define GICR_FRAME_SIZE       0x20000
#define GICR_TYPER            0x0008
#define GICR_TYPER_HIGH       0x000c
#define GICR_TYPER_LAST       (1U << 4)
#define GICR_MAX_FRAMES       4
#define GICR_SGI_BASE         0x10000
#define GICR_IGROUPR0         (GICR_SGI_BASE + 0x0080)
#define GICR_ISENABLER0       (GICR_SGI_BASE + 0x0100)
#define GICR_ICENABLER0       (GICR_SGI_BASE + 0x0180)
#define GICR_IPRIORITYR0      (GICR_SGI_BASE + 0x0400)

#define GIC_SPURIOUS_MIN      1020

struct murus_irq_hvc {
	__u32 target_vcpu;
	__u32 intid;
	__u64 status;
};

struct murus_irq_info {
	__u32 version;
	__u32 vcpus;
	__u32 early_ok;
	__u32 reserved;
};

struct murus_irq_exchange {
	__u32 target_vcpu;
	__u32 send_intid;
	__u32 recv_intid;
	__u32 reserved;
	__u64 send_status;
	__u32 recv_count;
	__u32 reserved2;
};

#define MURUS_IRQ_IOC_HVC \
	_IOWR(MURUS_IRQ_IO_MAGIC, 1, struct murus_irq_hvc)
#define MURUS_IRQ_IOC_INFO \
	_IOR(MURUS_IRQ_IO_MAGIC, 2, struct murus_irq_info)
#define MURUS_IRQ_IOC_PRIORITY _IO(MURUS_IRQ_IO_MAGIC, 3)
#define MURUS_IRQ_IOC_EXCHANGE \
	_IOWR(MURUS_IRQ_IO_MAGIC, 4, struct murus_irq_exchange)
#define MURUS_IRQ_IOC_RESET _IO(MURUS_IRQ_IO_MAGIC, 5)
#define MURUS_IRQ_IOC_GROUP1 _IO(MURUS_IRQ_IO_MAGIC, 6)

struct murus_irq {
	struct miscdevice misc;
	void __iomem *gicd;
	void __iomem *gicr;
	bool present;
	u32 early_ok;
	atomic_t dist_disabled;
	atomic_t exchange_active;
	atomic_t gicd_ready;
	atomic_t ready_bits[2];
	atomic_t done_bits[2];
	atomic_t recv[2];
};

static struct murus_irq murus_irq_state = {
	.dist_disabled = ATOMIC_INIT(0),
	.exchange_active = ATOMIC_INIT(0),
	.gicd_ready = ATOMIC_INIT(0),
	.ready_bits = { ATOMIC_INIT(0), ATOMIC_INIT(0) },
	.done_bits = { ATOMIC_INIT(0), ATOMIC_INIT(0) },
	.recv = { ATOMIC_INIT(0), ATOMIC_INIT(0) },
};

static struct murus_irq *murus_irq = &murus_irq_state;

static bool murus_irq_requested(void)
{
	if (!saved_command_line)
		return false;
	return strstr(saved_command_line, "murus.irq_test=1") != NULL;
}

static __always_inline u64 murus_irq_hvc_call(u64 target, u64 intid)
{
	register u64 x0 asm("x0") = target;
	register u64 x1 asm("x1") = intid;

	asm volatile("hvc %[imm]"
		     : "+r"(x0)
		     : "r"(x1), [imm] "i"(MURUS_IRQ_HVC)
		     : "memory");
	return x0;
}


static const char *murus_sgi_status(u64 status)
{
	if (status == MURUS_IRQ_SGI_OK)
		return "OK";
	if (status == MURUS_IRQ_SGI_INVALID)
		return "INVALID";
	if (status == MURUS_IRQ_SGI_NOT_READY)
		return "NOT_READY";
	return "ERROR";
}

static __always_inline u32 murus_raw_iar(void)
{
	return (u32)(read_sysreg_s(SYS_ICC_IAR1_EL1) & 0xffffffU);
}

static __always_inline void murus_raw_eoi(u32 intid)
{
	write_sysreg_s(intid, SYS_ICC_EOIR1_EL1);
	if (read_sysreg_s(SYS_ICC_CTLR_EL1) & 0x2ULL)
		write_sysreg_s(intid, SYS_ICC_DIR_EL1);
}

static u32 murus_vcpu_id(void)
{
	return (u32)(read_cpuid_mpidr() & 0x00ffffffULL);
}

static void murus_drain_pending(void)
{
	int i;

	for (i = 0; i < 64; i++) {
		u32 id = murus_raw_iar();

		if (id >= GIC_SPURIOUS_MIN)
			break;
		murus_raw_eoi(id);
	}
}

static void __iomem *murus_gicr_frame(void)
{
	u32 affinity = murus_vcpu_id();
	int i;

	if (!murus_irq || !murus_irq->gicr)
		return NULL;
	for (i = 0; i < GICR_MAX_FRAMES; i++) {
		void __iomem *frame = murus_irq->gicr + i * GICR_FRAME_SIZE;
		u32 typer = readl(frame + GICR_TYPER);

		if (readl(frame + GICR_TYPER_HIGH) == affinity)
			return frame;
		if (typer & GICR_TYPER_LAST)
			break;
	}
	return NULL;
}

static void murus_gicd_set_enabled(bool enable)
{
	void __iomem *gicd = murus_irq->gicd;
	int i;

	if (!gicd)
		return;
	for (i = 0; i < GICD_NUM_SPI_WORDS; i++) {
		if (enable)
			writel(0xffffffffU, gicd + GICD_ISENABLER + 4 * i);
		else
			writel(0xffffffffU, gicd + GICD_ICENABLER + 4 * i);
	}
}

static int murus_irq_drain_and_disable_gicd(void)
{
	if (atomic_cmpxchg(&murus_irq->dist_disabled, 0, 1) != 0)
		return -EBUSY;
	murus_gicd_set_enabled(false);
	murus_drain_pending();
	return 0;
}

static void murus_irq_restore_gicd(void)
{
	if (atomic_cmpxchg(&murus_irq->dist_disabled, 1, 0) == 1)
		murus_gicd_set_enabled(true);
}

static int murus_irq_priority_locked(void)
{
	void __iomem *frame = murus_gicr_frame();
	u32 save_en, save_prio, mask;
	unsigned long flags;
	int order[3], seen = 0, spins = 0, status = -EIO;
	u32 i;

	if (!frame)
		return -ENODEV;

	local_irq_save(flags);
	migrate_disable();
	save_en = readl(frame + GICR_ISENABLER0);
	save_prio = readl(frame + GICR_IPRIORITYR0 + (MURUS_IRQ_SGI_LOW & ~3U));
	mask = (1U << MURUS_IRQ_SGI_LOW) | (1U << MURUS_IRQ_SGI_DEFAULT) |
	       (1U << MURUS_IRQ_SGI_HIGH);

	writel(0xffffffffU, frame + GICR_ICENABLER0);
	murus_drain_pending();

	writel(readl(frame + GICR_IGROUPR0) | mask, frame + GICR_IGROUPR0);
	writeb(MURUS_IRQ_PRIO_LOW, frame + GICR_IPRIORITYR0 + MURUS_IRQ_SGI_LOW);
	writeb(MURUS_IRQ_PRIO_DEFAULT,
	       frame + GICR_IPRIORITYR0 + MURUS_IRQ_SGI_DEFAULT);
	writeb(MURUS_IRQ_PRIO_HIGH, frame + GICR_IPRIORITYR0 + MURUS_IRQ_SGI_HIGH);
	writel(mask, frame + GICR_ISENABLER0);

	for (i = 0; i < 3; i++) {
		u32 intid = MURUS_IRQ_SGI_LOW + i;
		u64 st = murus_irq_hvc_call(0, intid);

		if (st != MURUS_IRQ_SGI_OK)
			goto out;
	}

	/* Three enabled SGIs: the raw IAR order must be high, default, low. */
	while (seen < 3 && spins++ < 1000000) {
		u32 id = murus_raw_iar();

		if (id >= GIC_SPURIOUS_MIN) {
			cpu_relax();
			continue;
		}
		if (id < MURUS_IRQ_SGI_LOW || id > MURUS_IRQ_SGI_HIGH) {
			murus_raw_eoi(id);
			continue;
		}
		order[seen++] = id;
		printk(KERN_INFO "[irq] eoi intid=%u state=ok\n", id);
		murus_raw_eoi(id);
	}
	if (seen != 3)
		goto out;
	if (order[0] != MURUS_IRQ_SGI_HIGH ||
	    order[1] != MURUS_IRQ_SGI_DEFAULT ||
	    order[2] != MURUS_IRQ_SGI_LOW)
		goto out;

	/* Preemption: low active first, then high must preempt it. */
	seen = 0;
	if (murus_irq_hvc_call(0, MURUS_IRQ_SGI_LOW) != MURUS_IRQ_SGI_OK)
		goto out;
	spins = 0;
	while (spins++ < 1000000) {
		u32 id = murus_raw_iar();

		if (id >= GIC_SPURIOUS_MIN) {
			cpu_relax();
			continue;
		}
		if (id != MURUS_IRQ_SGI_LOW) {
			murus_raw_eoi(id);
			continue;
		}
		seen = 1;
		break;
	}
	if (seen != 1)
		goto out;

	seen = 0;
	if (murus_irq_hvc_call(0, MURUS_IRQ_SGI_HIGH) != MURUS_IRQ_SGI_OK)
		goto out;
	spins = 0;
	while (spins++ < 1000000) {
		u32 id = murus_raw_iar();

		if (id >= GIC_SPURIOUS_MIN) {
			cpu_relax();
			continue;
		}
		if (id != MURUS_IRQ_SGI_HIGH) {
			murus_raw_eoi(id);
			continue;
		}
		seen = 1;
		break;
	}
	if (seen != 1)
		goto out;

	printk(KERN_INFO "[irq] preempt hi=%d preempted=%d\n",
	       MURUS_IRQ_SGI_HIGH, MURUS_IRQ_SGI_LOW);
	printk(KERN_INFO "[irq] prio order hi=%d lo=%d\n",
	       MURUS_IRQ_SGI_HIGH, MURUS_IRQ_SGI_LOW);
	printk(KERN_INFO "[irq] eoi intid=%d state=ok\n", MURUS_IRQ_SGI_HIGH);
	printk(KERN_INFO "[irq] eoi intid=%d state=ok\n", MURUS_IRQ_SGI_LOW);
	murus_raw_eoi(MURUS_IRQ_SGI_HIGH);
	murus_raw_eoi(MURUS_IRQ_SGI_LOW);
	status = 0;

out:
	writel(0xffffffffU, frame + GICR_ICENABLER0);
	writel(save_prio, frame + GICR_IPRIORITYR0 + (MURUS_IRQ_SGI_LOW & ~3U));
	writel(save_en, frame + GICR_ISENABLER0);
	migrate_enable();
	local_irq_restore(flags);
	return status;
}

static int murus_irq_exchange(void __user *arg)
{
	struct murus_irq_exchange x;
	void __iomem *frame;
	u32 save_en;
	u32 my_vcpu, recv_mask;
	unsigned long flags;
	u64 st;
	int spins = 0, status = 0, last;

	if (copy_from_user(&x, arg, sizeof(x)))
		return -EFAULT;
	my_vcpu = murus_vcpu_id();
	if (my_vcpu > 1 || x.target_vcpu != (my_vcpu ^ 1U) ||
	    x.send_intid > 15 || x.recv_intid > 15)
		return -EINVAL;
	recv_mask = 1U << x.recv_intid;
	x.reserved = 0;
	x.reserved2 = 0;
	x.send_status = MURUS_IRQ_SGI_INVALID;
	x.recv_count = 0;

	local_irq_save(flags);
	migrate_disable();
	frame = murus_gicr_frame();
	if (!frame) {
		status = -ENODEV;
		goto out_early;
	}
	save_en = readl(frame + GICR_ISENABLER0);

	/*
	 * Disable SPIs for the duration of the exchange, but do not wait for
	 * the peer vCPU: it may not be scheduled for up to a full TDM period.
	 * Each vCPU drains only its own LRs, enables only its own receive SGI,
	 * sends the HVC and then polls IAR while IRQs are masked.  A pending
	 * SGI bit remains queued in the hypervisor until this vCPU enables the
	 * SGI and is entered again, so no cross-vCPU rendezvous is required.
	 */
	if (murus_irq_drain_and_disable_gicd() == -EBUSY) {
		/* The peer already disabled the distributor. */
	}

	writel(0xffffffffU, frame + GICR_ICENABLER0);
	writel(readl(frame + GICR_IGROUPR0) | recv_mask,
	       frame + GICR_IGROUPR0);
	writeb(MURUS_IRQ_PRIO_DEFAULT,
	       frame + GICR_IPRIORITYR0 + x.recv_intid);
	writel(recv_mask, frame + GICR_ISENABLER0);

	atomic_inc(&murus_irq->exchange_active);
	atomic_set(&murus_irq->recv[my_vcpu], 0);
	st = murus_irq_hvc_call(x.target_vcpu, x.send_intid);
	x.send_status = st;
	if (st != MURUS_IRQ_SGI_OK) {
		status = -EIO;
		goto out_exchange;
	}

	/*
	 * The peer vCPU is entered on its next TDM slot; sit in a bounded
	 * udelay loop so the EL2 timer can switch to it.  Do not rely on a
	 * fixed cpu_relax count: TCG executes it far faster than one period.
	 */
	for (spins = 0; spins < 4000; spins++) {
		u32 id = murus_raw_iar();

		if (id < GIC_SPURIOUS_MIN) {
			if (id == x.recv_intid)
				atomic_inc(&murus_irq->recv[my_vcpu]);
			murus_raw_eoi(id);
			if (atomic_read(&murus_irq->recv[my_vcpu]))
				break;
			continue;
		}
		udelay(10);
	}
	x.recv_count = atomic_read(&murus_irq->recv[my_vcpu]);
	if (x.recv_count != 1) {
		status = -EIO;
		goto out_exchange;
	}
	/* Give a duplicate a chance to appear before declaring count=1. */
	for (spins = 0; spins < 500; spins++) {
		u32 id = murus_raw_iar();

		if (id < GIC_SPURIOUS_MIN) {
			if (id == x.recv_intid)
				atomic_inc(&murus_irq->recv[my_vcpu]);
			murus_raw_eoi(id);
		}
		udelay(10);
	}
	x.recv_count = atomic_read(&murus_irq->recv[my_vcpu]);
	if (x.recv_count != 1)
		status = -EIO;

out_exchange:
	last = atomic_dec_and_test(&murus_irq->exchange_active);
	writel(0xffffffffU, frame + GICR_ICENABLER0);
	/*
	 * Restore the SGIs Linux had enabled.  Leaving them disabled breaks the
	 * guest's IPIs, so a waiting parent on the other vCPU never wakes after
	 * the exchange children exit.
	 */
	writel(save_en, frame + GICR_ISENABLER0);
	if (last) {
		atomic_set(&murus_irq->ready_bits[0], 0);
		atomic_set(&murus_irq->ready_bits[1], 0);
		atomic_set(&murus_irq->done_bits[0], 0);
		atomic_set(&murus_irq->done_bits[1], 0);
		atomic_set(&murus_irq->gicd_ready, 0);
		murus_irq_restore_gicd();
	}
out_early:
	migrate_enable();
	local_irq_restore(flags);
	if (copy_to_user(arg, &x, sizeof(x)))
		return -EFAULT;
	return status;
}

/*
 * Exercise the hypervisor's Group 1 maintenance path: the guest clears
 * ICC_IGRPEN1_EL1 (VENG1 -> 0), waits while the virtual CPU interface is
 * disabled, then restores the previous enable.  With VGrp1DIE enabled in
 * ICH_HCR_EL2 this produces an unacknowledged deactivation maintenance
 * interrupt storm; the fixed hypervisor leaves the enable clear.
 */
static int murus_irq_group1_cycle(void)
{
	unsigned long flags;
	u64 saved;

	local_irq_save(flags);
	migrate_disable();
	saved = read_sysreg_s(SYS_ICC_IGRPEN1_EL1);
	if ((saved & 1ULL) == 0) {
		migrate_enable();
		local_irq_restore(flags);
		return -EIO;
	}
	write_sysreg_s(0ULL, SYS_ICC_IGRPEN1_EL1);
	isb();
	mdelay(20);
	write_sysreg_s(saved, SYS_ICC_IGRPEN1_EL1);
	isb();
	migrate_enable();
	local_irq_restore(flags);
	return 0;
}

static long murus_irq_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct murus_irq *dev = murus_irq;

	if (!dev || !dev->present)
		return -ENODEV;

	switch (cmd) {
	case MURUS_IRQ_IOC_HVC: {
		struct murus_irq_hvc h;

		if (copy_from_user(&h, (void __user *)arg, sizeof(h)))
			return -EFAULT;
		h.status = murus_irq_hvc_call(h.target_vcpu, h.intid);
		if (copy_to_user((void __user *)arg, &h, sizeof(h)))
			return -EFAULT;
		return 0;
	}
	case MURUS_IRQ_IOC_INFO: {
		struct murus_irq_info info = {
			.version = MURUS_IRQ_VERSION,
			.vcpus = num_possible_cpus(),
			.early_ok = dev->early_ok,
			.reserved = 0,
		};

		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case MURUS_IRQ_IOC_PRIORITY:
		if (num_possible_cpus() != 1)
			return -EINVAL;
		return murus_irq_priority_locked();
	case MURUS_IRQ_IOC_EXCHANGE:
		if (num_possible_cpus() != 2)
			return -EINVAL;
		return murus_irq_exchange((void __user *)arg);
	case MURUS_IRQ_IOC_RESET:
		if (atomic_read(&murus_irq->exchange_active) != 0)
			return -EBUSY;
		atomic_set(&murus_irq->recv[0], 0);
		atomic_set(&murus_irq->recv[1], 0);
		return 0;
	case MURUS_IRQ_IOC_GROUP1:
		if (atomic_read(&murus_irq->exchange_active) != 0)
			return -EBUSY;
		return murus_irq_group1_cycle();
	default:
		return -ENOTTY;
	}
}

static const struct file_operations murus_irq_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = murus_irq_ioctl,
	.compat_ioctl = murus_irq_ioctl,
};

static int __init murus_irq_probe(void)
{
	struct device_node *gic;
	struct murus_irq *dev;
	int ret;

	if (!murus_irq_requested() || !murus_irq)
		return 0;

	dev = murus_irq;
	gic = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!gic)
		return -ENODEV;
	dev->gicd = of_iomap(gic, 0);
	dev->gicr = of_iomap(gic, 1);
	of_node_put(gic);
	if (!dev->gicd || !dev->gicr)
		return -ENODEV;

	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name = "murus-irq";
	dev->misc.fops = &murus_irq_fops;
	dev->misc.parent = NULL;
	ret = misc_register(&dev->misc);
	if (ret)
		return ret;
	dev->present = true;
	return 0;
}

static int __init murus_irq_early_negatives(void)
{
	struct murus_irq *dev = murus_irq;
	u32 vcpus, self;
	u64 st;
	int ok = 1;

	if (!murus_irq_requested())
		return 0;

	self = murus_vcpu_id();
	vcpus = num_possible_cpus();

	/* Target vCPU out of range: must return INVALID, nothing pending. */
	st = murus_irq_hvc_call(vcpus, MURUS_IRQ_SGI_LOW);
	printk(KERN_INFO "[irq] sgi send from_vcpu=%u to_vcpu=%u intid=%u status=%s\n",
	       self, vcpus, MURUS_IRQ_SGI_LOW, murus_sgi_status(st));
	if (st != MURUS_IRQ_SGI_INVALID)
		ok = 0;

	/* SGI INTID > 15: must return INVALID. */
	st = murus_irq_hvc_call(self, 16);
	printk(KERN_INFO "[irq] sgi send from_vcpu=%u to_vcpu=%u intid=%u status=%s\n",
	       self, self, 16U, murus_sgi_status(st));
	if (st != MURUS_IRQ_SGI_INVALID)
		ok = 0;

	/* Target vCPU not yet live (SMP not started): NOT_READY. */
	if (vcpus > 1) {
		st = murus_irq_hvc_call(1, MURUS_IRQ_SGI_DEFAULT);
		printk(KERN_INFO "[irq] sgi send from_vcpu=%u to_vcpu=%u intid=%u status=%s\n",
		       self, 1U, MURUS_IRQ_SGI_DEFAULT, murus_sgi_status(st));
		if (st != MURUS_IRQ_SGI_NOT_READY)
			ok = 0;
	}
	dev->early_ok = ok;
	return 0;
}

/* HVC #6 negatives run before smp_init() brings up the secondary vCPU. */
early_initcall(murus_irq_early_negatives);
device_initcall(murus_irq_probe);

MODULE_DESCRIPTION("Murus virtual interrupt test driver");
MODULE_LICENSE("GPL");
