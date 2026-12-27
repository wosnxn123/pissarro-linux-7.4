// SPDX-License-Identifier: GPL-2.0-only
/* K16 side key. Only part identification runs on the normal-world SPI bus.
 * Based on Rely drivers/input/fingerprint/{goodix_cap/gf_spi_tee,fpc/fpc1022_tee}.c.
 * Images, templates, and authentication never cross this driver.
 */
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pid.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeirq.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-display.h>
#include <linux/spi/spi.h>
#include <net/netlink.h>
#include <k16_fp_protocol.h>
#include <pissarro_utos.h>
#include <teei_fp.h>

struct k16_fp {
	struct spi_device *spi;
	struct regulator *vdd;
	struct gpio_desc *reset, *irq_pin;
	struct input_dev *input;
	struct notifier_block display;
	struct platform_device *fpc;
	struct miscdevice goodix;
	struct sock *nl, *peer;
	struct file *owner;
	struct pid *tgid;
	u32 portid;
	u8 vendor;
	bool powered, clock, irq_on, started, blank;
	atomic_t wait_down;
};

/* Exactly one K16 sensor owns the stock global HAL names and uTOS route. */
static DEFINE_MUTEX(fp_lock);
static struct k16_fp *sensor;
static struct TEEC_UUID goodix_ta = K16_FP_TA(K16_TA_GOODIX);
static struct TEEC_UUID fpc_ta = K16_FP_TA(K16_TA_FPC);

static int fp_reset(struct k16_fp *fp, unsigned int low_ms, unsigned int settle_ms)
{
	int ret = gpiod_set_value_cansleep(fp->reset, 1);

	if (ret)
		return ret;
	fsleep(low_ms * 1000);
	ret = gpiod_set_value_cansleep(fp->reset, 0);
	if (!ret)
		fsleep(settle_ms * 1000);
	return ret;
}

static int fp_power(struct k16_fp *fp, bool on)
{
	int ret;

	if (fp->powered == on)
		return 0;
	if (!on) {
		ret = gpiod_set_value_cansleep(fp->reset, 1);
		if (ret)
			return ret;
	}
	ret = on ? regulator_enable(fp->vdd) : regulator_disable(fp->vdd);
	if (!ret)
		fp->powered = on;
	return ret;
}

/* uTOS controls the SPI registers itself. Keep only the controller's PM
 * reference while the HAL needs its clock, not a second set of clock votes.
 */
static int fp_clock(struct k16_fp *fp, bool on)
{
	struct device *controller = fp->spi->controller->dev.parent;
	int ret;

	if (fp->clock == on)
		return 0;
	if (on) {
		if (!fp->powered)
			return -EHOSTDOWN;
		ret = pm_runtime_resume_and_get(controller);
		if (ret < 0)
			return ret;
	} else {
		pm_runtime_put(controller);
	}
	fp->clock = on;
	return 0;
}

static void fp_stop(void *data)
{
	struct k16_fp *fp = data;

	fp_clock(fp, false);
	if (fp_power(fp, false))
		dev_err(&fp->spi->dev, "VFP shutdown failed\n");
}

static int fp_identify(struct k16_fp *fp, struct TEEC_UUID **ta)
{
	/* Keep the two Goodix commands in separate CS intervals. FPC reads
	 * register 252 with CS continuously asserted over command and data.
	 */
	u8 *buf __free(kfree) = kzalloc(16, GFP_KERNEL);
	struct spi_transfer xfer[] = {
		{ .speed_hz = 1000000, .delay = { .value = 5, .unit = SPI_DELAY_UNIT_USECS } },
		{ .speed_hz = 1000000, .delay = { .value = 5, .unit = SPI_DELAY_UNIT_USECS } },
	};
	int ret;

	if (!buf)
		return -ENOMEM;
	ret = fp_reset(fp, 15, 1);
	if (ret)
		return ret;
	buf[0] = 0xf0;
	xfer[0].tx_buf = buf;
	xfer[0].len = 3;
	ret = spi_sync_transfer(fp->spi, xfer, 1);
	if (ret)
		return ret;
	buf[4] = 0xf1;
	xfer[1].tx_buf = buf + 4;
	xfer[1].rx_buf = buf + 4;
	xfer[1].len = 5;
	ret = spi_sync_transfer(fp->spi, xfer + 1, 1);
	if (ret)
		return ret;
	if (k16_goodix_id(buf + 5)) {
		*ta = &goodix_ta;
		return 0;
	}
	ret = fp_reset(fp, 5, 5);
	if (ret)
		return ret;
	buf[0] = 252;
	xfer[0].len = 1;
	xfer[1].tx_buf = buf + 10;
	xfer[1].rx_buf = buf + 12;
	xfer[1].len = 2;
	ret = spi_sync_transfer(fp->spi, xfer, ARRAY_SIZE(xfer));
	if (ret)
		return ret;
	if (!k16_fpc_id(buf + 12))
		return -ENODEV;
	*ta = &fpc_ta;
	return 0;
}

