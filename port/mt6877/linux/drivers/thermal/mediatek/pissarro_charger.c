// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro (not Pissarro Pro): the MT6360 BBC and one of the two pump
 * populations on each bus. Do not program pump ADC, protection or charge
 * registers. In particular do not freeze LN8000 ADCs for a sample.
 */
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/swab.h>
#include <linux/thermal.h>

#include "pissarro_charger_cal.h"

#define SC8551_PART_INFO	0x13
#define SC8551_ADC_CTRL		0x14
#define SC8551_IBUS		0x16
#define SC8551_TDIE		0x26
#define LN8000_DEVICE_ID	0x00
#define LN8000_IIN		0x09
#define LN8000_TDIE		0x0f
#define LN8000_ADC_CTRL		0x23
#define LN8000_TIMER_CTRL	0x26

struct pissarro_pump {
	struct power_supply_desc desc;
	struct i2c_client *chip;
	const char *model;
};

static int sc8551_read(struct i2c_client *chip, bool die, int *value)
{
	int cfg, sample;

	/* SMBus word reads put the first byte in the low half. */
	cfg = i2c_smbus_read_word_data(chip, SC8551_ADC_CTRL);
	if (cfg < 0)
		return cfg;
	if (!sc8551_adc_ready(cfg & 0xff, cfg >> 8, die))
		return -ENODATA;
	sample = i2c_smbus_read_word_data(chip, die ? SC8551_TDIE : SC8551_IBUS);
	if (sample < 0)
		return sample;
	if (die)
		return sc8551_die_deci_c(sample & 0xff, sample >> 8, value) ? 0 : -ENODATA;
	/* 1.5625 mA per count, in Linux power_supply microamps. */
	*value = (swab16(sample) & 0xfff) * 3125 / 2;
	return 0;
}

static int ln8000_read(struct i2c_client *chip, bool die, int *value)
{
	int cfg, timer, sample, confirm;

	cfg = i2c_smbus_read_word_data(chip, LN8000_ADC_CTRL);
	if (cfg < 0)
		return cfg;
	timer = i2c_smbus_read_byte_data(chip, LN8000_TIMER_CTRL);
	if (timer < 0)
		return timer;
	if (!ln8000_adc_ready(cfg & 0xff, cfg >> 8, timer, die))
		return -ENODATA;
	sample = i2c_smbus_read_word_data(chip, die ? LN8000_TDIE : LN8000_IIN);
	if (sample < 0)
		return sample;
	/* Keep only a coherent pair without writing PAUSE_ADC_UPDATE. */
	confirm = i2c_smbus_read_word_data(chip, die ? LN8000_TDIE : LN8000_IIN);
	if (confirm < 0)
		return confirm;
	if ((sample ^ confirm) & (die ? 0xffc : 0x3ff))
		return -ENODATA;
	if (die)
		return ln8000_die_deci_c(sample & 0xff, sample >> 8, value) ? 0 : -ENODATA;
	*value = (sample & 0x3ff) * 4890;
	return 0;
}

static int pump_read(struct power_supply *psy, enum power_supply_property prop,
		     union power_supply_propval *value)
{
	struct pissarro_pump *pump = power_supply_get_drvdata(psy);
	bool die = prop == POWER_SUPPLY_PROP_TEMP;

	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		value->strval = pump->model;
		return 0;
	}
	if (!die && prop != POWER_SUPPLY_PROP_CURRENT_NOW)
		return -EINVAL;
	if (pump->chip->addr == 0x66)
		return sc8551_read(pump->chip, die, &value->intval);
	return ln8000_read(pump->chip, die, &value->intval);
}

