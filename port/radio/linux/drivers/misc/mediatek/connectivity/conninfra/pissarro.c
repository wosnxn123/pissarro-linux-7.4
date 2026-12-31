// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 CONNINFRA handoff for the integrated MT6635 on Xiaomi K16. */
#include <linux/arm-smccc.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/soc/mediatek/mt6877-display.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include "conn_power_throttling.h"
#include "conninfra_conf.h"
#include "conninfra_core.h"
#include "consys_hw.h"
#include "consys_reg_mng.h"
#include "connsys_debug_utility.h"
#include "emi_mng.h"
#include "mt6877.h"
#include "mt6877_pos.h"
#include "pmic_mng.h"
#include "pissarro_radio_memory.h"

extern const struct conninfra_plat_data mt6877_plat_data;
int mtk_wcn_stpbt_drv_init(void);
int mtk_wcn_gpsdl_drv_init(void);
int mtk_wcn_wmt_wifi_init(void);
int mtk_wcn_wlan_gen4_init(void);

static struct consys_emi_addr_info windows;
static struct device *domain;
static struct platform_device *host;
static bool powered;
static int start_result;
static DEFINE_MUTEX(load_lock);
static bool load_queued;
static void load_firmware(struct work_struct *work);
static DECLARE_WORK(load, load_firmware);
static DECLARE_COMPLETION(started);
static BLOCKING_NOTIFIER_HEAD(display_chain);

int mtk_disp_notifier_register(const char *name, struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&display_chain, nb);
}

int mtk_disp_notifier_unregister(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&display_chain, nb);
}

void mt6877_display_blank(bool blank)
{
	int state = blank ? MTK_DISP_BLANK_POWERDOWN : MTK_DISP_BLANK_UNBLANK;

	blocking_notifier_call_chain(&display_chain, MTK_DISP_EVENT_BLANK, &state);
}

static int display_changed(struct notifier_block *nb, unsigned long event, void *arg)
{
	if (event != MTK_DISP_EVENT_BLANK)
		return NOTIFY_DONE;
	if (*(int *)arg == MTK_DISP_BLANK_POWERDOWN)
		conninfra_core_screen_off();
	else
		conninfra_core_screen_on();
	return NOTIFY_OK;
}

static struct notifier_block screen = { .notifier_call = display_changed };

static int suspend_changed(struct notifier_block *nb, unsigned long event, void *arg)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
		connsys_dedicated_log_set_ap_state(0);
		conninfra_core_reset_power_state();
		conn_pwr_suspend();
		break;
	case PM_POST_SUSPEND:
		conninfra_core_dump_power_state(NULL, 0);
		connsys_dedicated_log_set_ap_state(1);
		conn_pwr_resume();
		break;
	}
	return NOTIFY_DONE;
}

static struct notifier_block suspend = { .notifier_call = suspend_changed };

/* Xiaomi's class-core conninfra_loader opens the node with vendor mounted
 * and ueventd running. Issuing the query from probe can time out before
 * coldboot, consuming the driver's only initialization attempt.
 */
static int conn_open(struct inode *inode, struct file *file)
{
	guard(mutex)(&load_lock);
	if (!load_queued) {
		load_queued = true;
		schedule_work(&load);
	}
	return 0;
}

/* No register mappings or firmware buffers are exported through this ABI. */
static long conn_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret;

	switch (cmd) {
	case _IOR(0xc2, 0, int):
		return mt6877_plat_data.chip_id;
	case _IOR(0xc2, 2, int):
	case _IOR(0xc2, 3, int):
		ret = wait_for_completion_interruptible_timeout(&started, 60 * HZ);
		if (ret <= 0)
			return ret ?: -ETIMEDOUT;
		if (cmd == _IOR(0xc2, 2, int) || start_result)
			return start_result;
		return consys_hw_detect_adie_chipid();
	default:
		return -ENOTTY;
	}
}

