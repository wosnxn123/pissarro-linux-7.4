// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 Pissarro: the MCUPM, not Linux, owns the CPU/CCI rails and PLLs. */
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <linux/thermal.h>

#include "mt6877-mcupm.h"

#define PLATFORM_CH	0
#define DVFS_CH		1
#define RX_OFFSET	80
#define PLATFORM_ALIVE	0xdead
#define INIT_PTBL	0
#define INIT_DVFS	1

struct mt6877_domain {
	void __iomem *sram, *pll, *divider;
	unsigned int id;
	cpumask_t cpus;
	struct cpufreq_frequency_table table[OPP_COUNT + 1];
};

struct mt6877_mcupm {
	struct mt6877_domain domain[CPU_DOMAINS];
	void __iomem *box[2], *set, *clear, *send, *recv;
	struct cpufreq_driver driver;
};

/* Both channels share the doorbells. Poll only while bootstrapping; the
 * DVFS RX pin becomes an asynchronous log notification after INIT_DVFS.
 */
static int mt6877_command(struct mt6877_mcupm *m, unsigned int channel,
			  unsigned int cmd, unsigned int arg)
{
	void __iomem *tx = m->box[channel];
	u32 pending, reply, mask = BIT(channel);
	int ret;

	if ((readl(m->send) | readl(m->recv)) & mask)
		return -EBUSY;
	writel(cmd, tx);
	writel(arg, tx + 4);
	writel(0, tx + 8);
	if (channel == DVFS_CH)
		writel(0, tx + 12);
	writel(mask, m->set);
	ret = readl_poll_timeout(m->recv, pending, pending & mask, 20, 2000000);
	if (ret)
		return ret;
	reply = readl(tx + RX_OFFSET);
	writel(mask, m->clear);
	ret = readl_poll_timeout(m->send, pending, !(pending & mask), 10, 2000);
	if (ret)
		return ret;
	if (channel == PLATFORM_CH && !reply)
		return -ENODEV;
	return (s32)reply < 0 ? -EIO : 0;
}

static irqreturn_t mt6877_dvfs_irq(int irq, void *data)
{
	struct mt6877_mcupm *m = data;

	/* Frequency readback comes from ARMPLL, not the firmware log ring. */
	if (!(readl(m->recv) & BIT(DVFS_CH)))
		return IRQ_NONE;
	writel(BIT(DVFS_CH), m->clear);
	return IRQ_HANDLED;
}

static unsigned int mt6877_read_rate(const struct mt6877_domain *d)
{
	unsigned int khz = mt6877_pll_rate(readl(d->pll), readl(d->divider));

	return mt6877_nominal(d->id, khz);
}

static int mt6877_start(struct mt6877_mcupm *m)
{
	void __iomem *sram = m->domain[0].sram;
	unsigned int d, i;
	int ret;

	static_assert(ARRAY_SIZE(b25g_pvt) == 3 * OPP_COUNT);
	static_assert(sizeof(b25g_cci) == 512);
	ret = mt6877_command(m, PLATFORM_CH, PLATFORM_ALIVE, 0);
	if (ret)
		return ret;
	/* Never reinitialise a running DVFS service, or overwrite its log
	 * buffer while the bootloader has an outstanding transaction.
	 */
	if ((readl(m->send) | readl(m->recv)) & BIT(DVFS_CH))
		return -EBUSY;
	for (d = 0; d < CPU_DOMAINS; d++)
		if (readl(sram + CLUSTER_CTL(d)) == CLUSTER_ON)
			return -EBUSY;

	writel(GUARD0, sram);
	writel(GUARD1, sram + 4);
	writel(GUARD0, sram + 8);
	writel(GUARD1, sram + 12);
	memset_io(sram + DATA_BASE, 0, SRAM_BYTES - DATA_BASE);
	writel(GUARD0, sram + DATA_BASE);
	memset_io(sram + PVT_BASE(0), 0, PVT_BASE(4) - PVT_BASE(0));
	for (d = 0; d < 3; d++) {
		void __iomem *base = sram + PVT_BASE(d);

		for (i = 0; i < OPP_COUNT; i++) {
			const unsigned int *p = b25g_pvt[d * OPP_COUNT + i];

			writel(mt6877_pvt_word(p), base + 4 * i);
			writel(mt6877_div_word(p), base + PVT_DIV + 4 * i);
		}
		writel(~0U, base + PVT_END);
	}
	writel(~0U, sram + PVT_BASE(3) + PVT_END);
	memcpy_toio(sram + CCI_BASE, b25g_cci, sizeof(b25g_cci));
	for (d = 0; d < CPU_DOMAINS; d++) {
		writel(OPP_COUNT - 1, sram + PPM_LIMIT(d));
		writel(OPP_COUNT - 1, sram + WFI_INDEX(d));
	}
	if (readl(sram + DATA_BASE) != GUARD0)
		return -EIO;
	ret = mt6877_command(m, DVFS_CH, INIT_PTBL, 0);
	if (ret)
		return ret;
	ret = mt6877_command(m, DVFS_CH, INIT_DVFS, B25G_BIN);
	if (ret)
		return ret;
	/* Linux schedutil uses the ordinary WFI target slot. Do not race the
	 * separate 4.14 fast-path scheduler or touch the PTP calibration area.
	 */
	writel(1, sram + SCHED_DISABLE);
	return 0;
}

