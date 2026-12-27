// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix GT9896 I2C touchscreen, Yellowstone event protocol.
 *
 * Protocol and power sequencing based on the GPL goodix_gt9896 driver
 * in Rely-xcy/android_kernel_xiaomi_pissarro_rely. The PID and event
 * addresses were confirmed on Pissarro by Ac1d1x/pissarro-kernel.
 * The device runs its own firmware; the host only acknowledges events.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#define GT9896_REG_PID		0x4022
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
	bool powered;
};

/* The header and the contact array each end in a big-endian byte sum. */
static bool gt9896_checksum_valid(const u8 *data, unsigned int size)
{
	u16 sum = 0;
	unsigned int i;

	for (i = 0; i < size; i++)
		sum += data[i];

	return sum == get_unaligned_be16(data + size);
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
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, min(width / 8, 255U));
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

	error = regmap_bulk_read(ts->map, GT9896_REG_EVENT, frame, GT9896_FIRST_READ);
	if (!error) {
		if (!(frame[0] & GT9896_EVENT_MASK))
			return IRQ_HANDLED;

		if (!gt9896_checksum_valid(frame, GT9896_HEADER_SIZE - GT9896_SUM_SIZE))
			error = -EBADMSG;
		else if (frame[0] & GT9896_EVENT_TOUCH)
			error = gt9896_report(ts, frame);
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

static int gt9896_power_on(struct gt9896 *ts)
{
	u8 pid[4];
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
	error = gpiod_set_value_cansleep(ts->reset, 0);
	if (error)
		goto power_off;
	msleep(100);

	error = regmap_bulk_read(ts->map, GT9896_REG_PID, pid, sizeof(pid));
	if (error)
		goto power_off;
	if (memcmp(pid, "9896", sizeof(pid))) {
		error = -ENODEV;
		goto power_off;
	}

	return 0;

power_off:
	gt9896_power_off(ts);
	return error;
}

static int gt9896_suspend(struct device *dev)
{
	struct gt9896 *ts = dev_get_drvdata(dev);

	/* A failed resume already left the IRQ disabled and supplies off. */
	if (!ts->powered)
		return 0;

	disable_irq(ts->client->irq);
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	gt9896_power_off(ts);
	return 0;
}

static int gt9896_resume(struct device *dev)
{
	struct gt9896 *ts = dev_get_drvdata(dev);
	int error;

	error = gt9896_power_on(ts);
	if (error)
		return error;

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

	ts = devm_kzalloc_obj(dev, *ts);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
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
	input->id.bustype = BUS_I2C;
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 65535, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 65535, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);
	error = input_mt_init_slots(input, GT9896_MAX_CONTACTS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	error = input_register_device(input);
	if (error)
		return error;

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