/* Netlink 29 carries a one-byte event in a 16-byte payload. The receiving
 * socket must belong to the process holding the sensor device. Never use
 * a destination supplied in the message header or payload.
 */
static void gf_register_peer(struct sk_buff *skb)
{
	guard(mutex)(&fp_lock);
	if (sensor && sensor->tgid == task_tgid(current) &&
	    nlmsg_ok(nlmsg_hdr(skb), skb->len)) {
		sensor->peer = NETLINK_CB(skb).sk;
		WRITE_ONCE(sensor->portid, NETLINK_CB(skb).portid);
	}
}

static void gf_release_peer(struct sock *sk, unsigned long *groups)
{
	guard(mutex)(&fp_lock);
	if (sensor && sensor->peer == sk) {
		sensor->peer = NULL;
		WRITE_ONCE(sensor->portid, 0);
	}
}

static void gf_notify(struct k16_fp *fp, u8 event)
{
	u32 portid = READ_ONCE(fp->portid);
	struct sk_buff *skb;
	struct nlmsghdr *msg;
	u8 *payload;

	if (!portid || !READ_ONCE(fp->started))
		return;
	skb = nlmsg_new(GF_EVENT_SIZE, GFP_KERNEL);
	if (!skb)
		return;
	msg = nlmsg_put(skb, 0, 0, 0, GF_EVENT_SIZE, 0);
	if (!msg) {
		kfree_skb(skb);
		return;
	}
	payload = nlmsg_data(msg);
	memset(payload, 0, GF_EVENT_SIZE);
	payload[0] = event;
	netlink_unicast(fp->nl, skb, portid, MSG_DONTWAIT);
}

static int fp_display(struct notifier_block *nb, unsigned long event, void *arg)
{
	struct k16_fp *fp = container_of(nb, struct k16_fp, display);
	bool blank;

	if (event != MTK_DISP_EVENT_BLANK)
		return NOTIFY_DONE;
	blank = *(int *)arg == MTK_DISP_BLANK_POWERDOWN;
	WRITE_ONCE(fp->blank, blank);
	if (!fp->fpc) {
		atomic_set(&fp->wait_down, blank);
		gf_notify(fp, blank ? GF_NETLINK_SCREEN_OFF : GF_NETLINK_SCREEN_ON);
	}
	return NOTIFY_OK;
}

static void fp_key(struct k16_fp *fp, unsigned int key)
{
	input_report_key(fp->input, key, 1);
	input_sync(fp->input);
	input_report_key(fp->input, key, 0);
	input_sync(fp->input);
}

static irqreturn_t fp_irq(int irq, void *data)
{
	struct k16_fp *fp = data;
	struct device *dev = &fp->spi->dev;

	if (device_may_wakeup(dev))
		pm_wakeup_event(dev, 2000);
	if (fp->fpc)
		sysfs_notify(&fp->fpc->dev.kobj, NULL, "irq");
	else
		gf_notify(fp, GF_NETLINK_IRQ);
	if (READ_ONCE(fp->blank) && atomic_xchg(&fp->wait_down, 0))
		fp_key(fp, fp->fpc ? KEY_WAKEUP : KEY_RIGHT);
	return IRQ_HANDLED;
}

static int fp_flag(const char *buf, bool *on)
{
	if (sysfs_streq(buf, "enable"))
		*on = true;
	else if (sysfs_streq(buf, "disable"))
		*on = false;
	else
		return kstrtobool(buf, on);
	return 0;
}

/* FPC is a platform sysfs ABI on this ROM, not a Goodix character device. */
static ssize_t irq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int value;

	guard(mutex)(&fp_lock);
	if (!sensor || !sensor->fpc)
		return -ENODEV;
	value = gpiod_get_value_cansleep(sensor->irq_pin);
	return value < 0 ? value : sysfs_emit(buf, "%d\n", value);
}

