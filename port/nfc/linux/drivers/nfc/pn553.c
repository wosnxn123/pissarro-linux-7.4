// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pissarro Android NCI transport, derived from Rely drivers/nfc/pn553.c.
 * Copyright (C) 2010 Trusted Logic S.A.
 * Copyright (C) 2013-2019 NXP Semiconductors
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "pn553.h"

#define PN553_WAKE_MS			2000

/* MT6877 mach/upmu_hw.h and the Pissarro pn544_probe() XO_NFC setting. */
#define MT6359_DCXO_CW19		0x07b6
#define MT6359_XO_EXTBUF3_RSEL		GENMASK(9, 7)
#define MT6359_XO_NFC_50_OHM		3

struct pn553 {
	struct miscdevice misc;
	struct kref ref;
	struct i2c_client *client;
	struct gpio_desc *irq_gpio;
	struct gpio_desc *ven;
	struct gpio_desc *firm;
	struct mutex io_lock;
	char *buf;
	wait_queue_head_t readq;
	spinlock_t irq_lock;
	bool armed;
	bool powered;
	bool removed;
};

/* CLKREQ is wired to SRCLKENAI0. Retain the firmware's clock-buffer
 * routing and enable policy; only tune the NFC output, never the other XOs.
 */
static int pn553_setup_xo(struct device *dev)
{
	struct device_node *np = of_parse_phandle(dev->of_node, "xiaomi,pmic", 0);
	struct platform_device *pdev;
	struct mt6397_chip *pmic;
	int ret = -EPROBE_DEFER;

	if (!np || !of_device_is_compatible(np, "mediatek,mt6359")) {
		of_node_put(np);
		return -EINVAL;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;

	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev)) {
		pmic = platform_get_drvdata(pdev);
		if (pmic->chip_id != MT6359_CHIP_ID)
			ret = -ENODEV;
		else
			ret = regmap_update_bits(pmic->regmap, MT6359_DCXO_CW19,
						 MT6359_XO_EXTBUF3_RSEL,
						 FIELD_PREP(MT6359_XO_EXTBUF3_RSEL,
							    MT6359_XO_NFC_50_OHM));
	}
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

/* The controller holds IRQ high across split header/payload reads. Mask
 * it on the first assertion and only rearm when a consumer sees it low.
 */
static void pn553_set_irq(struct pn553 *nfc, bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&nfc->irq_lock, flags);
	if (nfc->armed != enable) {
		WRITE_ONCE(nfc->armed, enable);
		if (enable)
			enable_irq(nfc->client->irq);
		else
			disable_irq_nosync(nfc->client->irq);
	}
	spin_unlock_irqrestore(&nfc->irq_lock, flags);
}

static irqreturn_t pn553_irq(int irq, void *data)
{
	struct pn553 *nfc = data;
	struct device *dev = &nfc->client->dev;

	pn553_set_irq(nfc, false);
	if (device_may_wakeup(dev))
		pm_wakeup_event(dev, PN553_WAKE_MS);
	wake_up_interruptible(&nfc->readq);
	return IRQ_HANDLED;
}

/* Called under io_lock, including the GPIO check before each I2C read. */
static int pn553_ready(struct pn553 *nfc)
{
	int ready;

	if (!nfc->powered)
		return 0;
	ready = gpiod_get_value_cansleep(nfc->irq_gpio);
	if (!ready)
		pn553_set_irq(nfc, true);
	return ready;
}

static __poll_t pn553_poll(struct file *file, poll_table *wait)
{
	struct pn553 *nfc = file->private_data;
	int ready;

	poll_wait(file, &nfc->readq, wait);
	guard(mutex)(&nfc->io_lock);
	if (nfc->removed)
		return EPOLLERR | EPOLLHUP;
	ready = pn553_ready(nfc);
	if (ready < 0)
		return EPOLLERR;
	return (ready ? EPOLLIN | EPOLLRDNORM : 0) |
	       (nfc->powered ? EPOLLOUT | EPOLLWRNORM : 0);
}

