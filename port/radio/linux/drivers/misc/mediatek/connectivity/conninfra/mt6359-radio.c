// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro MT6359P SRCLKEN votes. Register sequence from Rely's
 * conninfra/platform/mt6877/mt6877_pmic.c. Serialized by core_lock.
 */
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include "consys_hw.h"
#include "mt6877.h"
#include "mt6877_pos.h"
#include "mt6877_pmic.h"
#include "pmic_mng.h"
#include "pissarro_radio_memory.h"

static struct regmap *pmic;
static struct regulator *vcn13, *vcn18, *vcn33_1, *vcn33_2;
static bool common_enabled, boost;
static ktime_t last_vote;

int pmic_mng_init(struct platform_device *pdev, struct conninfra_dev_cb *cb,
		  const struct conninfra_plat_data *data)
{
	struct device *dev = &pdev->dev;
	struct platform_device *chip;
	struct device_node *np;

	np = of_parse_phandle(dev->of_node, "mediatek,pmic", 0);
	if (!of_device_is_compatible(np, "mediatek,mt6359")) {
		of_node_put(np);
		return -ENODEV;
	}
	chip = of_find_device_by_node(np);
	of_node_put(np);
	if (!chip)
		return -EPROBE_DEFER;
	pmic = dev_get_regmap(chip->dev.parent, NULL);
	put_device(&chip->dev);
	if (!pmic)
		return -EPROBE_DEFER;
	vcn18 = devm_regulator_get_optional(dev, "vcn18");
	if (IS_ERR(vcn18))
		return PTR_ERR(vcn18);
	vcn13 = devm_regulator_get_optional(dev, "vcn13");
	if (IS_ERR(vcn13))
		return PTR_ERR(vcn13);
	vcn33_1 = devm_regulator_get_optional(dev, "vcn33-1");
	if (IS_ERR(vcn33_1))
		return PTR_ERR(vcn33_1);
	vcn33_2 = devm_regulator_get_optional(dev, "vcn33-2");
	return PTR_ERR_OR_ZERO(vcn33_2);
}

/* Rely pmic_ldo_vfe28_lp(8, 0, enable, 0): hardware ON/OFF vote.
 * Do not toggle the regulator itself; the antenna rail is shared with MD.
 */
int pissarro_coant_vote(bool enable)
{
	int ret;

	ret = regmap_write(pmic, 0x1b98, BIT(8)); /* VFE28_OP_CFG_CLR */
	if (ret)
		return ret;
	return regmap_write(pmic, enable ? 0x1b90 : 0x1b92, BIT(8)); /* OP_EN_SET/CLR */
}

/* OP_EN_SET and OP_CFG_SET are write-one strobes, not normal R/W fields. */
static int vcn_request(unsigned int en, unsigned int cfg, unsigned int con,
		       unsigned int rc, bool shared)
{
	bool resource_control = consys_is_rc_mode_enable_mt6877();
	int ret;

	ret = regmap_write(pmic, en, resource_control ? rc : BIT(0));
	if (ret)
		return ret;
	if (!resource_control && shared) {
		ret = regmap_write(pmic, cfg, BIT(0));
		if (ret)
			return ret;
	}
	return regmap_update_bits(pmic, con, BIT(1), 0);
}

int pmic_mng_common_power_low_power_mode(unsigned int enable)
{
	int ret;

	if (!consys_is_rc_mode_enable_mt6877())
		return 0;
	ret = regmap_update_bits(pmic, MT6359_LDO_VCN18_CON0, BIT(1), enable ? BIT(1) : 0);
	if (ret)
		return ret;
	return regmap_update_bits(pmic, MT6359_LDO_VCN13_CON0, BIT(1), enable ? BIT(1) : 0);
}