static int mt6877_target(struct cpufreq_policy *policy, unsigned int idx)
{
	struct mt6877_domain *d = policy->driver_data;
	unsigned int limit, rate;
	int ret;

	if (!mt6877_request(d->id, idx, policy->max, &limit))
		return -EINVAL;
	if (readl(d->sram + DATA_BASE) != GUARD0 ||
	    readl(d->sram + CLUSTER_CTL(d->id)) != CLUSTER_ON)
		return -EIO;
	writel(limit, d->sram + PPM_LIMIT(d->id));
	writel(idx, d->sram + WFI_INDEX(d->id));
	ret = read_poll_timeout(mt6877_read_rate, rate,
				rate == policy->freq_table[idx].frequency &&
				readl(d->sram + CUR_INDEX(d->id)) == idx,
				20, 5000, false, d);
	if (ret) {
		/* Do not leave an unconfirmed high-rate request outstanding. */
		writel(OPP_COUNT - 1, d->sram + WFI_INDEX(d->id));
		pr_warn_ratelimited("mt6877: cluster %u OPP %u timed out at %u kHz\n",
				    d->id, idx, rate);
	}
	return ret;
}

static unsigned int mt6877_get(unsigned int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);

	return policy ? mt6877_read_rate(policy->driver_data) : 0;
}

static int mt6877_online(struct cpufreq_policy *policy)
{
	struct mt6877_domain *d = policy->driver_data;

	if (readl(d->sram + DATA_BASE) != GUARD0 || !mt6877_read_rate(d))
		return -EIO;
	writel(CLUSTER_ON, d->sram + CLUSTER_CTL(d->id));
	return 0;
}

static int mt6877_offline(struct cpufreq_policy *policy)
{
	struct mt6877_domain *d = policy->driver_data;

	writel(OPP_COUNT - 1, d->sram + WFI_INDEX(d->id));
	writel(CLUSTER_OFF, d->sram + CLUSTER_CTL(d->id));
	return 0;
}

static int mt6877_active_power(struct device *cpu, unsigned long *power,
			       unsigned long *khz)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu->id);
	struct mt6877_domain *d = policy->driver_data;

	return mt6877_power_at(d->id, power, khz) ? 0 : -ERANGE;
}

/* CPUFreq owns the policy throughout synchronous EM registration. Supply
 * nominal per-core power only; shared CCI costs do not scale per CPU.
 */
static void mt6877_register_em(struct cpufreq_policy *policy)
{
	const struct em_data_callback cb = EM_DATA_CB(mt6877_active_power);
	struct device *cpu = get_cpu_device(policy->cpu);
	int ret;

	ret = em_dev_register_perf_domain(cpu, OPP_COUNT, &cb, policy->related_cpus, true);
	if (ret && ret != -EEXIST)
		dev_warn(cpu, "cannot register B25G energy model: %d\n", ret);
}

static int mt6877_policy_init(struct cpufreq_policy *policy)
{
	struct mt6877_mcupm *m = cpufreq_get_driver_data();
	unsigned int id;

	for (id = 0; id < CPU_DOMAINS; id++) {
		struct mt6877_domain *d = &m->domain[id];

		if (!cpumask_test_cpu(policy->cpu, &d->cpus))
			continue;
		cpumask_copy(policy->cpus, &d->cpus);
		policy->driver_data = d;
		policy->freq_table = d->table;
		policy->shared_type = CPUFREQ_SHARED_TYPE_ANY;
		policy->cpuinfo.transition_latency = 1000;
		policy->transition_delay_us = 1000;
		return mt6877_online(policy);
	}
	return -ENODEV;
}

/* Shared clock blocks: map only the two read-only windows. The DVFS SRAM
 * itself and the mailbox resources are exclusively claimed by this driver.
 */
static void __iomem *mt6877_clocks(struct device *dev, const char *name,
				    unsigned int offset, unsigned int bytes)
{
	struct device_node *np __free(device_node) = of_parse_phandle(dev->of_node, name, 0);
	struct resource res;

	if (!np || of_address_to_resource(np, 0, &res) || resource_size(&res) < offset + bytes)
		return NULL;
	return devm_ioremap(dev, res.start + offset, bytes);
}

