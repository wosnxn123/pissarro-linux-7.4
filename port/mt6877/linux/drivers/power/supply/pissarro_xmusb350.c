// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro USB peripheral detection. The MT6360 reports VBUS on I2C5;
 * the actual D+/D- detector is the XMUSB350 or I350 on I2C9. Never send
 * APSD, HVDCP, OVP, OTG or ISP commands from this monitor.
 */
#include <linux/devm-helpers.h>
#include <linux/extcon-provider.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/power_supply.h>

#include "pissarro_bc12.h"

#define XMUSB350_TYPE_ERROR 0x11
#define XMUSB350_VID        0x13

struct pissarro_usb {
	struct i2c_client *client;
	struct power_supply *vbus;
	struct extcon_dev *cable;
	struct power_supply *ac, *usb, *detector;
	struct notifier_block power_nb;
	struct delayed_work sample;
	const char *model;
	enum pissarro_source source;
	unsigned int rechecks;
};

static int xm_vbus(struct pissarro_usb *xm)
{
	union power_supply_propval val;
	int ret = power_supply_get_property(xm->vbus, POWER_SUPPLY_PROP_ONLINE, &val);

	return ret ? ret : val.intval;
}

static int xm_get(struct power_supply *psy, enum power_supply_property prop,
		  union power_supply_propval *val)
{
	struct pissarro_usb *xm = power_supply_get_drvdata(psy);
	enum pissarro_source source = READ_ONCE(xm->source);
	int present;

	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		val->strval = READ_ONCE(xm->model);
		return val->strval ? 0 : -ENODATA;
	}
	present = xm_vbus(xm);
	if (present < 0)
		return present;
	if (!present)
		source = PISSARRO_NONE;
	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = present;
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		if (psy->desc->type == POWER_SUPPLY_TYPE_MAINS)
			val->intval = source == PISSARRO_DCP || source == PISSARRO_FLOAT ||
				      source == PISSARRO_PD;
		else if (psy->desc->type == POWER_SUPPLY_TYPE_USB)
			val->intval = pissarro_data_cable(source);
		else
			val->intval = present && READ_ONCE(xm->model);
		return 0;
	case POWER_SUPPLY_PROP_USB_TYPE:
		switch (source) {
		case PISSARRO_SDP:
			val->intval = POWER_SUPPLY_USB_TYPE_SDP;
			break;
		case PISSARRO_CDP:
			val->intval = POWER_SUPPLY_USB_TYPE_CDP;
			break;
		case PISSARRO_DCP:
			val->intval = POWER_SUPPLY_USB_TYPE_DCP;
			break;
		case PISSARRO_PD:
		case PISSARRO_PD_DATA:
			val->intval = POWER_SUPPLY_USB_TYPE_PD;
			break;
		default:
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		}
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property ac_props[] = { POWER_SUPPLY_PROP_ONLINE };
static const enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_USB_TYPE,
};
static const enum power_supply_property detector_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME, POWER_SUPPLY_PROP_ONLINE,
};
static const struct power_supply_desc ac_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = ac_props,
	.num_properties = ARRAY_SIZE(ac_props),
	.get_property = xm_get,
};
static const struct power_supply_desc usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = usb_props,
	.num_properties = ARRAY_SIZE(usb_props),
	.get_property = xm_get,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) | BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) | BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD),
};
static const struct power_supply_desc detector_desc = {
	.name = "xmusb350",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.properties = detector_props,
	.num_properties = ARRAY_SIZE(detector_props),
	.get_property = xm_get,
};

static void xm_sample(struct pissarro_usb *xm)
{
	const char *model = NULL;
	enum pissarro_source source;
	u8 id[4], data[2];
	int before, after, n = 0;

	before = xm_vbus(xm);
	after = before;
	if (before == 1) {
		n = i2c_smbus_read_i2c_block_data(xm->client, XMUSB350_VID, sizeof(id), id);
		model = pissarro_detector(id, n);
		if (model)
			n = i2c_smbus_read_i2c_block_data(xm->client, XMUSB350_TYPE_ERROR,
							 sizeof(data), data);
		after = xm_vbus(xm);
		if (after != 1)
			model = NULL;
	}
	source = pissarro_source_type(before, after, data, model ? n : 0);
	if (source != xm->source || model != xm->model) {
		WRITE_ONCE(xm->model, model);
		WRITE_ONCE(xm->source, source);
		if (extcon_get_state(xm->cable, EXTCON_USB) != pissarro_data_cable(source))
			extcon_set_state_sync(xm->cable, EXTCON_USB, pissarro_data_cable(source));
		power_supply_changed(xm->ac);
		power_supply_changed(xm->usb);
		power_supply_changed(xm->detector);
	}
	/* A VBUS edge can precede the detector result. Use the vendor settling
	 * windows, but only observe the part. A cable IRQ takes precedence.
	 */
	if (source == PISSARRO_UNCLASSIFIED || source == PISSARRO_FLOAT) {
		if (xm->rechecks < 10)
			queue_delayed_work(system_freezable_wq, &xm->sample,
					   msecs_to_jiffies(xm->rechecks++ ? 3500 : 2000));
	} else {
		xm->rechecks = 0;
	}
}

