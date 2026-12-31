// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro MT6359P: use the MFD's IIO provider, including its AUXADC lock. */
#include <linux/iio/consumer.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/thermal.h>

#include "mt6877_pmic_cal.h"

#define MT6359P_ELR8	0x11e8
#define MT6359P_ELR9	0x11ea

enum mt6359p_sensor_id {
	DIE, VCORE, VPROC, VGPU, TSX, DCXO,
};

struct mt6359p_sensor {
	struct iio_channel *adc;
	struct mt6359p_trim trim;
	enum mt6359p_sensor_id id;
};

static int mt6359p_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct mt6359p_sensor *sensor = thermal_zone_device_priv(tz);
	int raw, ret;

	ret = iio_read_channel_raw(sensor->adc, &raw);
	if (ret < 0)
		return ret;
	if (sensor->id < TSX) {
		if (!mt6359p_die_temp(&sensor->trim, raw, temp))
			return -ERANGE;
		/* Confirm an over-temperature code before a shutdown. Do not
		 * keep returning a stale cool reading after a large step.
		 */
		if (*temp >= 150000) {
			ret = iio_read_channel_raw(sensor->adc, &raw);
			if (ret < 0)
				return ret;
			if (!mt6359p_die_temp(&sensor->trim, raw, temp))
				return -ERANGE;
		}
	} else {
		if (raw <= 0 || raw >= 0x7fff)
			return -ERANGE;
		*temp = sensor->id == TSX ? mt6359p_tsx_temp(raw) : mt6359p_dcxo_temp(raw);
	}
	return 0;
}

static const struct thermal_zone_device_ops mt6359p_thermal_ops = {
	.get_temp = mt6359p_get_temp,
};

static int mt6359p_load_trim(struct device *dev, struct mt6359p_sensor *sensors)
{
	struct platform_device *pmic;
	struct device_node *np;
	struct regmap *map;
	unsigned int elr8, vts, i;
	int ret;

	np = of_parse_phandle(dev->of_node, "mediatek,pmic", 0);
	if (!of_device_is_compatible(np, "mediatek,mt6359")) {
		of_node_put(np);
		return -EINVAL;
	}
	pmic = of_find_device_by_node(np);
	of_node_put(np);
	if (!pmic)
		return -EPROBE_DEFER;
	map = dev_get_regmap(pmic->dev.parent, NULL);
	if (!map) {
		ret = -EPROBE_DEFER;
		goto put;
	}
	ret = regmap_read(map, MT6359P_ELR8, &elr8);
	if (ret)
		goto put;
	for (i = DIE; i <= VGPU; i++) {
		ret = regmap_read(map, MT6359P_ELR9 + 2 * i, &vts);
		if (ret)
			break;
		if (!mt6359p_decode_trim(&sensors[i].trim, elr8, vts, i != DIE)) {
			ret = -ENODATA;
			break;
		}
	}
put:
	put_device(&pmic->dev);
	return ret;
}

static int mt6359p_thermal_probe(struct platform_device *pdev)
{
	static const char * const names[] = {
		[DIE] = "chip", [VCORE] = "vcore", [VPROC] = "vproc",
		[VGPU] = "vgpu", [TSX] = "tsx", [DCXO] = "dcxo",
	};
	struct device *dev = &pdev->dev;
	struct mt6359p_sensor *sensors;
	struct thermal_zone_device *tz;
	int i, ret;

	if (!of_machine_is_compatible("xiaomi,pissarro"))
		return -ENODEV;
	sensors = devm_kcalloc(dev, ARRAY_SIZE(names), sizeof(*sensors), GFP_KERNEL);
	if (!sensors)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		sensors[i].id = i;
		sensors[i].adc = devm_iio_channel_get(dev, names[i]);
		if (IS_ERR(sensors[i].adc))
			return dev_err_probe(dev, PTR_ERR(sensors[i].adc), "%s ADC\n", names[i]);
	}
	ret = mt6359p_load_trim(dev, sensors);
	if (ret)
		return dev_err_probe(dev, ret, "MT6359P AUXADC temperature trim\n");
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		tz = devm_thermal_of_zone_register(dev, i, &sensors[i], &mt6359p_thermal_ops);
		if (IS_ERR(tz))
			return dev_err_probe(dev, PTR_ERR(tz), "%s thermal zone\n", names[i]);
	}
	return 0;
}

static const struct of_device_id mt6359p_thermal_ids[] = {
	{ .compatible = "xiaomi,pissarro-mt6359p-thermal" }, {}
};

static struct platform_driver mt6359p_thermal_driver = {
	.probe = mt6359p_thermal_probe,
	.driver = {
		.name = "pissarro-mt6359p-thermal",
		.of_match_table = mt6359p_thermal_ids,
	},
};
builtin_platform_driver(mt6359p_thermal_driver);
