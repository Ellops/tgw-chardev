// SPDX-License-Identifier: Dual MIT/GPL
/*
 * tgw_ring - Out-of-tree Linux character device driver (/dev/tgw_ring)
 *
 * Exposes a spinlock-protected kfifo ring buffer of fixed-point 40-byte
 * telemetry samples (`struct tgw_sample`) with blocking/non-blocking read(),
 * write(), poll(), ioctl(), sysfs attributes, and an optional kernel timer
 * simulator for testing without physical hardware.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/build_bug.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "compat.h"
#include "uapi/tgw_ring.h"

static unsigned int ring_size = TGW_DEFAULT_RING_SIZE;
module_param(ring_size, uint, 0444);
MODULE_PARM_DESC(ring_size, "Ring buffer capacity in samples (rounded up to power of 2, default 64)");

static bool sim_enable;
module_param(sim_enable, bool, 0444);
MODULE_PARM_DESC(sim_enable, "Enable periodic kernel timer telemetry generator at load time");

static unsigned int sim_period_ms = 500;
module_param(sim_period_ms, uint, 0444);
MODULE_PARM_DESC(sim_period_ms, "Simulator timer period in milliseconds (10..10000)");

static unsigned int default_uid = 0x32000001U;
module_param(default_uid, uint, 0444);
MODULE_PARM_DESC(default_uid, "Default 32-bit device_uid for kernel-generated samples");

struct tgw_ring_dev {
	dev_t devno;
	struct cdev cdev;
	struct class *cls;
	struct device *device;
	DECLARE_KFIFO_PTR(fifo, struct tgw_sample);
	spinlock_t lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	struct timer_list sim_timer;
	u64 produced;
	u64 consumed;
	u64 dropped;
	u32 next_seq;
	u32 sim_uid;
	u32 sim_period_ms;
	bool sim_enabled;
};

static struct tgw_ring_dev g_tgw_dev;

static bool tgw_fifo_has_data(struct tgw_ring_dev *dev)
{
	unsigned long flags;
	bool has_data;

	spin_lock_irqsave(&dev->lock, flags);
	has_data = !kfifo_is_empty(&dev->fifo);
	spin_unlock_irqrestore(&dev->lock, flags);
	return has_data;
}

/* Caller must hold dev->lock. */
static void tgw_push_locked(struct tgw_ring_dev *dev, struct tgw_sample *sample)
{
	if (sample->timestamp_ns == 0)
		sample->timestamp_ns = ktime_get_ns();
	if (sample->sequence == 0)
		sample->sequence = ++dev->next_seq;
	else if (sample->sequence > dev->next_seq)
		dev->next_seq = sample->sequence;

	if (kfifo_in(&dev->fifo, sample, 1) == 1)
		dev->produced++;
	else
		dev->dropped++;
}

static void tgw_build_sim_sample_locked(struct tgw_ring_dev *dev, struct tgw_sample *out, bool fault)
{
	u32 seq = dev->next_seq + 1;
	u32 phase = seq % 12U;

	memset(out, 0, sizeof(*out));
	out->timestamp_ns = ktime_get_ns();
	out->device_uid = dev->sim_uid;
	out->sequence = seq;
	out->temp_mc = fault ? 92500 : (41500 + (s32)(phase * 650U));
	out->current_ma = fault ? 16200 : (3150 + (s32)(phase * 140U));
	out->vibration_mg = fault ? 2850 : (280 + (s32)(phase * 30U));
	out->battery_mv = (u16)(3760U - (u16)((seq % 8U) * 20U));
	out->rssi_dbm = (s16)(-56 - (s16)(seq % 9U));
	out->flags = TGW_FLAG_CALIBRATED;
	if (out->battery_mv < 3300U)
		out->flags |= TGW_FLAG_LOW_BATTERY;
	if (fault)
		out->flags |= TGW_FLAG_FAULT;
}