static ssize_t pn553_read(struct file *file, char __user *buf, size_t len,
			  loff_t *pos)
{
	struct pn553 *nfc = file->private_data;
	int ret;

	if (!len)
		return 0;
	len = min_t(size_t, len, PN553_MAX_XFER);
	for (;;) {
		if (mutex_lock_interruptible(&nfc->io_lock))
			return -ERESTARTSYS;
		if (nfc->removed) {
			ret = -ENODEV;
			break;
		}
		ret = pn553_ready(nfc);
		if (ret < 0)
			break;
		if (ret) {
			ret = i2c_master_recv_dmasafe(nfc->client, nfc->buf, len);
			/* Rely requires a 1 ms guard between transfers. */
			usleep_range(1000, 1100);
			if (ret > 0 && copy_to_user(buf, nfc->buf, ret))
				ret = -EFAULT;
			break;
		}
		mutex_unlock(&nfc->io_lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		/* Don't block the writer or power ioctl while waiting for data. */
		ret = wait_event_interruptible(nfc->readq, READ_ONCE(nfc->removed) ||
			(READ_ONCE(nfc->powered) && !READ_ONCE(nfc->armed)));
		if (ret)
			return ret;
	}
	mutex_unlock(&nfc->io_lock);
	return ret;
}

static ssize_t pn553_write(struct file *file, const char __user *buf, size_t len,
			   loff_t *pos)
{
	struct pn553 *nfc = file->private_data;
	int ret;

	if (!len)
		return 0;
	len = min_t(size_t, len, PN553_MAX_XFER);
	guard(mutex)(&nfc->io_lock);
	if (nfc->removed)
		return -ENODEV;
	if (!nfc->powered)
		return -EHOSTDOWN;
	if (copy_from_user(nfc->buf, buf, len))
		return -EFAULT;
	ret = i2c_master_send_dmasafe(nfc->client, nfc->buf, len);
	usleep_range(1000, 1100);
	return ret == len ? ret : -EIO;
}

static int pn553_ven(struct pn553 *nfc, bool on)
{
	int ret = gpiod_set_value_cansleep(nfc->ven, on);

	if (!ret)
		WRITE_ONCE(nfc->powered, on);
	return ret;
}

static long pn553_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pn553 *nfc = file->private_data;
	const struct pn553_sequence *seq;
	int i, ret;

	ret = pn553_decode_ioctl(cmd, arg, &seq);
	if (ret)
		return ret;
	guard(mutex)(&nfc->io_lock);
	if (nfc->removed)
		return -ENODEV;
	pn553_set_irq(nfc, false);
	for (i = 0; i < seq->count; i++) {
		const struct pn553_step *step = &seq->steps[i];

		switch (step->action) {
		case PN553_WAIT:
			break;
		case PN553_VEN_LOW:
		case PN553_VEN_HIGH:
			ret = pn553_ven(nfc, step->action == PN553_VEN_HIGH);
			break;
		case PN553_FIRM_LOW:
		case PN553_FIRM_HIGH:
			ret = gpiod_set_value_cansleep(nfc->firm,
						       step->action == PN553_FIRM_HIGH);
			break;
		}
		if (ret)
			break;
		if (step->delay_ms)
			msleep(step->delay_ms);
	}
	wake_up_interruptible(&nfc->readq);
	return ret;
}

static void pn553_free(struct kref *ref)
{
	kfree(container_of(ref, struct pn553, ref));
}

static void pn553_put(void *data)
{
	struct pn553 *nfc = data;

	kref_put(&nfc->ref, pn553_free);
}

static int pn553_open(struct inode *inode, struct file *file)
{
	struct pn553 *nfc = container_of(file->private_data, struct pn553, misc);

	/* misc_open serializes us against misc_deregister. The descriptor may
	 * outlive the I2C client, but access to devres ends at remove().
	 */
	kref_get(&nfc->ref);
	file->private_data = nfc;
	return stream_open(inode, file);
}