static void xm_work(struct work_struct *work)
{
	struct pissarro_usb *xm = container_of(to_delayed_work(work), struct pissarro_usb, sample);

	xm_sample(xm);
}

static int xm_power_event(struct notifier_block *nb, unsigned long event, void *psy)
{
	struct pissarro_usb *xm = container_of(nb, struct pissarro_usb, power_nb);

	if (event != PSY_EVENT_PROP_CHANGED || psy != xm->vbus)
		return NOTIFY_DONE;
	mod_delayed_work(system_freezable_wq, &xm->sample, 0);
	return NOTIFY_OK;
}

static void xm_unregister(void *data)
{
	power_supply_unreg_notifier(data);
}

static irqreturn_t xm_irq(int irq, void *data)
{
	struct pissarro_usb *xm = data;

	mod_delayed_work(system_freezable_wq, &xm->sample, 0);
	return IRQ_HANDLED;
}

static int xm_resume(struct device *dev)
{
	/* The supply and I2C adapter resume before this extcon provider, the
	 * controller afterwards. The freezable queue is still frozen here.
	 */
	xm_sample(dev_get_drvdata(dev));
	return 0;
}
static DEFINE_SIMPLE_DEV_PM_OPS(xm_pm, NULL, xm_resume);

static int xm_probe(struct i2c_client *client)
{
	static const unsigned int cables[] = { EXTCON_USB, EXTCON_NONE };
	struct device *dev = &client->dev;
	struct power_supply_config cfg = {};
	struct pissarro_usb *xm;
	int ret;

	if (!of_machine_is_compatible("xiaomi,pissarro") || client->addr != 0x35 ||
	    client->irq <= 0 || !i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_READ_I2C_BLOCK))
		return -ENODEV;
	xm = devm_kzalloc_obj(dev, *xm);
	if (!xm)
		return -ENOMEM;
	i2c_set_clientdata(client, xm);
	xm->client = client;
	xm->vbus = devm_power_supply_get_by_reference(dev, "power-supplies");
	if (IS_ERR_OR_NULL(xm->vbus))
		return dev_err_probe(dev, xm->vbus ? PTR_ERR(xm->vbus) : -EPROBE_DEFER,
				     "MT6360 VBUS\n");
	if (!device_link_add(dev, xm->vbus->dev.parent, DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;
	xm->cable = devm_extcon_dev_allocate(dev, cables);
	if (IS_ERR(xm->cable))
		return PTR_ERR(xm->cable);
	ret = devm_extcon_dev_register(dev, xm->cable);
	if (ret)
		return ret;
	cfg.drv_data = xm;
	xm->ac = devm_power_supply_register(dev, &ac_desc, &cfg);
	if (IS_ERR(xm->ac))
		return PTR_ERR(xm->ac);
	xm->usb = devm_power_supply_register(dev, &usb_desc, &cfg);
	if (IS_ERR(xm->usb))
		return PTR_ERR(xm->usb);
	cfg.fwnode = dev_fwnode(dev);
	xm->detector = devm_power_supply_register(dev, &detector_desc, &cfg);
	if (IS_ERR(xm->detector))
		return PTR_ERR(xm->detector);
	/* Unhook both event sources before draining the worker on detach. */
	ret = devm_delayed_work_autocancel(dev, &xm->sample, xm_work);
	if (ret)
		return ret;
	xm->power_nb.notifier_call = xm_power_event;
	ret = power_supply_reg_notifier(&xm->power_nb);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, xm_unregister, &xm->power_nb);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, client->irq, NULL, xm_irq, IRQF_ONESHOT,
					"xmusb350", xm);
	if (ret)
		return ret;
	mod_delayed_work(system_freezable_wq, &xm->sample, 0);
	return 0;
}

static const struct of_device_id xm_ids[] = {
	{ .compatible = "xiaomi,pissarro-xmusb350" }, {}
};

static struct i2c_driver xm_driver = {
	.probe = xm_probe,
	.driver = {
		.name = "pissarro-xmusb350",
		.of_match_table = xm_ids,
		.pm = pm_sleep_ptr(&xm_pm),
	},
};
builtin_i2c_driver(xm_driver);