static const struct file_operations conn_fops = {
	.owner = THIS_MODULE,
	.open = conn_open,
	.unlocked_ioctl = conn_ioctl,
	.compat_ioctl = conn_ioctl,
};
static struct miscdevice loader = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "conninfra_dev",
	.fops = &conn_fops,
};

struct consys_emi_addr_info *emi_mng_get_phy_addr(void)
{
	return &windows;
}

int emi_mng_set_remapping_reg(void)
{
	/* No MD direct path until the modem supplies an actual MCIF allocation. */
	return consys_emi_set_remapping_reg_mt6877(windows.emi_ap_phy_addr, 0,
						 windows.gps_emi_phy_addr);
}

static int get_window(struct device_node *owner, enum radio_window id,
		      const char *compat, phys_addr_t *base, unsigned int *bytes)
{
	struct device_node *np = of_parse_phandle(owner, "memory-region", 0);
	struct reserved_mem *rmem;
	int ret = -EINVAL;

	if (!np)
		return -ENODEV;
	if (!of_device_is_compatible(np, compat) || !of_property_present(np, "no-map") ||
	    of_property_present(np, "reusable"))
		goto out;
	rmem = of_reserved_mem_lookup(np);
	if (!rmem || !radio_window_valid(id, rmem->base, rmem->size))
		goto out;
	*base = rmem->base;
	*bytes = rmem->size;
	ret = 0;
out:
	of_node_put(np);
	return ret;
}

static int protect_window(enum radio_window id, phys_addr_t base, unsigned int size)
{
	unsigned int region = id == RADIO_CONN ? 27 : 29;
	struct arm_smccc_res res;
	int bank;

	if ((id != RADIO_CONN && id != RADIO_GPS) || !radio_window_valid(id, base, size))
		return -EINVAL;
	/* Rely emimpu.c: write upper domain group first, then commit group 0. */
	for (bank = 1; bank >= 0; bank--) {
		arm_smccc_smc(0xc200050b, 0, (base >> 16) | (region << 24),
			      ((base + size - 1) >> 16) | (bank << 24),
			      radio_emi_permissions(id, bank), 0, 0, 0, &res);
		if (res.a0)
			return -EIO;
	}
	return 0;
}

int consys_platform_spm_conn_ctrl_mt6877(unsigned int enable)
{
	int ret;

	if (powered == !!enable)
		return 0;
	if (enable) {
		ret = pm_runtime_resume_and_get(domain);
	} else {
		ret = pm_runtime_put_sync_suspend(domain);
		if (ret < 0)
			pm_runtime_get_noresume(domain);
	}
	if (ret < 0)
		return ret;
	powered = enable;
	return 0;
}

static int start_radios(void)
{
	struct conn_pwr_plat_info pwr = {
		.chip_id = mt6877_plat_data.chip_id,
		.get_temp = conninfra_core_thermal_query,
	};
	int ret;

	ret = conninfra_conf_init();
	if (ret)
		return ret;
	ret = protect_window(RADIO_CONN, windows.emi_ap_phy_addr, windows.emi_size);
	if (!ret)
		ret = protect_window(RADIO_GPS, windows.gps_emi_phy_addr, windows.gps_emi_size);
	if (ret)
		return ret;
	ret = connsys_dedicated_log_path_apsoc_init(windows.emi_ap_phy_addr,
						   mt6877_plat_data.connsyslog_config);
	if (ret)
		return ret;
	ret = conninfra_core_init();
	if (ret)
		return ret;
	pwr.adie_id = consys_hw_detect_adie_chipid();
	ret = conn_pwr_init(&pwr);
	if (!ret)
		ret = register_pm_notifier(&suspend);
	if (!ret)
		ret = mtk_wcn_stpbt_drv_init();
	if (!ret)
		ret = mtk_wcn_gpsdl_drv_init();
	if (!ret)
		ret = mtk_wcn_wmt_wifi_init();
	if (!ret)
		ret = mtk_wcn_wlan_gen4_init();
	if (!ret)
		ret = mtk_disp_notifier_register("conninfra_driver", &screen);
	return ret;
}