static int pn553_release(struct inode *inode, struct file *file)
{
	pn553_put(file->private_data);
	return 0;
}

static const struct file_operations pn553_fops = {
	.owner = THIS_MODULE,
	.open = pn553_open,
	.release = pn553_release,
	.read = pn553_read,
	.write = pn553_write,
	.poll = pn553_poll,
	.unlocked_ioctl = pn553_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = pn553_ioctl,
#endif
};

static int pn553_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct pn553 *nfc;
	int ret;

	if (!of_machine_is_compatible("xiaomi,pissarro") ||
	    !i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;
	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing NFC interrupt\n");
	ret = pn553_setup_xo(dev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot configure XO_NFC\n");

	nfc = kzalloc_obj(*nfc);
	if (!nfc)
		return -ENOMEM;
	kref_init(&nfc->ref);
	ret = devm_add_action_or_reset(dev, pn553_put, nfc);
	if (ret)
		return ret;
	nfc->client = client;
	mutex_init(&nfc->io_lock);
	spin_lock_init(&nfc->irq_lock);
	init_waitqueue_head(&nfc->readq);
	i2c_set_clientdata(client, nfc);
	nfc->buf = devm_kmalloc(dev, PN553_MAX_XFER, GFP_KERNEL);
	if (!nfc->buf)
		return -ENOMEM;
	nfc->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(nfc->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(nfc->irq_gpio), "IRQ GPIO\n");
	nfc->ven = devm_gpiod_get(dev, "ven", GPIOD_OUT_LOW);
	if (IS_ERR(nfc->ven))
		return dev_err_probe(dev, PTR_ERR(nfc->ven), "VEN GPIO\n");
	nfc->firm = devm_gpiod_get(dev, "firm", GPIOD_OUT_LOW);
	if (IS_ERR(nfc->firm))
		return dev_err_probe(dev, PTR_ERR(nfc->firm), "FIRM GPIO\n");

	/* I2C core owns the wake IRQ from the wakeup-source property. */
	ret = devm_request_irq(dev, client->irq, pn553_irq,
			       IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN, "nq-nci", nfc);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request NFC interrupt\n");

	/* Rely VEN_ALWAYS_ON: 5 ms VDDIO guard followed by 5 ms reset. */
	msleep(5);
	ret = pn553_ven(nfc, false);
	if (ret)
		return ret;
	msleep(5);
	ret = pn553_ven(nfc, true);
	if (ret)
		return ret;

	nfc->misc.minor = MISC_DYNAMIC_MINOR;
	nfc->misc.name = "nq-nci";
	nfc->misc.fops = &pn553_fops;
	nfc->misc.parent = dev;
	ret = misc_register(&nfc->misc);
	if (ret)
		pn553_ven(nfc, false);
	return ret;
}

static void pn553_remove(struct i2c_client *client)
{
	struct pn553 *nfc = i2c_get_clientdata(client);

	misc_deregister(&nfc->misc);
	guard(mutex)(&nfc->io_lock);
	WRITE_ONCE(nfc->removed, true);
	pn553_set_irq(nfc, false);
	wake_up_interruptible(&nfc->readq);
	pn553_ven(nfc, false);
	gpiod_set_value_cansleep(nfc->firm, 0);
}

static DEFINE_SIMPLE_DEV_PM_OPS(pn553_pm, pinctrl_pm_select_sleep_state,
				pinctrl_pm_select_default_state);

static const struct of_device_id pn553_match[] = {
	{ .compatible = "qcom,nq-nci" },
	{ }
};
MODULE_DEVICE_TABLE(of, pn553_match);

static struct i2c_driver pn553_driver = {
	.driver = {
		.name = "nq-nci",
		.of_match_table = pn553_match,
		.pm = pm_sleep_ptr(&pn553_pm),
	},
	.probe = pn553_probe,
	.remove = pn553_remove,
};
module_i2c_driver(pn553_driver);

MODULE_DESCRIPTION("Xiaomi Pissarro Android NXP I2C NFC transport");
MODULE_LICENSE("GPL");
