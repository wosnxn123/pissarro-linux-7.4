/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by mt6360_charger.c. The board has multiple charge paths.
 * Observe the PMIC only; leave charge limits, BC1.2, VBUS and PD to firmware.
 */
#include <linux/extcon-provider.h>
#include "pissarro_bc12.h"

struct pissarro_inputs {
	struct extcon_dev *cable;
	struct power_supply *charger;
	struct power_supply *ac;
	struct power_supply *usb;
};

static int pissarro_input_get(struct power_supply *psy, enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct mt6360_chg_info *mci = power_supply_get_drvdata(psy);
	enum pissarro_source source;
	unsigned int status = 0;
	bool vbus;
	int ret;

	if (prop == POWER_SUPPLY_PROP_STATUS)
		return mt6360_charger_get_status(mci, val);
	ret = mt6360_get_chrdet_ext_stat(mci, &vbus);
	if (ret)
		return ret;
	if (prop == POWER_SUPPLY_PROP_PRESENT || psy->desc->type == POWER_SUPPLY_TYPE_UNKNOWN) {
		val->intval = vbus;
		return 0;
	}
	if (vbus) {
		ret = regmap_read(mci->regmap, MT6360_PMU_USB_STATUS1, &status);
		if (ret)
			return ret;
	}
	source = pissarro_source_type(vbus, status);
	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		if (psy->desc->type == POWER_SUPPLY_TYPE_MAINS)
			val->intval = source == PISSARRO_DCP || source == PISSARRO_NONSTANDARD;
		else
			val->intval = source == PISSARRO_SDP || source == PISSARRO_CDP;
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
		default:
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		}
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pissarro_charger_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_STATUS,
};
static const enum power_supply_property pissarro_ac_props[] = { POWER_SUPPLY_PROP_ONLINE };
static const enum power_supply_property pissarro_usb_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_USB_TYPE,
};
static const struct power_supply_desc pissarro_charger = {
	.name = "charger",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.properties = pissarro_charger_props,
	.num_properties = ARRAY_SIZE(pissarro_charger_props),
	.get_property = pissarro_input_get,
};
static const struct power_supply_desc pissarro_ac = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = pissarro_ac_props,
	.num_properties = ARRAY_SIZE(pissarro_ac_props),
	.get_property = pissarro_input_get,
};
static const struct power_supply_desc pissarro_usb = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = pissarro_usb_props,
	.num_properties = ARRAY_SIZE(pissarro_usb_props),
	.get_property = pissarro_input_get,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) | BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) | BIT(POWER_SUPPLY_USB_TYPE_DCP),
};

/* Sample both registers again on each edge. No data connection on a read
 * failure, BC1.2 detection in progress, dedicated charger or absent VBUS.
 */
static void pissarro_sync_cable(struct pissarro_inputs *in)
{
	struct mt6360_chg_info *mci = power_supply_get_drvdata(in->usb);
	unsigned int status;
	bool present, data = false;
	int ret;

	guard(mutex)(&mci->chgdet_lock);
	ret = mt6360_get_chrdet_ext_stat(mci, &present);
	if (!ret && present) {
		ret = regmap_read(mci->regmap, MT6360_PMU_USB_STATUS1, &status);
		if (!ret)
			data = pissarro_data_cable(pissarro_source_type(present, status));
	}
	if (ret)
		dev_err_ratelimited(mci->dev, "Cannot read USB cable state: %d\n", ret);
	if (extcon_get_state(in->cable, EXTCON_USB) != data)
		extcon_set_state_sync(in->cable, EXTCON_USB, data);
}

static irqreturn_t pissarro_input_irq(int irq, void *data)
{
	struct pissarro_inputs *in = data;

	pissarro_sync_cable(in);
	power_supply_changed(in->charger);
	power_supply_changed(in->ac);
	power_supply_changed(in->usb);
	return IRQ_HANDLED;
}

static int pissarro_monitor_probe(struct platform_device *pdev, struct mt6360_chg_info *mci)
{
	static char *consumers[] = { "battery" };
	static const unsigned int cables[] = { EXTCON_USB, EXTCON_NONE };
	static const char * const events[] = {
		"chrdet_ext_evt", "attach_i", "pwr_rdy_evt", "chg_rechgi", "chg_termi",
	};
	struct power_supply_config cfg = { .drv_data = mci };
	struct device *dev = &pdev->dev;
	struct pissarro_inputs *in;
	int i, irq, ret;

	in = devm_kzalloc_obj(dev, *in);
	if (!in)
		return -ENOMEM;
	in->ac = devm_power_supply_register(dev, &pissarro_ac, &cfg);
	if (IS_ERR(in->ac))
		return PTR_ERR(in->ac);
	in->usb = devm_power_supply_register(dev, &pissarro_usb, &cfg);
	if (IS_ERR(in->usb))
		return PTR_ERR(in->usb);
	cfg.supplied_to = consumers;
	cfg.num_supplicants = ARRAY_SIZE(consumers);
	in->charger = devm_power_supply_register(dev, &pissarro_charger, &cfg);
	if (IS_ERR(in->charger))
		return PTR_ERR(in->charger);

	in->cable = devm_extcon_dev_allocate(dev, cables);
	if (IS_ERR(in->cable))
		return PTR_ERR(in->cable);
	ret = devm_extcon_dev_register(dev, in->cable);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(events); i++) {
		irq = platform_get_irq_byname(pdev, events[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pissarro_input_irq,
						IRQF_ONESHOT, events[i], in);
		if (ret)
			return ret;
	}
	pissarro_sync_cable(in);
	return 0;
}