int pmic_mng_common_power_ctrl(unsigned int enable)
{
	int ret;

	if (common_enabled == !!enable)
		return 0;
	if (!enable) {
		/* VCN33 must fall before VCN13 and VCN18. */
		usleep_range(1000, 1200);
		ret = regulator_disable(vcn13);
		if (ret)
			return ret;
		ret = regulator_disable(vcn18);
		if (ret) {
			if (regulator_enable(vcn13))
				pr_err("conninfra: could not restore VCN13\n");
			return ret;
		}
		common_enabled = false;
		return 0;
	}
	ret = vcn_request(MT6359_LDO_VCN18_OP_EN_SET, MT6359_LDO_VCN18_OP_CFG_SET,
			  MT6359_LDO_VCN18_CON0, GENMASK(7, 4), true);
	if (ret)
		return ret;
	ret = regulator_enable(vcn18);
	if (ret)
		return ret;
	ret = vcn_request(MT6359_LDO_VCN13_OP_EN_SET, MT6359_LDO_VCN13_OP_CFG_SET,
			  MT6359_LDO_VCN13_CON0, GENMASK(7, 4), true);
	if (!ret)
		ret = regulator_enable(vcn13);
	if (ret) {
		regulator_disable(vcn18);
		return ret;
	}
	common_enabled = true;
	return 0;
}

static int vcn33(struct regulator *rail, unsigned int enable)
{
	int ret;

	if (!enable)
		return consys_is_rc_mode_enable_mt6877() ? 0 : regulator_disable(rail);
	if (rail == vcn33_1)
		ret = vcn_request(MT6359_LDO_VCN33_1_OP_EN_SET, MT6359_LDO_VCN33_1_OP_CFG_SET,
				  MT6359_LDO_VCN33_1_CON0, GENMASK(6, 5), false);
	else
		ret = vcn_request(MT6359_LDO_VCN33_2_OP_EN_SET, MT6359_LDO_VCN33_2_OP_CFG_SET,
				  MT6359_LDO_VCN33_2_CON0, BIT(6), false);
	if (ret || consys_is_rc_mode_enable_mt6877())
		return ret;
	return regulator_enable(rail);
}

int pmic_mng_bt_power_ctrl(unsigned int enable)
{
	return vcn33(vcn33_1, enable);
}

int pmic_mng_wifi_power_ctrl(unsigned int enable)
{
	int ret;

	ret = vcn33(vcn33_1, enable);
	if (ret)
		return ret;
	ret = vcn33(vcn33_2, enable);
	if (ret)
		vcn33(vcn33_1, !enable);
	return ret;
}

static int clear_bt_vote(void)
{
	int ret;

	ret = regmap_update_bits(pmic, MT6359_VCN13_ANA_CON0, 0xf, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(pmic, MT6359_BUCK_VS2_CON1, 0x7f, 0x2c);
	if (ret)
		return ret;
	return regmap_write(pmic, MT6359_BUCK_VS2_VOTER_CLR, BIT(4));
}

int pmic_mng_raise_voltage(unsigned int type, bool raise, bool onoff)
{
	s64 elapsed;
	int ret;

	if (!onoff || (type != CONNDRV_TYPE_BT && (raise || type != CONNDRV_TYPE_CONNINFRA)) ||
	    boost == raise)
		return 0;
	elapsed = ktime_us_delta(ktime_get(), last_vote);
	if (elapsed < 1000)
		usleep_range(1000 - elapsed, 1200 - elapsed);
	if (raise) {
		ret = regmap_update_bits(pmic, MT6359_BUCK_VS2_ELR0, 0x7f, 0x35);
		if (!ret)
			ret = regmap_write(pmic, MT6359_BUCK_VS2_VOTER_SET, BIT(4));
		if (!ret)
			ret = regmap_update_bits(pmic, MT6359_BUCK_VS2_CON1, 0x7f, 0x2e);
		if (!ret)
			ret = regmap_update_bits(pmic, MT6359_VCN13_ANA_CON0, 0xf, 7);
		if (ret && clear_bt_vote())
			pr_err("conninfra: failed to remove BT vote\n");
	} else {
		ret = clear_bt_vote();
	}
	if (!ret)
		boost = raise;
	usleep_range(50, 100);
	last_vote = ktime_get();
	return ret;
}
