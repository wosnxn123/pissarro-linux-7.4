// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix GT9896 I2C touchscreen, Yellowstone event protocol.
 *
 * Protocol and power sequencing based on the GPL goodix_gt9896 driver
 * in Rely-xcy/android_kernel_xiaomi_pissarro_rely. The PID and event
 * addresses were confirmed on Pissarro by Ac1d1x/pissarro-kernel.
 * Use the installed firmware; no firmware update or raw register interface.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/minmax.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#include "goodix_gt9896_protocol.h"

#define GT9896_REG_PID		0x4022
#define GT9896_REG_PANEL	0x4114
#define GT9896_REG_COMMAND	0x4160
#define GT9896_REG_EVENT	0x4180
#define GT9896_EVENT_MASK	GENMASK(7, 4)
#define GT9896_EVENT_TOUCH	BIT(7)
#define GT9896_MAX_CONTACTS	10
#define GT9896_HEADER_SIZE	8
#define GT9896_CONTACT_SIZE	8
#define GT9896_SUM_SIZE		2
#define GT9896_FIRST_READ	(GT9896_HEADER_SIZE + GT9896_CONTACT_SIZE + GT9896_SUM_SIZE)

struct gt9896 {
	struct i2c_client *client;
	struct regmap *map;
	struct regulator *avdd;
	struct regulator *vddio;
	struct gpio_desc *reset;
	struct input_dev *input;
	struct touchscreen_properties props;
	struct mutex lock;
	struct kref refs;
	struct miscdevice misc;
	struct device *touch_dev;
	struct gt9896_settings settings;
	u8 presets[3][4];
	u8 panel[3];
	bool panel_valid;
	bool palm_enabled;
	bool palm;
	bool game_configured;
	bool powered;
	bool suspended;
	bool gone;
};

static int gt9896_apply_game(struct gt9896 *ts, const struct gt9896_settings *settings)
{
	u8 cmd[5];

	gt9896_game_command(settings, cmd);
	return regmap_bulk_write(ts->map, GT9896_REG_COMMAND, cmd, sizeof(cmd));
}

/* misc_open serializes open against deregistration. An already-open HAL
 * descriptor may outlive the I2C client but may not access it after detach.
 */
static void gt9896_free(struct kref *ref)
{
	kfree(container_of(ref, struct gt9896, refs));
}

static void gt9896_put(void *data)
{
	struct gt9896 *ts = data;

	kref_put(&ts->refs, gt9896_free);
}

static int gt9896_open(struct inode *inode, struct file *file)
{
	struct gt9896 *ts = container_of(file->private_data, struct gt9896, misc);

	kref_get(&ts->refs);
	file->private_data = ts;
	return nonseekable_open(inode, file);
}

static int gt9896_close(struct inode *inode, struct file *file)
{
	gt9896_put(file->private_data);
	return 0;
}

static int gt9896_request(struct gt9896 *ts, unsigned int op, int msg[4])
{
	int mode = msg[1], ret;
	struct gt9896_settings next;
	struct device *dev;

	guard(mutex)(&ts->lock);
	if (ts->gone)
		return -ENODEV;
	dev = &ts->client->dev;
	next = ts->settings;
	next.double_tap = device_may_wakeup(dev);
	ret = gt9896_mode_request(&next, ts->presets, op, msg);
	if (ret || (op != GT_SET && op != GT_RESET))
		return ret;
	if (ts->suspended)
		return -EBUSY;
	if (mode == GT_DOUBLE_TAP) {
		if (next.double_tap != device_may_wakeup(dev))
			return device_set_wakeup_enable(dev, next.double_tap);
		return 0;
	}
	ret = gt9896_apply_game(ts, &next);
	if (!ret) {
		ts->settings = next;
		ts->game_configured = true;
	}
	return ret;
}