static ssize_t fpid_get_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	guard(mutex)(&fp_lock);
	return sysfs_emit(buf, "%d\n", sensor && sensor->fpc);
}

static ssize_t fp_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count);
static DEVICE_ATTR(irq, 0600, irq_show, fp_store);
static DEVICE_ATTR_RO(fpid_get);
static DEVICE_ATTR(clk_enable, 0200, NULL, fp_store);
static DEVICE_ATTR(wakeup_enable, 0200, NULL, fp_store);
static DEVICE_ATTR(hw_reset, 0200, NULL, fp_store);
static DEVICE_ATTR(fingerdown_wait, 0200, NULL, fp_store);
static DEVICE_ATTR(do_wakeup, 0200, NULL, fp_store);
static DEVICE_ATTR(performance, 0200, NULL, fp_store);

static ssize_t fp_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	struct k16_fp *fp;
	bool on;
	int ret = 0;

	guard(mutex)(&fp_lock);
	fp = sensor;
	if (!fp || dev != (fp->fpc ? &fp->fpc->dev : &fp->spi->dev))
		return -ENODEV;
	if (attr == &dev_attr_hw_reset) {
		if (!sysfs_streq(buf, "reset"))
			return -EINVAL;
		if (fp->clock)
			return -EBUSY;
		ret = fp_power(fp, false);
		if (ret)
			return ret;
		msleep(100);
		ret = fp_power(fp, true);
		if (ret)
			return ret;
		msleep(100);
		ret = gpiod_set_value_cansleep(fp->reset, 0);
		if (ret)
			return ret;
		fsleep(100);
		ret = fp_reset(fp, 5, 5);
	} else if (attr == &dev_attr_irq) {
		pm_relax(&fp->spi->dev);
	} else if (attr == &dev_attr_do_wakeup) {
		fp_key(fp, KEY_WAKEUP);
	} else {
		ret = fp_flag(buf, &on);
		if (ret)
			return ret;
		if (attr == &dev_attr_clk_enable)
			ret = fp_clock(fp, on);
		else if (attr == &dev_attr_wakeup_enable)
			ret = device_set_wakeup_enable(&fp->spi->dev, on);
		else if (attr == &dev_attr_fingerdown_wait)
			atomic_set(&fp->wait_down, on);
		else if (on) {
			pm_wakeup_event(&fp->spi->dev, 1500);
			if (READ_ONCE(fp->blank))
				fp_key(fp, KEY_WAKEUP);
		} else {
			pm_relax(&fp->spi->dev);
		}
	}
	return ret ? ret : count;
}

static struct attribute *fpc_attrs[] = {
	&dev_attr_irq.attr, &dev_attr_fpid_get.attr, &dev_attr_clk_enable.attr,
	&dev_attr_wakeup_enable.attr, &dev_attr_hw_reset.attr, &dev_attr_fingerdown_wait.attr,
	&dev_attr_do_wakeup.attr, NULL,
};
static const struct attribute_group fpc_group = { .attrs = fpc_attrs };

static ssize_t debug_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct k16_fp *fp = dev_get_drvdata(dev);

	return sysfs_emit(buf, "vendor id 0x%x\n", READ_ONCE(fp->vendor));
}
static DEVICE_ATTR_RO(debug);
static struct attribute *gf_attrs[] = { &dev_attr_performance.attr, NULL };
static struct attribute *gf_id_attrs[] = { &dev_attr_debug.attr, NULL };
static const struct attribute_group gf_group = { .name = "authen_fd", .attrs = gf_attrs };
static const struct attribute_group gf_id_group = { .name = "debug", .attrs = gf_id_attrs };

static void gf_irq_enable(struct k16_fp *fp, bool on)
{
	if (fp->irq_on == on)
		return;
	if (on)
		enable_irq(fp->spi->irq);
	else
		disable_irq(fp->spi->irq);
	fp->irq_on = on;
}

static void gf_exit(struct k16_fp *fp)
{
	WRITE_ONCE(fp->started, false);
	gf_irq_enable(fp, false);
	fp_clock(fp, false);
	fp->peer = NULL;
	WRITE_ONCE(fp->portid, 0);
}