static void load_firmware(struct work_struct *work)
{
	start_result = start_radios();
	if (start_result)
		dev_err(&host->dev, "MT6635 startup failed: %d\n", start_result);
	complete_all(&started);
}

static int mt6635_get_temp(struct thermal_zone_device *tz, int *temp)
{
	int celsius, ret;

	/* complete_all() publishes start_result. Do not wait for userspace
	 * or touch the radio before the firmware loader has finished.
	 */
	*temp = THERMAL_TEMP_INVALID;
	if (!try_wait_for_completion(&started) || start_result)
		return 0;
	ret = conninfra_core_thermal_query(&celsius);
	if (ret == -ENODATA)
		return 0;
	if (ret)
		return ret;
	*temp = celsius * 1000;
	return 0;
}

static const struct thermal_zone_device_ops mt6635_thermal_ops = {
	.get_temp = mt6635_get_temp,
};

static int pissarro_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct device_node *np;
	int ret;

	if (!of_machine_is_compatible("xiaomi,pissarro") ||
	    !of_machine_is_compatible("mediatek,mt6877") || host)
		return -ENODEV;
	ret = mt6877_therm_map_timer(pdev);
	if (ret)
		return ret;
	ret = pmic_mng_init(pdev, NULL, &mt6877_plat_data);
	if (ret)
		return dev_err_probe(dev, ret, "MT6359P RF rails\n");
	np = of_parse_phandle(dev->of_node, "mediatek,gnss", 0);
	if (!of_device_is_compatible(np, "mediatek,mt6877-gps")) {
		of_node_put(np);
		return -ENODEV;
	}
	ret = get_window(np, RADIO_GPS, "mediatek,gps-reserve-memory",
			 &windows.gps_emi_phy_addr, &windows.gps_emi_size);
	of_node_put(np);
	if (ret)
		return dev_err_probe(dev, ret, "GNSS reservation\n");
	np = of_parse_phandle(dev->of_node, "mediatek,host", 0);
	if (!of_device_is_compatible(np, "mediatek,mt6877-consys")) {
		of_node_put(np);
		return -ENODEV;
	}
	ret = get_window(np, RADIO_CONN, "mediatek,consys-reserve-memory",
			 &windows.emi_ap_phy_addr, &windows.emi_size);
	if (!ret)
		host = of_find_device_by_node(np);
	of_node_put(np);
	if (ret)
		return dev_err_probe(dev, ret, "CONNINFRA reservation\n");
	if (!host)
		return -EPROBE_DEFER;
	domain = dev_pm_domain_attach_by_id(&host->dev, 0);
	if (IS_ERR_OR_NULL(domain)) {
		ret = domain ? PTR_ERR(domain) : -ENODEV;
		goto put;
	}
	ret = consys_hw_init(host);
	if (ret)
		goto detach;
	tz = devm_thermal_of_zone_register(dev, 0, NULL, &mt6635_thermal_ops);
	if (IS_ERR(tz)) {
		ret = PTR_ERR(tz);
		goto unmap;
	}
	loader.parent = dev;
	ret = misc_register(&loader);
	if (ret)
		goto unmap;
	return 0;
unmap:
	consys_reg_mng_deinit();
detach:
	dev_pm_domain_detach(domain, true);
put:
	put_device(&host->dev);
	host = NULL;
	return dev_err_probe(dev, ret, "MT6877 radio host\n");
}

static const struct of_device_id radio_ids[] = {
	{ .compatible = "xiaomi,pissarro-mt6635" }, {}
};
static struct platform_driver pissarro_driver = {
	.probe = pissarro_probe,
	.driver = {
		.name = "pissarro-mt6635",
		.of_match_table = radio_ids,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(pissarro_driver);
