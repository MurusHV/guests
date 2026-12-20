// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: GPL-2.0-only
/*
 * Murus static IPC endpoint driver.
 *
 * The device tree describes each one-way channel endpoint as an
 * "murus,ipc" platform device with an 8192-byte shared ring resource.  EL2
 * owns the stage-2 mapping and the HVC #4 doorbell; this driver only exposes
 * the ring and the doorbell/IRQ ABI to the guest.
 */
#include <linux/atomic.h>
#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/mm.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define MURUS_IPC_REGION_SIZE 8192
#define MURUS_IPC_IO_MAGIC 0xB7

struct murus_ipc_info {
	__u32 version;
	__u32 channel;
	__u32 role;
	__u32 reserved;
};

#define MURUS_IPC_IOC_DOORBELL _IO(MURUS_IPC_IO_MAGIC, 0)
#define MURUS_IPC_IOC_INFO _IOR(MURUS_IPC_IO_MAGIC, 1, struct murus_ipc_info)
#define MURUS_IPC_IOC_ACK _IO(MURUS_IPC_IO_MAGIC, 2)

#define MURUS_IPC_ROLE_SENDER 0
#define MURUS_IPC_ROLE_RECEIVER 1

struct murus_ipc {
	struct miscdevice misc;
	struct resource *res;
	unsigned int channel;
	bool sender;
	atomic_t events;
	wait_queue_head_t wait;
	char name[32];
};

static noinline u64 murus_ipc_hvc(u64 channel)
{
	register u64 x0 asm("x0") = channel;

	asm volatile("hvc #4" : "+r"(x0) : : "memory");
	return x0;
}

static int murus_ipc_open(struct inode *inode, struct file *file)
{
	file->private_data = container_of(file->private_data, struct murus_ipc,
					  misc);
	return 0;
}

static int murus_ipc_release(struct inode *inode, struct file *file)
{
	return 0;
}

static ssize_t murus_ipc_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct murus_ipc *ipc = file->private_data;
	u32 events;

	if (ipc->sender || count < sizeof(events))
		return -EINVAL;
	if (file->f_flags & O_NONBLOCK) {
		events = atomic_xchg(&ipc->events, 0);
		if (!events)
			return -EAGAIN;
	} else {
		if (wait_event_interruptible(ipc->wait,
					     atomic_read(&ipc->events) != 0))
			return -ERESTARTSYS;
		events = atomic_xchg(&ipc->events, 0);
	}
	if (put_user(events, (u32 __user *)buf))
		return -EFAULT;
	return sizeof(events);
}

static __poll_t murus_ipc_poll(struct file *file, poll_table *wait)
{
	struct murus_ipc *ipc = file->private_data;
	__poll_t mask = 0;

	if (ipc->sender)
		return EPOLLOUT | EPOLLWRNORM;
	poll_wait(file, &ipc->wait, wait);
	if (atomic_read(&ipc->events))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static long murus_ipc_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct murus_ipc *ipc = file->private_data;
	struct murus_ipc_info info;

	switch (cmd) {
	case MURUS_IPC_IOC_DOORBELL: {
		u64 rc;

		if (!ipc->sender)
			return -EPERM;
		rc = murus_ipc_hvc(ipc->channel);
		if (rc == 0)
			return 0;
		if (rc == (~0ULL))
			return -EINVAL;
		if (rc == (~0ULL - 1))
			return -ENOTCONN;
		return -EIO;
	}
	case MURUS_IPC_IOC_INFO:
		memset(&info, 0, sizeof(info));
		info.version = 1;
		info.channel = ipc->channel;
		info.role = ipc->sender ? MURUS_IPC_ROLE_SENDER :
					MURUS_IPC_ROLE_RECEIVER;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	case MURUS_IPC_IOC_ACK:
		if (ipc->sender)
			return -EPERM;
		atomic_set(&ipc->events, 0);
		return 0;
	default:
		return -ENOTTY;
	}
}

static int murus_ipc_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct murus_ipc *ipc = file->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff != 0 || size != MURUS_IPC_REGION_SIZE ||
	    size > resource_size(ipc->res))
		return -EINVAL;
	if (remap_pfn_range(vma, vma->vm_start,
			    (ipc->res->start >> PAGE_SHIFT), size,
			    vma->vm_page_prot))
		return -EAGAIN;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	return 0;
}

static const struct file_operations murus_ipc_fops = {
	.owner = THIS_MODULE,
	.open = murus_ipc_open,
	.release = murus_ipc_release,
	.read = murus_ipc_read,
	.poll = murus_ipc_poll,
	.unlocked_ioctl = murus_ipc_ioctl,
	.mmap = murus_ipc_mmap,
	.llseek = noop_llseek,
};

static irqreturn_t murus_ipc_irq(int irq, void *data)
{
	struct murus_ipc *ipc = data;

	atomic_inc(&ipc->events);
	wake_up_interruptible_all(&ipc->wait);
	return IRQ_HANDLED;
}

static int murus_ipc_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct murus_ipc *ipc;
	const char *role;
	u32 channel;
	int ret;
	int irq;

	ipc = devm_kzalloc(&pdev->dev, sizeof(*ipc), GFP_KERNEL);
	if (!ipc)
		return -ENOMEM;

	if (of_property_read_u32(np, "murus,channel-id", &channel) ||
	    of_property_read_string(np, "murus,role", &role))
		return -EINVAL;
	if (channel >= 8)
		return -EINVAL;
	if (!strcmp(role, "sender"))
		ipc->sender = true;
	else if (strcmp(role, "receiver"))
		return -EINVAL;

	ipc->res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!ipc->res || resource_size(ipc->res) < MURUS_IPC_REGION_SIZE)
		return -ENODEV;
	ipc->channel = channel;
	init_waitqueue_head(&ipc->wait);
	atomic_set(&ipc->events, 0);

	if (!ipc->sender) {
		irq = platform_get_irq_optional(pdev, 0);
		if (irq <= 0)
			return irq == -EPROBE_DEFER ? -EPROBE_DEFER : -EINVAL;
		ret = devm_request_irq(&pdev->dev, irq, murus_ipc_irq, 0,
				       dev_name(&pdev->dev), ipc);
		if (ret)
			return ret;
	}

	snprintf(ipc->name, sizeof(ipc->name), "murus-ipc%u", channel);
	ipc->misc.minor = MISC_DYNAMIC_MINOR;
	ipc->misc.name = ipc->name;
	ipc->misc.nodename = ipc->name;
	ipc->misc.fops = &murus_ipc_fops;
	ipc->misc.mode = 0600;
	ipc->misc.parent = &pdev->dev;
	platform_set_drvdata(pdev, ipc);
	ret = misc_register(&ipc->misc);
	if (ret)
		return ret;

	return 0;
}

static void murus_ipc_remove(struct platform_device *pdev)
{
	struct murus_ipc *ipc = platform_get_drvdata(pdev);

	misc_deregister(&ipc->misc);
}

static const struct of_device_id murus_ipc_of_match[] = {
	{ .compatible = "murus,ipc" },
	{ }
};
MODULE_DEVICE_TABLE(of, murus_ipc_of_match);

static struct platform_driver murus_ipc_driver = {
	.driver = {
		.name = "murus-ipc",
		.of_match_table = murus_ipc_of_match,
	},
	.probe = murus_ipc_probe,
	.remove = murus_ipc_remove,
};

module_platform_driver(murus_ipc_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Murus contributors");
MODULE_DESCRIPTION("Murus static IPC channel endpoint");