static int gf_open(struct inode *inode, struct file *file)
{
	guard(mutex)(&fp_lock);
	if (!sensor || file->private_data != &sensor->goodix)
		return -ENODEV;
	/* Xiaomi's mfp-daemon runs as AID_SYSTEM. The stock init script
	 * changes the node to 0666; keep control with the HAL process.
	 */
	if (!uid_eq(current_euid(), KUIDT_INIT(1000)) && !uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EACCES;
	if (sensor->owner)
		return -EBUSY;
	sensor->owner = file;
	sensor->tgid = get_pid(task_tgid(current));
	return 0;
}

static int gf_release(struct inode *inode, struct file *file)
{
	guard(mutex)(&fp_lock);
	if (sensor && sensor->owner == file) {
		gf_exit(sensor);
		put_pid(sensor->tgid);
		sensor->tgid = NULL;
		sensor->owner = NULL;
	}
	return 0;
}

static const u16 gf_nav[] = {
	[3] = KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_VOLUMEDOWN, KEY_CHAT,
	KEY_SEARCH, KEY_VOLUMEUP,
};

static long gf_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *ptr = (void __user *)arg;
	struct gf_chip_info info;
	struct k16_fp *fp;
	u32 nav;
	int ret;

	guard(mutex)(&fp_lock);
	fp = sensor;
	if (!fp || fp->owner != file || fp->tgid != task_tgid(current))
		return -ENODEV;
	switch (cmd) {
	case GF_INIT:
		if (put_user(GF_NETLINK_ROUTE, (u8 __user *)ptr))
			return -EFAULT;
		WRITE_ONCE(fp->started, true);
		return 0;
	case GF_EXIT:
	case GF_REMOVE:
		gf_exit(fp);
		return 0;
	case GF_RESET:
		return fp->powered ? fp_reset(fp, 5, 60) : -EHOSTDOWN;
	case GF_ENABLE_IRQ:
	case GF_DISABLE_IRQ:
		if (cmd == GF_ENABLE_IRQ && (!fp->started || !fp->powered))
			return -EHOSTDOWN;
		gf_irq_enable(fp, cmd == GF_ENABLE_IRQ);
		return 0;
	case GF_ENABLE_SPI_CLK:
	case GF_DISABLE_SPI_CLK:
	case GF_ENTER_SLEEP_MODE:
		return fp_clock(fp, cmd == GF_ENABLE_SPI_CLK);
	case GF_DISABLE_POWER:
		gf_irq_enable(fp, false);
		fp_clock(fp, false);
		return fp_power(fp, false);
	case GF_ENABLE_POWER:
		if (fp->powered)
			return 0;
		ret = fp_power(fp, true);
		return ret ?: fp_reset(fp, 15, 1);
	case GF_CHIP_INFO:
		if (copy_from_user(&info, ptr, sizeof(info)))
			return -EFAULT;
		WRITE_ONCE(fp->vendor, info.vendor_id);
		return 0;
	case GF_GET_FW_INFO:
		/* GF5216 uses the TEE, not Rely's REE Oswego updater. */
		return put_user(0, (u8 __user *)ptr);
	case GF_NAV_EVENT:
		if (get_user(nav, (u32 __user *)ptr))
			return -EFAULT;
		if (!nav || nav >= ARRAY_SIZE(gf_nav))
			return -EINVAL;
		if (nav == 1)
			pm_relax(&fp->spi->dev);
		else if (nav == 2)
			pm_wakeup_event(&fp->spi->dev, 1500);
		else
			fp_key(fp, gf_nav[nav]);
		return 0;
	default:
		/* Neither raw SPI nor a userspace-selected TA is permitted. */
		return -ENOTTY;
	}
}