static long gt9896_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	unsigned int op = _IOC_NR(cmd);
	int msg[4] = {}, ret;

	/* Rely's 256-int buffer is in/out. Only the first two or three words
	 * are consumed; leave everything after the actual reply untouched.
	 */
	if (op > GT_RESET)
		return -ENOTTY;
	if (copy_from_user(msg, user, (op == GT_SET ? 3 : 2) * sizeof(int)))
		return -EFAULT;
	ret = gt9896_request(file->private_data, op, msg);
	if (ret)
		return ret;
	return copy_to_user(user, msg, op == GT_GET_ALL ? sizeof(msg) : sizeof(int)) ? -EFAULT : 0;
}

static const struct file_operations gt9896_fops = {
	.owner = THIS_MODULE,
	.open = gt9896_open,
	.release = gt9896_close,
	.unlocked_ioctl = gt9896_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static const struct class gt9896_class = { .name = "touch" };

static ssize_t panel_id_show(struct device *dev, struct device_attribute *attr, char *buf);
static DEVICE_ATTR(panel_vendor, 0444, panel_id_show, NULL);
static DEVICE_ATTR(panel_display, 0444, panel_id_show, NULL);
static DEVICE_ATTR(panel_color, 0444, panel_id_show, NULL);

static ssize_t panel_id_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gt9896 *ts = dev_get_drvdata(dev);
	int index = attr == &dev_attr_panel_vendor ? 0 : attr == &dev_attr_panel_display ? 1 : 2;

	if (!ts->panel_valid)
		return -ENODATA;
	return sysfs_emit(buf, "%c", ts->panel[index]);
}

static ssize_t touch_vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	/* Xiaomi's Goodix vendor code, not the panel manufacturer's ID. */
	return sysfs_emit(buf, "2");
}
static DEVICE_ATTR_RO(touch_vendor);

static ssize_t suspend_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gt9896 *ts = dev_get_drvdata(dev);

	guard(mutex)(&ts->lock);
	return sysfs_emit(buf, "%u\n", ts->suspended);
}
static DEVICE_ATTR_RO(suspend_state);

static void gt9896_palm(struct gt9896 *ts, bool present)
{
	if (ts->palm != present) {
		ts->palm = present;
		sysfs_notify(&ts->touch_dev->kobj, NULL, "palm_sensor");
	}
}

static ssize_t palm_sensor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct gt9896 *ts = dev_get_drvdata(dev);

	guard(mutex)(&ts->lock);
	return sysfs_emit(buf, "%u\n", ts->palm);
}

static ssize_t palm_sensor_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct gt9896 *ts = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;
	guard(mutex)(&ts->lock);
	ts->palm_enabled = enable;
	if (!enable)
		gt9896_palm(ts, false);
	return count;
}
static DEVICE_ATTR_RW(palm_sensor);

static struct attribute *gt9896_attrs[] = {
	&dev_attr_panel_vendor.attr, &dev_attr_panel_display.attr, &dev_attr_panel_color.attr,
	&dev_attr_touch_vendor.attr, &dev_attr_palm_sensor.attr, &dev_attr_suspend_state.attr, NULL,
};
ATTRIBUTE_GROUPS(gt9896);

static void gt9896_unregister(void *data)
{
	struct gt9896 *ts = data;

	misc_deregister(&ts->misc);
	mutex_lock(&ts->lock);
	ts->gone = true;
	mutex_unlock(&ts->lock);
	device_unregister(ts->touch_dev);
	class_unregister(&gt9896_class);
}

