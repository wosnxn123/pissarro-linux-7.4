/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by mt6360_charger.c. The MT6360 BBC senses VBUS. Xiaomi uses
 * the separate XMUSB350 on I2C9, not the BBC's internal D+/D- detector.
 */
static int pissarro_input_get(struct power_supply *psy, enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct mt6360_chg_info *mci = power_supply_get_drvdata(psy);

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		return mt6360_charger_get_status(mci, val);
	case POWER_SUPPLY_PROP_ONLINE:
		return mt6360_charger_get_online(mci, val);
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pissarro_charger_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_STATUS,
};
static const struct power_supply_desc pissarro_charger = {
	.name = "charger",
	.type = POWER_SUPPLY_TYPE_UNKNOWN,
	.properties = pissarro_charger_props,
	.num_properties = ARRAY_SIZE(pissarro_charger_props),
	.get_property = pissarro_input_get,
};

static irqreturn_t pissarro_input_irq(int irq, void *data)
{
	power_supply_changed(data);
	return IRQ_HANDLED;
}

static int pissarro_monitor_probe(struct platform_device *pdev, struct mt6360_chg_info *mci)
{
	static char *consumers[] = { "battery" };
	static const char * const events[] = {
		"chrdet_ext_evt", "pwr_rdy_evt", "chg_rechgi", "chg_termi",
	};
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {
		.drv_data = mci,
		.fwnode = dev_fwnode(dev),
		.supplied_to = consumers,
		.num_supplicants = ARRAY_SIZE(consumers),
	};
	int i, irq, ret;

	mci->psy = devm_power_supply_register(dev, &pissarro_charger, &cfg);
	if (IS_ERR(mci->psy))
		return PTR_ERR(mci->psy);
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		irq = platform_get_irq_byname(pdev, events[i]);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, pissarro_input_irq,
						IRQF_ONESHOT, events[i], mci->psy);
		if (ret)
			return ret;
	}
	return 0;
}