static int mt6877_domains(struct device *dev, struct mt6877_mcupm *m)
{
	struct device_node *np __free(device_node) =
		of_parse_phandle(dev->of_node, "mediatek,dvfsp", 0);
	void __iomem *pll, *div, *sram;
	struct resource res;
	unsigned int i, j, state;

	if (!of_device_is_available(np) || !of_device_is_compatible(np, "mediatek,mt6877-dvfsp") ||
	    of_property_read_u32(np, "state", &state) || state != 1 ||
	    of_property_read_u32(np, "change_flag", &state) || state ||
	    of_address_to_resource(np, 0, &res) || res.start != 0x11bc00 ||
	    resource_size(&res) != SRAM_BYTES)
		return -EINVAL;
	sram = devm_ioremap_resource(dev, &res);
	if (IS_ERR(sram))
		return PTR_ERR(sram);
	pll = mt6877_clocks(dev, "mediatek,apmixedsys", 0x20c, 0x14);
	div = mt6877_clocks(dev, "mediatek,mcucfg", 0xa2a0, 8);
	if (!pll || !div)
		return -ENODEV;
	for (i = 0; i < CPU_DOMAINS; i++) {
		struct mt6877_domain *d = &m->domain[i];
		struct of_phandle_args args;
		int ret;

		ret = of_perf_domain_get_sharing_cpumask(i ? 6 : 0, "performance-domains",
				"#performance-domain-cells", &d->cpus, &args);
		if (ret)
			return ret;
		if (args.np != dev->of_node || args.args_count != 1 || args.args[0] != i)
			ret = -EINVAL;
		of_node_put(args.np);
		if (ret || cpumask_weight(&d->cpus) != (i ? 2 : 6))
			return -EINVAL;
		for_each_cpu(j, &d->cpus)
			if ((j >= 6) != i)
				return -EINVAL;
		d->id = i;
		d->sram = sram;
		d->pll = pll + i * 0x10;
		d->divider = div + i * 4;
		for (j = 0; j < OPP_COUNT; j++)
			d->table[j].frequency = mt6877_rate(i, j);
		d->table[j].frequency = CPUFREQ_TABLE_END;
	}
	return 0;
}

static int mt6877_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const __le32 *tag = mt6877_devinfo(7);
	struct thermal_zone_device *zone;
	struct mt6877_mcupm *m;
	int irq, ret, temp;

	if (!of_machine_is_compatible("xiaomi,pissarro") || !tag ||
	    !mt6877_b25g(le32_to_cpu(tag[7])) || cpufreq_get_current_driver())
		return -ENODEV;
	zone = thermal_zone_get_zone_by_name("mtktscpu");
	if (IS_ERR(zone))
		return PTR_ERR(zone) == -ENODEV ? -EPROBE_DEFER : PTR_ERR(zone);
	ret = thermal_zone_get_temp(zone, &temp);
	if (ret || temp == THERMAL_TEMP_INVALID || temp >= 57000)
		return dev_err_probe(dev, ret ?: -EAGAIN, "no cool LVTS sample for DVFS init\n");
	m = devm_kzalloc_obj(dev, *m);
	if (!m)
		return -ENOMEM;
	ret = mt6877_domains(dev, m);
	if (ret)
		return dev_err_probe(dev, ret, "invalid DVFS handoff\n");
	m->box[0] = devm_platform_ioremap_resource_byname(pdev, "mbox0_base");
	m->box[1] = devm_platform_ioremap_resource_byname(pdev, "mbox1_base");
	m->set = devm_platform_ioremap_resource_byname(pdev, "mbox0_set");
	m->clear = devm_platform_ioremap_resource_byname(pdev, "mbox0_clr");
	m->send = devm_platform_ioremap_resource_byname(pdev, "mbox0_send");
	m->recv = devm_platform_ioremap_resource_byname(pdev, "mbox0_recv");
	if (IS_ERR(m->box[0]) || IS_ERR(m->box[1]) || IS_ERR(m->set) ||
	    IS_ERR(m->clear) || IS_ERR(m->send) || IS_ERR(m->recv))
		return dev_err_probe(dev, -ENODEV, "MCUPM mailboxes unavailable\n");
	irq = platform_get_irq(pdev, DVFS_CH);
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, mt6877_dvfs_irq, IRQF_NO_AUTOEN, dev_name(dev), m);
	if (ret)
		return ret;
	ret = mt6877_start(m);
	if (ret)
		return dev_err_probe(dev, ret, "MCUPM DVFS init failed\n");
	enable_irq(irq);
	m->driver = (struct cpufreq_driver) {
		.name = "mt-cpufreq",
		.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_IS_COOLING_DEV,
		.verify = cpufreq_generic_frequency_table_verify,
		.init = mt6877_policy_init,
		.register_em = mt6877_register_em,
		.online = mt6877_online,
		.offline = mt6877_offline,
		.target_index = mt6877_target,
		.get = mt6877_get,
		.driver_data = m,
	};
	platform_set_drvdata(pdev, m);
	return cpufreq_register_driver(&m->driver);
}

static void mt6877_remove(struct platform_device *pdev)
{
	struct mt6877_mcupm *m = platform_get_drvdata(pdev);

	cpufreq_unregister_driver(&m->driver);
}

static const struct of_device_id mt6877_match[] = {
	{ .compatible = "mediatek,mt6877-mcupm" },
	{}
};

static struct platform_driver mt6877_cpufreq = {
	.probe = mt6877_probe,
	.remove = mt6877_remove,
	.driver = {
		.name = "mt6877-mcupm-cpufreq",
		.of_match_table = mt6877_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_cpufreq);