static int gt9896_register(struct gt9896 *ts)
{
	struct device *dev = &ts->client->dev;
	int ret;

	/* Read only the three bytes consumed by Xiaomi init.panel_info.sh. */
	ret = regmap_bulk_read(ts->map, GT9896_REG_PANEL, ts->panel, sizeof(ts->panel));
	ts->panel_valid = !ret && memchr_inv(ts->panel, 0xff, sizeof(ts->panel)) &&
			  memchr_inv(ts->panel, 0, sizeof(ts->panel));
	if (!ts->panel_valid)
		dev_warn(dev, "panel ID unavailable\n");
	ret = class_register(&gt9896_class);
	if (ret)
		return ret;
	ts->touch_dev = device_create_with_groups(&gt9896_class, NULL, 0, ts,
						 gt9896_groups, "touch_dev");
	if (IS_ERR(ts->touch_dev)) {
		class_unregister(&gt9896_class);
		return PTR_ERR(ts->touch_dev);
	}
	ts->misc.minor = MISC_DYNAMIC_MINOR;
	ts->misc.name = "xiaomi-touch";
	ts->misc.fops = &gt9896_fops;
	ret = misc_register(&ts->misc);
	if (ret) {
		device_unregister(ts->touch_dev);
		class_unregister(&gt9896_class);
		return ret;
	}
	return devm_add_action_or_reset(dev, gt9896_unregister, ts);
}

static int gt9896_report(struct gt9896 *ts, u8 *frame)
{
	unsigned int count = frame[2] & 0x0f;
	const u8 *contacts = frame + GT9896_HEADER_SIZE;
	unsigned int seen = 0;
	unsigned int i;
	int error;

	if (count > GT9896_MAX_CONTACTS)
		return -EBADMSG;

	/* The first transfer includes a complete single-contact frame. */
	if (count > 1) {
		error = regmap_bulk_read(ts->map, GT9896_REG_EVENT + GT9896_FIRST_READ,
					 frame + GT9896_FIRST_READ,
					 (count - 1) * GT9896_CONTACT_SIZE);
		if (error)
			return error;
	}

	if (count && !gt9896_checksum_valid(contacts, count * GT9896_CONTACT_SIZE))
		return -EBADMSG;

	/* Validate the entire frame before changing any input slot. */
	for (i = 0; i < count; i++) {
		const u8 *p = contacts + i * GT9896_CONTACT_SIZE;
		unsigned int id = p[0] >> 4;

		if (id >= GT9896_MAX_CONTACTS || (seen & BIT(id)))
			return -EBADMSG;
		seen |= BIT(id);
	}

	for (i = 0; i < count; i++) {
		const u8 *p = contacts + i * GT9896_CONTACT_SIZE;
		unsigned int x = get_unaligned_be16(p + 2);
		unsigned int y = get_unaligned_be16(p + 4);
		unsigned int width = get_unaligned_be16(p + 6);

		/* Keep the stock subpixel axes; width is in eighths of a pixel. */
		input_mt_slot(ts->input, p[0] >> 4);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->props, min(x, ts->props.max_x),
				       min(y, ts->props.max_y), true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, min(width / 8, 256U));
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return 0;
}

static irqreturn_t gt9896_irq(int irq, void *data)
{
	struct gt9896 *ts = data;
	struct device *dev = &ts->client->dev;
	u8 frame[GT9896_HEADER_SIZE + GT9896_MAX_CONTACTS * GT9896_CONTACT_SIZE +
		 GT9896_SUM_SIZE];
	int error;

	guard(mutex)(&ts->lock);
	if (ts->suspended) {
		/* The adapter may still be asleep. Read the latched event before reset. */
		pm_wakeup_event(dev, 500);
		return IRQ_HANDLED;
	}
	error = regmap_bulk_read(ts->map, GT9896_REG_EVENT, frame, GT9896_FIRST_READ);
	if (!error) {
		if (!(frame[0] & GT9896_EVENT_MASK))
			return IRQ_HANDLED;

		if (!gt9896_checksum_valid(frame, GT9896_HEADER_SIZE - GT9896_SUM_SIZE))
			error = -EBADMSG;
		else if (frame[0] & GT9896_EVENT_TOUCH) {
			error = gt9896_report(ts, frame);
			if (!error && ts->palm_enabled)
				gt9896_palm(ts, frame[2] & BIT(4));
		}
	}
	if (error)
		dev_err_ratelimited(dev, "touch frame error: %d\n", error);

	/* INT stays asserted until ACK, including for gesture/request events. */
	error = regmap_write(ts->map, GT9896_REG_EVENT, 0);
	if (error)
		dev_err_ratelimited(dev, "event ACK failed: %d\n", error);

	return IRQ_HANDLED;
}