static int pump_probe(struct i2c_client *client)
{
	static const enum power_supply_property props[] = {
		POWER_SUPPLY_PROP_MODEL_NAME, POWER_SUPPLY_PROP_TEMP,
		POWER_SUPPLY_PROP_CURRENT_NOW,
	};
	struct device *dev = &client->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	struct pissarro_pump *pump;
	struct power_supply *psy;
	bool secondary = device_property_read_bool(dev, "xiaomi,secondary");
	u32 addr;
	int id;

	if (!of_machine_is_compatible("xiaomi,pissarro") || client->addr != 0x66 ||
	    of_property_read_u32_index(dev->of_node, "reg", 1, &addr) || addr != 0x51)
		return -ENODEV;
	pump = devm_kzalloc_obj(dev, *pump);
	if (!pump)
		return -ENOMEM;
	/* The same pair of possible addresses occurs on both buses. Neither
	 * probe order nor the SC8551 standalone strap determines the role.
	 */
	id = i2c_smbus_read_byte_data(client, SC8551_PART_INFO);
	if (id == -ENXIO) {
		pump->chip = devm_i2c_new_dummy_device(dev, client->adapter, addr);
		if (IS_ERR(pump->chip))
			return PTR_ERR(pump->chip);
		id = i2c_smbus_read_byte_data(pump->chip, LN8000_DEVICE_ID);
		if (id != 0x42)
			return id < 0 ? id : -ENODEV;
		pump->model = secondary ? "cp_slave" : "cp_master";
		pump->desc.type = POWER_SUPPLY_TYPE_MAINS;
	} else {
		if (id != 0x51)
			return id < 0 ? id : -ENODEV;
		pump->chip = client;
		pump->model = secondary ? "sc8551_i2c7" : "sc8551_i2c11";
		pump->desc.type = POWER_SUPPLY_TYPE_UNKNOWN;
	}
	pump->desc.name = secondary ? "cp_slave" : "cp_master";
	pump->desc.properties = props;
	pump->desc.num_properties = ARRAY_SIZE(props);
	pump->desc.no_thermal = true;
	pump->desc.get_property = pump_read;
	cfg.drv_data = pump;
	psy = devm_power_supply_register(dev, &pump->desc, &cfg);
	return PTR_ERR_OR_ZERO(psy);
}

static const struct of_device_id pump_ids[] = {
	{ .compatible = "xiaomi,pissarro-pump" }, {}
};

static struct i2c_driver pump_driver = {
	.probe = pump_probe,
	.driver = {
		.name = "pissarro-pump",
		.of_match_table = pump_ids,
	},
};
builtin_i2c_driver(pump_driver);

struct charger_sensors {
	struct iio_channel *junction;
	struct power_supply *pump[2];
};

static int charger_sample(struct charger_sensors *s)
{
	union power_supply_propval t[2];
	int i, raw, temp;

	/* An off or inaccessible pump is not a 30 C measurement. The thermal
	 * core skips invalid samples and keeps the regular polling interval.
	 */
	for (i = 0; i < ARRAY_SIZE(s->pump); i++)
		if (power_supply_get_property(s->pump[i], POWER_SUPPLY_PROP_TEMP, &t[i]))
			return THERMAL_TEMP_INVALID;
	if (iio_read_channel_raw(s->junction, &raw) < 0 ||
	    !pissarro_charge_temp(raw, t[0].intval, t[1].intval, &temp))
		return THERMAL_TEMP_INVALID;
	return temp;
}

static int charger_temp(struct thermal_zone_device *tz, int *temp)
{
	struct charger_sensors *s = thermal_zone_device_priv(tz);

	*temp = charger_sample(s);
	if (*temp >= 120000)
		*temp = charger_sample(s);
	return 0;
}

static const struct thermal_zone_device_ops charger_thermal_ops = {
	.get_temp = charger_temp,
};

static int charger_thermal_probe(struct platform_device *pdev)
{
	static const char * const supplies[] = { "master-supply", "slave-supply" };
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct charger_sensors *s;
	int i;

	if (!of_machine_is_compatible("xiaomi,pissarro"))
		return -ENODEV;
	s = devm_kzalloc_obj(dev, *s);
	if (!s)
		return -ENOMEM;
	s->junction = devm_iio_channel_get(dev, "temp-jc");
	if (IS_ERR(s->junction))
		return dev_err_probe(dev, PTR_ERR(s->junction), "MT6360 TEMP_JC\n");
	for (i = 0; i < ARRAY_SIZE(supplies); i++) {
		s->pump[i] = devm_power_supply_get_by_reference(dev, supplies[i]);
		if (IS_ERR_OR_NULL(s->pump[i]))
			return dev_err_probe(dev, s->pump[i] ? PTR_ERR(s->pump[i]) : -EPROBE_DEFER,
					     "%s\n", supplies[i]);
		if (!device_link_add(dev, s->pump[i]->dev.parent, DL_FLAG_AUTOREMOVE_CONSUMER))
			return -EINVAL;
	}
	tz = devm_thermal_of_zone_register(dev, 0, s, &charger_thermal_ops);
	return PTR_ERR_OR_ZERO(tz);
}

static const struct of_device_id charger_thermal_ids[] = {
	{ .compatible = "xiaomi,pissarro-charger-thermal" }, {}
};

static struct platform_driver charger_thermal_driver = {
	.probe = charger_thermal_probe,
	.driver = {
		.name = "pissarro-charger-thermal",
		.of_match_table = charger_thermal_ids,
	},
};
builtin_platform_driver(charger_thermal_driver);