static void tgw_sim_timer_cb(struct timer_list *t)
{
	struct tgw_ring_dev *dev = tgw_timer_container_of(dev, t, sim_timer);
	struct tgw_sample sample;
	unsigned long flags;
	u32 period_ms;
	bool active;

	spin_lock_irqsave(&dev->lock, flags);
	active = dev->sim_enabled;
	period_ms = dev->sim_period_ms;
	if (active) {
		tgw_build_sim_sample_locked(dev, &sample, false);
		tgw_push_locked(dev, &sample);
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	if (active) {
		wake_up_interruptible(&dev->read_wq);
		mod_timer(&dev->sim_timer, jiffies + msecs_to_jiffies(period_ms));
	}
}

static void tgw_set_sim_state(struct tgw_ring_dev *dev, bool enable, u32 period_ms, u32 uid)
{
	unsigned long flags;

	if (period_ms < TGW_SIM_MIN_PERIOD_MS)
		period_ms = TGW_SIM_MIN_PERIOD_MS;
	else if (period_ms > TGW_SIM_MAX_PERIOD_MS)
		period_ms = TGW_SIM_MAX_PERIOD_MS;

	spin_lock_irqsave(&dev->lock, flags);
	dev->sim_enabled = enable;
	dev->sim_period_ms = period_ms;
	if (uid != 0)
		dev->sim_uid = uid;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (enable)
		mod_timer(&dev->sim_timer, jiffies + msecs_to_jiffies(period_ms));
	else
		tgw_timer_delete_sync(&dev->sim_timer);
}

static void tgw_snapshot_stats(struct tgw_ring_dev *dev, struct tgw_ring_stats *stats)
{
	unsigned long flags;

	memset(stats, 0, sizeof(*stats));
	spin_lock_irqsave(&dev->lock, flags);
	stats->produced = dev->produced;
	stats->consumed = dev->consumed;
	stats->dropped = dev->dropped;
	stats->depth = kfifo_len(&dev->fifo);
	stats->capacity = kfifo_size(&dev->fifo);
	stats->sim_enabled = dev->sim_enabled ? 1U : 0U;
	stats->sim_period_ms = dev->sim_period_ms;
	spin_unlock_irqrestore(&dev->lock, flags);
}

static int tgw_open(struct inode *inode, struct file *filp)
{
	filp->private_data = &g_tgw_dev;
	return 0;
}

static int tgw_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static ssize_t tgw_read(struct file *filp, char __user *buf, size_t count, loff_t *ppos)
{
	struct tgw_ring_dev *dev = filp->private_data;
	struct tgw_sample sample;
	unsigned long flags;
	unsigned int got;
	int ret;

	if (count < sizeof(sample))
		return -EINVAL;

	for (;;) {
		spin_lock_irqsave(&dev->lock, flags);
		got = kfifo_out(&dev->fifo, &sample, 1);
		if (got == 1U) {
			dev->consumed++;
			spin_unlock_irqrestore(&dev->lock, flags);
			break;
		}
		spin_unlock_irqrestore(&dev->lock, flags);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(dev->read_wq, tgw_fifo_has_data(dev));
		if (ret)
			return ret;
	}

	if (copy_to_user(buf, &sample, sizeof(sample)))
		return -EFAULT;

	wake_up_interruptible(&dev->write_wq);
	return (ssize_t)sizeof(sample);
}

static ssize_t tgw_write(struct file *filp, const char __user *buf, size_t count, loff_t *ppos)
{
	struct tgw_ring_dev *dev = filp->private_data;
	struct tgw_sample sample;
	unsigned long flags;
	bool pushed;

	if (count != sizeof(sample))
		return -EINVAL;

	if (copy_from_user(&sample, buf, sizeof(sample)))
		return -EFAULT;

	spin_lock_irqsave(&dev->lock, flags);
	if (kfifo_is_full(&dev->fifo)) {
		dev->dropped++;
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ENOSPC;
	}
	if (sample.timestamp_ns == 0)
		sample.timestamp_ns = ktime_get_ns();
	if (sample.sequence == 0)
		sample.sequence = ++dev->next_seq;
	else if (sample.sequence > dev->next_seq)
		dev->next_seq = sample.sequence;
	pushed = kfifo_in(&dev->fifo, &sample, 1) == 1U;
	if (pushed)
		dev->produced++;
	else
		dev->dropped++;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (!pushed)
		return -ENOSPC;

	wake_up_interruptible(&dev->read_wq);
	return (ssize_t)sizeof(sample);
}

static __poll_t tgw_poll(struct file *filp, poll_table *wait)
{
	struct tgw_ring_dev *dev = filp->private_data;
	unsigned long flags;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	spin_lock_irqsave(&dev->lock, flags);
	if (!kfifo_is_empty(&dev->fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!kfifo_is_full(&dev->fifo))
		mask |= EPOLLOUT | EPOLLWRNORM;
	spin_unlock_irqrestore(&dev->lock, flags);

	return mask;
}

static long tgw_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct tgw_ring_dev *dev = filp->private_data;
	struct tgw_ring_stats stats;
	struct tgw_sim_config cfg;
	struct tgw_sample fault_sample;
	unsigned long flags;

	switch (cmd) {
	case TGW_IOC_GET_STATS:
		tgw_snapshot_stats(dev, &stats);
		if (copy_to_user((void __user *)arg, &stats, sizeof(stats)))
			return -EFAULT;
		return 0;

	case TGW_IOC_RESET:
		spin_lock_irqsave(&dev->lock, flags);
		kfifo_reset(&dev->fifo);
		dev->produced = 0;
		dev->consumed = 0;
		dev->dropped = 0;
		dev->next_seq = 0;
		spin_unlock_irqrestore(&dev->lock, flags);
		wake_up_interruptible(&dev->write_wq);
		return 0;

	case TGW_IOC_SET_SIM:
		if (copy_from_user(&cfg, (const void __user *)arg, sizeof(cfg)))
			return -EFAULT;
		if (cfg.enable != 0U &&
		    (cfg.period_ms < TGW_SIM_MIN_PERIOD_MS ||
		     cfg.period_ms > TGW_SIM_MAX_PERIOD_MS))
			return -EINVAL;
		tgw_set_sim_state(dev, cfg.enable != 0U,
				  cfg.period_ms != 0U ? cfg.period_ms : dev->sim_period_ms,
				  cfg.device_uid);
		return 0;

	case TGW_IOC_INJECT_FAULT:
		spin_lock_irqsave(&dev->lock, flags);
		if (kfifo_is_full(&dev->fifo)) {
			dev->dropped++;
			spin_unlock_irqrestore(&dev->lock, flags);
			return -ENOSPC;
		}
		tgw_build_sim_sample_locked(dev, &fault_sample, true);
		tgw_push_locked(dev, &fault_sample);
		spin_unlock_irqrestore(&dev->lock, flags);
		wake_up_interruptible(&dev->read_wq);
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations tgw_fops = {
	.owner          = THIS_MODULE,
	.open           = tgw_open,
	.release        = tgw_release,
	.read           = tgw_read,
	.write          = tgw_write,
	.poll           = tgw_poll,
	.unlocked_ioctl = tgw_ioctl,
	.llseek         = no_llseek,
};

/* ---------- Sysfs Attributes (/sys/class/tgw_ring/tgw_ring/) ---------- */

static ssize_t stats_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct tgw_ring_dev *dev = dev_get_drvdata(d);
	struct tgw_ring_stats stats;

	tgw_snapshot_stats(dev, &stats);
	return sysfs_emit(buf,
			  "produced=%llu consumed=%llu dropped=%llu depth=%u capacity=%u sim_enabled=%u sim_period_ms=%u\n",
			  stats.produced, stats.consumed, stats.dropped,
			  stats.depth, stats.capacity,
			  stats.sim_enabled, stats.sim_period_ms);
}
static DEVICE_ATTR_RO(stats);

static ssize_t sim_enable_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct tgw_ring_dev *dev = dev_get_drvdata(d);
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&dev->lock, flags);
	enabled = dev->sim_enabled;
	spin_unlock_irqrestore(&dev->lock, flags);
	return sysfs_emit(buf, "%u\n", enabled ? 1U : 0U);
}