static void gt9896_power_off(void *data)
{
	struct gt9896 *ts = data;

	if (!ts->powered)
		return;

	gpiod_set_value_cansleep(ts->reset, 1);
	regulator_disable(ts->vddio);
	regulator_disable(ts->avdd);
	ts->powered = false;
}

static int gt9896_start(struct gt9896 *ts)
{
	u8 pid[4];
	int error;

	error = gpiod_set_value_cansleep(ts->reset, 0);
	if (error)
		return error;
	msleep(100);
	error = regmap_bulk_read(ts->map, GT9896_REG_PID, pid, sizeof(pid));
	if (error)
		return error;
	if (memcmp(pid, "9896", sizeof(pid)))
		return -ENODEV;
	if (ts->game_configured) {
		error = gt9896_apply_game(ts, &ts->settings);
		if (error)
			dev_warn(&ts->client->dev, "cannot restore game profile: %d\n", error);
	}
	return 0;
}

static int gt9896_power_on(struct gt9896 *ts)
{
	int error;

	/* Reset is active low. Bring up analog power before enabling I/O. */
	error = regulator_enable(ts->avdd);
	if (error)
		return error;

	usleep_range(100, 200);
	error = regulator_enable(ts->vddio);
	if (error) {
		regulator_disable(ts->avdd);
		return error;
	}
	ts->powered = true;

	usleep_range(2000, 3000);
	error = gt9896_start(ts);
	if (error)
		gt9896_power_off(ts);
	return error;
}

static int gt9896_suspend(struct device *dev)
{
	/* Yellowstone command 08, disable all gestures except bit 1, sum. */
	static const u8 gesture[] = { 0x08, 0x05, 0x00, 0x00, 0x0d };
	struct gt9896 *ts = dev_get_drvdata(dev);
	int error = 0;

	if (!ts->powered)
		return 0;
	disable_irq(ts->client->irq);
	guard(mutex)(&ts->lock);
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	gt9896_palm(ts, false);
	if (device_may_wakeup(dev)) {
		error = regmap_bulk_write(ts->map, GT9896_REG_COMMAND, gesture, sizeof(gesture));
		enable_irq(ts->client->irq);
		if (error)
			return error;
	} else {
		gt9896_power_off(ts);
	}
	ts->suspended = true;
	sysfs_notify(&ts->touch_dev->kobj, NULL, "suspend_state");
	return 0;
}