static const struct file_operations gf_ops = {
	.owner = THIS_MODULE,
	.open = gf_open,
	.release = gf_release,
	.unlocked_ioctl = gf_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static void fp_display_release(void *priv)
{
	mtk_disp_notifier_unregister(priv);
}

static void fp_netlink_release(void *priv)
{
	netlink_kernel_release(priv);
}

static void fp_platform_release(void *priv)
{
	put_device(priv);
}

static int fp_setup_interface(struct k16_fp *fp, bool fpc)
{
	struct device *dev = &fp->spi->dev;
	struct netlink_kernel_cfg cfg = { .input = gf_register_peer, .release = gf_release_peer };
	int ret;

	if (fpc) {
		struct device_node *np = of_find_node_by_path("/fingerprint");

		if (of_device_is_available(np) && of_device_is_compatible(np, "mediatek,fpc1022_irq"))
			fp->fpc = of_find_device_by_node(np);
		of_node_put(np);
		if (!fp->fpc)
			return -EPROBE_DEFER;
		return devm_add_action_or_reset(dev, fp_platform_release, &fp->fpc->dev);
	}
	fp->nl = netlink_kernel_create(&init_net, GF_NETLINK_ROUTE, &cfg);
	if (!fp->nl)
		return -EADDRINUSE;
	ret = devm_add_action_or_reset(dev, fp_netlink_release, fp->nl);
	if (ret)
		return ret;
	fp->goodix.minor = MISC_DYNAMIC_MINOR;
	fp->goodix.fops = &gf_ops;
	fp->goodix.parent = dev;
	fp->goodix.name = "goodix_fp";
	ret = devm_device_add_group(dev, &gf_id_group);
	if (ret)
		return ret;
	return devm_device_add_group(dev, &gf_group);
}

static int fp_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct TEEC_UUID *ta;
	struct k16_fp *fp;
	int ret;

	if (!pissarro_utos_enabled() || spi->controller->bus_num != 5 ||
	    spi_get_chipselect(spi, 0) || spi->irq <= 0 || !dev->of_node)
		return -ENODEV;
	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->spi = spi;
	spi_set_drvdata(spi, fp);
	fp->vdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(fp->vdd))
		return dev_err_probe(dev, PTR_ERR(fp->vdd), "VFP\n");
	fp->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fp->reset))
		return dev_err_probe(dev, PTR_ERR(fp->reset), "reset pin\n");
	fp->irq_pin = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(fp->irq_pin))
		return PTR_ERR(fp->irq_pin);
	if (gpiod_to_irq(fp->irq_pin) != spi->irq)
		return -EINVAL;
	ret = regulator_set_voltage(fp->vdd, 3000000, 3000000);
	if (ret)
		return ret;
	ret = fp_power(fp, true);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, fp_stop, fp);
	if (ret)
		return ret;
	ret = fp_identify(fp, &ta);
	if (ret)
		return dev_err_probe(dev, ret, "sensor identification failed\n");
	ret = fp_setup_interface(fp, ta == &fpc_ta);
	if (ret)
		return ret;
	fp->input = devm_input_allocate_device(dev);
	if (!fp->input)
		return -ENOMEM;
	fp->input->name = fp->fpc ? "fpc_irq@fingerprint" : "uinput-goodix";
	fp->input->id.bustype = BUS_SPI;
	input_set_capability(fp->input, EV_KEY, KEY_WAKEUP);
	if (!fp->fpc)
		for (int i = 3; i < ARRAY_SIZE(gf_nav); i++)
			input_set_capability(fp->input, EV_KEY, gf_nav[i]);
	ret = input_register_device(fp->input);
	if (ret)
		return ret;
	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	fp->display.notifier_call = fp_display;
	ret = mtk_disp_notifier_register("k16-fp", &fp->display);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, fp_display_release, &fp->display);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, spi->irq, NULL, fp_irq,
		IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_AUTOEN, "k16-fp", fp);
	if (ret)
		return ret;
	ret = devm_pm_set_wake_irq(dev, spi->irq);
	if (ret)
		return ret;
	ret = fp->fpc ? sysfs_create_group(&fp->fpc->dev.kobj, &fpc_group) :
			misc_register(&fp->goodix);
	if (ret)
		return ret;
	guard(mutex)(&fp_lock);
	sensor = fp;
	WRITE_ONCE(utos_fp_ta, ta);
	if (fp->fpc)
		enable_irq(spi->irq);
	return 0;
}

static void fp_remove(struct spi_device *spi)
{
	struct k16_fp *fp = spi_get_drvdata(spi);

	if (fp->fpc)
		sysfs_remove_group(&fp->fpc->dev.kobj, &fpc_group);
	else
		misc_deregister(&fp->goodix);
	guard(mutex)(&fp_lock);
	WRITE_ONCE(utos_fp_ta, NULL);
	sensor = NULL;
	put_pid(fp->tgid);
}

static const struct of_device_id k16_fp_match[] = {
	{ .compatible = "goodix,goodix-fp" }, {}
};
static struct spi_driver k16_fp_driver = {
	.driver = {
		.name = "goodix-fp",
		.of_match_table = k16_fp_match,
		.suppress_bind_attrs = true,
	},
	.probe = fp_probe,
	.remove = fp_remove,
};
module_spi_driver(k16_fp_driver);