static ssize_t sim_enable_store(struct device *d, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct tgw_ring_dev *dev = dev_get_drvdata(d);
	unsigned long flags;
	u32 period_ms;
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	spin_lock_irqsave(&dev->lock, flags);
	period_ms = dev->sim_period_ms;
	spin_unlock_irqrestore(&dev->lock, flags);

	tgw_set_sim_state(dev, val, period_ms, 0);
	return (ssize_t)count;
}
static DEVICE_ATTR_RW(sim_enable);

static ssize_t sim_period_ms_show(struct device *d, struct device_attribute *attr, char *buf)
{
	struct tgw_ring_dev *dev = dev_get_drvdata(d);
	unsigned long flags;
	u32 period_ms;

	spin_lock_irqsave(&dev->lock, flags);
	period_ms = dev->sim_period_ms;
	spin_unlock_irqrestore(&dev->lock, flags);
	return sysfs_emit(buf, "%u\n", period_ms);
}

static ssize_t sim_period_ms_store(struct device *d, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct tgw_ring_dev *dev = dev_get_drvdata(d);
	unsigned long flags;
	unsigned int val;
	bool enabled;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret)
		return ret;
	if (val < TGW_SIM_MIN_PERIOD_MS || val > TGW_SIM_MAX_PERIOD_MS)
		return -EINVAL;

	spin_lock_irqsave(&dev->lock, flags);
	enabled = dev->sim_enabled;
	spin_unlock_irqrestore(&dev->lock, flags);

	tgw_set_sim_state(dev, enabled, val, 0);
	return (ssize_t)count;
}
static DEVICE_ATTR_RW(sim_period_ms);

static struct attribute *tgw_ring_attrs[] = {
	&dev_attr_stats.attr,
	&dev_attr_sim_enable.attr,
	&dev_attr_sim_period_ms.attr,
	NULL,
};
ATTRIBUTE_GROUPS(tgw_ring);