static int gt9896_resume(struct device *dev)
{
	struct gt9896 *ts = dev_get_drvdata(dev);
	u8 header[GT9896_HEADER_SIZE];
	int error;

	if (ts->powered)
		disable_irq(ts->client->irq);
	guard(mutex)(&ts->lock);
	if (ts->powered) {
		error = regmap_bulk_read(ts->map, GT9896_REG_EVENT, header, sizeof(header));
		if (error)
			dev_warn(dev, "cannot read wake gesture: %d\n", error);
		else if (gt9896_double_tap(header)) {
			input_report_key(ts->input, KEY_WAKEUP, 1);
			input_sync(ts->input);
			input_report_key(ts->input, KEY_WAKEUP, 0);
			input_sync(ts->input);
		}
		/* As in Rely, reset the controller to leave gesture mode. */
		error = gpiod_set_value_cansleep(ts->reset, 1);
		if (!error) {
			usleep_range(2000, 3000);
			error = gt9896_start(ts);
		}
		if (error)
			gt9896_power_off(ts);
	} else {
		error = gt9896_power_on(ts);
	}
	if (error)
		return error;
	ts->suspended = false;
	sysfs_notify(&ts->touch_dev->kobj, NULL, "suspend_state");
	enable_irq(ts->client->irq);
	irq_wake_thread(ts->client->irq, ts);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(gt9896_pm_ops, gt9896_suspend, gt9896_resume);

static const struct regmap_config gt9896_regmap_config = {
	.reg_bits = 16,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
	.val_bits = 8,
};

static int gt9896_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct gt9896 *ts;
	int error;

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing interrupt\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	ts = kzalloc_obj(*ts);
	if (!ts)
		return -ENOMEM;
	kref_init(&ts->refs);
	mutex_init(&ts->lock);
	error = devm_add_action_or_reset(dev, gt9896_put, ts);
	if (error)
		return error;
	ts->client = client;
	ts->settings = gt9896_defaults;
	error = device_property_read_u8_array(dev, "xiaomi,game-presets", (u8 *)ts->presets,
					      sizeof(ts->presets));
	if (error)
		return dev_err_probe(dev, error, "missing K16 touch presets\n");
	for (int i = 0; i < ARRAY_SIZE(ts->presets); i++)
		for (int j = 0; j < ARRAY_SIZE(ts->presets[i]); j++)
			if (ts->presets[i][j] > 4)
				return -EINVAL;
	/* I2C core owns the wake IRQ. Double-tap is opt-in through TouchFeature. */
	device_set_wakeup_enable(dev, false);
	i2c_set_clientdata(client, ts);

	ts->map = devm_regmap_init_i2c(client, &gt9896_regmap_config);
	if (IS_ERR(ts->map))
		return dev_err_probe(dev, PTR_ERR(ts->map), "I2C regmap\n");

	/* Require both physical rails, never a substituted dummy supply. */
	ts->avdd = devm_regulator_get_optional(dev, "avdd");
	if (IS_ERR(ts->avdd))
		return dev_err_probe(dev, PTR_ERR(ts->avdd), "AVDD supply\n");
	ts->vddio = devm_regulator_get_optional(dev, "vddio");
	if (IS_ERR(ts->vddio))
		return dev_err_probe(dev, PTR_ERR(ts->vddio), "VDDIO supply\n");
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");

	error = gt9896_power_on(ts);
	if (error)
		return dev_err_probe(dev, error, "GT9896 power-up or identification failed\n");
	error = devm_add_action_or_reset(dev, gt9896_power_off, ts);
	if (error)
		return error;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->input = input;
	input->name = "goodix_ts";
	input->phys = "goodix_ts/input0";
	input->id.bustype = BUS_I2C;
	input->id.vendor = 0xbeef;
	input->id.product = 0xdead;
	input->id.version = 10427;
	input_set_capability(input, EV_KEY, KEY_WAKEUP);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 65535, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 65535, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 256, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);
	error = input_mt_init_slots(input, GT9896_MAX_CONTACTS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	error = input_register_device(input);
	if (error)
		return error;

	error = gt9896_register(ts);
	if (error)
		return dev_err_probe(dev, error, "Xiaomi TouchFeature\n");
	error = devm_request_threaded_irq(dev, client->irq, NULL, gt9896_irq,
					  IRQF_ONESHOT, dev_name(dev), ts);
	if (error)
		return dev_err_probe(dev, error, "requesting touch IRQ\n");

	/* A boot event may already have driven INT low before the falling edge was armed. */
	irq_wake_thread(client->irq, ts);
	return 0;
}

static const struct of_device_id gt9896_of_match[] = {
	{ .compatible = "goodix,gt9896" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9896_of_match);

static struct i2c_driver gt9896_driver = {
	.driver = {
		.name = "goodix-gt9896",
		.of_match_table = gt9896_of_match,
		.pm = pm_sleep_ptr(&gt9896_pm_ops),
	},
	.probe = gt9896_probe,
};
module_i2c_driver(gt9896_driver);

MODULE_DESCRIPTION("Goodix GT9896 Yellowstone I2C touchscreen");
MODULE_LICENSE("GPL");
