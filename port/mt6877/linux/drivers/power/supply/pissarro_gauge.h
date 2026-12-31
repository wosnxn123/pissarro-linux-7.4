/* SPDX-License-Identifier: GPL-2.0-only */
/* Pissarro's single I2C address covers multiple pack types. Keep the
 * standard bq27xxx cache, status, fault handling and power management.
 * Only issue the DeviceName and DAStatus1 read selectors from Rely's
 * drivers/power/supply/ti_pissarro/bq28z610.c. No programming of the
 * gauge, charging policy or authentication state belongs here.
 */
#include <linux/string.h>
#include <linux/thermal.h>
#include "pissarro_gauge_data.h"

static int pissarro_mac_read(struct bq27xxx_device_info *di, u8 cmd, u8 *frame,
			     unsigned int need)
{
	int ret, i;

	mutex_lock(&di->lock);
	ret = di->bus.write(di, 0x3e, cmd, true);
	if (ret < 0)
		goto out;
	ret = di->bus.write(di, 0x3f, 0, true);
	if (ret < 0)
		goto out;
	usleep_range(4000, 5000);
	for (i = 0; i < PISSARRO_MAC_BYTES; i++) {
		ret = di->bus.read(di, 0x3e + i, true);
		if (ret < 0)
			goto out;
		frame[i] = ret;
	}
	ret = pissarro_mac_valid(frame, cmd, need) ? 0 : -EBADMSG;
out:
	mutex_unlock(&di->lock);
	return ret;
}

static int pissarro_detect_gauge(struct bq27xxx_device_info *di)
{
	u8 frame[PISSARRO_MAC_BYTES];
	int ret;

	if (!of_device_is_compatible(di->dev->of_node, "xiaomi,pissarro-gauge"))
		return -ENODEV;
	ret = pissarro_mac_read(di, PISSARRO_DEVICE_NAME, frame, 8);
	if (ret)
		return ret;
	switch (pissarro_cells((char *)frame + 2)) {
	case 1:
		di->chip = BQ27Z561;
		break;
	case 2:
		di->chip = BQ28Z610;
		break;
	default:
		return -ENODEV;
	}
	return 0;
}

static int pissarro_battery_get(struct power_supply *psy,
			       enum power_supply_property prop,
			       union power_supply_propval *val)
{
	struct bq27xxx_device_info *di = power_supply_get_drvdata(psy);
	u8 frame[PISSARRO_MAC_BYTES];
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_TEMP:
		ret = bq27xxx_read(di, BQ27XXX_REG_TEMP, false);
		if (ret < 0)
			return ret;
		return pissarro_pack_deci_c(ret, &val->intval) ? 0 : -ENODATA;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = di->bus.read(di, 0x0c, false);
		if (ret < 0)
			return ret;
		val->intval = (s16)ret * 1000;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		/* The generic driver reports AverageCurrent as CURRENT_NOW. */
		prop = POWER_SUPPLY_PROP_CURRENT_NOW;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		prop = POWER_SUPPLY_PROP_CHARGE_NOW;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (di->chip != BQ28Z610)
			break;
		ret = pissarro_mac_read(di, PISSARRO_DASTATUS1, frame, 4);
		if (ret)
			return ret;
		val->intval = pissarro_pack_uv(frame + 2);
		return val->intval ? 0 : -ENODATA;
	default:
		break;
	}
	ret = bq27xxx_battery_get_property(psy, prop, val);
	if (!ret && di->chip == BQ28Z610 &&
	    (prop == POWER_SUPPLY_PROP_CHARGE_FULL ||
	     prop == POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN))
		val->intval *= 2;
	return ret;
}

static int pissarro_pack_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct power_supply *battery = thermal_zone_device_priv(tz);
	union power_supply_propval sample;
	int ret;

	ret = power_supply_get_property(battery, POWER_SUPPLY_PROP_TEMP, &sample);
	if (ret)
		return ret;
	*temp = sample.intval * 100;
	return 0;
}

static const struct thermal_zone_device_ops pissarro_pack_ops = {
	.get_temp = pissarro_pack_get_temp,
};

static int pissarro_bms_get(struct power_supply *psy,
			   enum power_supply_property prop,
			   union power_supply_propval *val)
{
	struct bq27xxx_device_info *di = power_supply_get_drvdata(psy);
	int ret;

	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		val->strval = di->chip == BQ28Z610 ? "bq28z610" : "bq27z561";
		return 0;
	}
	ret = power_supply_get_property(di->bat, prop, val);
	/* Xiaomi BMS reports discharge-positive, Android battery the reverse. */
	if (!ret && prop == POWER_SUPPLY_PROP_CURRENT_NOW)
		val->intval = -val->intval;
	return ret;
}

static const enum power_supply_property pissarro_bms_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME, POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW, POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT, POWER_SUPPLY_PROP_TECHNOLOGY,
};

static const struct power_supply_desc pissarro_bms_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.no_thermal = true,
	.get_property = pissarro_bms_get,
	.external_power_changed = power_supply_changed,
	.properties = pissarro_bms_props,
	.num_properties = ARRAY_SIZE(pissarro_bms_props),
};

static const enum power_supply_property pissarro_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CYCLE_COUNT, POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CURRENT_NOW, POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER, POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL, POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
};

static char *pissarro_consumers[] = { "bms" };