static char *tgw_devnode(TGW_DEVNODE_CONST struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return NULL;
}

static int __init tgw_ring_init(void)
{
	unsigned int cap;
	int ret;

	BUILD_BUG_ON(sizeof(struct tgw_sample) != 40);
	BUILD_BUG_ON(sizeof(struct tgw_ring_stats) != 40);
	BUILD_BUG_ON(sizeof(struct tgw_sim_config) != 16);

	if (sim_period_ms < TGW_SIM_MIN_PERIOD_MS || sim_period_ms > TGW_SIM_MAX_PERIOD_MS) {
		pr_err("invalid sim_period_ms=%u (must be %u..%u)\n",
		       sim_period_ms, TGW_SIM_MIN_PERIOD_MS, TGW_SIM_MAX_PERIOD_MS);
		return -EINVAL;
	}

	cap = ring_size < 2U ? 2U : roundup_pow_of_two(ring_size);
	memset(&g_tgw_dev, 0, sizeof(g_tgw_dev));
	spin_lock_init(&g_tgw_dev.lock);
	init_waitqueue_head(&g_tgw_dev.read_wq);
	init_waitqueue_head(&g_tgw_dev.write_wq);
	timer_setup(&g_tgw_dev.sim_timer, tgw_sim_timer_cb, 0);
	g_tgw_dev.sim_uid = default_uid;
	g_tgw_dev.sim_period_ms = sim_period_ms;
	g_tgw_dev.sim_enabled = sim_enable;

	ret = kfifo_alloc(&g_tgw_dev.fifo, cap, GFP_KERNEL);
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&g_tgw_dev.devno, 0, 1, TGW_DEVICE_NAME);
	if (ret)
		goto err_free_fifo;

	cdev_init(&g_tgw_dev.cdev, &tgw_fops);
	g_tgw_dev.cdev.owner = THIS_MODULE;
	ret = cdev_add(&g_tgw_dev.cdev, g_tgw_dev.devno, 1);
	if (ret)
		goto err_unreg_chrdev;

	g_tgw_dev.cls = tgw_class_create(TGW_CLASS_NAME);
	if (IS_ERR(g_tgw_dev.cls)) {
		ret = PTR_ERR(g_tgw_dev.cls);
		goto err_del_cdev;
	}
	g_tgw_dev.cls->devnode = tgw_devnode;

	g_tgw_dev.device = device_create_with_groups(g_tgw_dev.cls, NULL, g_tgw_dev.devno,
						     &g_tgw_dev, tgw_ring_groups, TGW_DEVICE_NAME);
	if (IS_ERR(g_tgw_dev.device)) {
		ret = PTR_ERR(g_tgw_dev.device);
		goto err_destroy_class;
	}

	if (g_tgw_dev.sim_enabled)
		mod_timer(&g_tgw_dev.sim_timer, jiffies + msecs_to_jiffies(g_tgw_dev.sim_period_ms));

	pr_info("loaded /dev/%s (major=%u minor=%u capacity=%u sim=%u period_ms=%u)\n",
		TGW_DEVICE_NAME, MAJOR(g_tgw_dev.devno), MINOR(g_tgw_dev.devno),
		kfifo_size(&g_tgw_dev.fifo), g_tgw_dev.sim_enabled ? 1U : 0U,
		g_tgw_dev.sim_period_ms);
	return 0;

err_destroy_class:
	class_destroy(g_tgw_dev.cls);
err_del_cdev:
	cdev_del(&g_tgw_dev.cdev);
err_unreg_chrdev:
	unregister_chrdev_region(g_tgw_dev.devno, 1);
err_free_fifo:
	kfifo_free(&g_tgw_dev.fifo);
	return ret;
}

static void __exit tgw_ring_exit(void)
{
	tgw_set_sim_state(&g_tgw_dev, false, g_tgw_dev.sim_period_ms, 0);
	device_destroy(g_tgw_dev.cls, g_tgw_dev.devno);
	class_destroy(g_tgw_dev.cls);
	cdev_del(&g_tgw_dev.cdev);
	unregister_chrdev_region(g_tgw_dev.devno, 1);
	kfifo_free(&g_tgw_dev.fifo);
	pr_info("unloaded /dev/%s\n", TGW_DEVICE_NAME);
}

module_init(tgw_ring_init);
module_exit(tgw_ring_exit);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_AUTHOR("Ewerton Vasconcelos Lopes");
MODULE_DESCRIPTION("TGW1 fixed-point telemetry ring buffer character device driver");
MODULE_VERSION("0.1.0");
