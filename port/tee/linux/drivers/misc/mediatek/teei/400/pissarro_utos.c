// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro Linux 7.4 integration for Microtrust uTOS 400.
 * Based on Rely tz_driver/teei_client_main.c, Copyright (c) 2015-2019
 * MICROTRUST Incorporated. The original secure world is required.
 */
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/pissarro-boot.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <pissarro_utos.h>
#include <utos_protocol.h>
#include <teei_client_main.h>
#include <teei_keymaster.h>
#include "teei_fp/fp_func.h"

static bool selected __ro_after_init;
static bool seen_type __initdata;
static bool type_matches __initdata;
static DEFINE_MUTEX(config_lock);
static bool attempted;
static atomic_t irq_count;
unsigned long teei_config_flag;
unsigned long teei_capi_ready;
unsigned int soter_error_flag;
DECLARE_COMPLETION(boot_decryto_lock);

static int __init utos_select(char *value)
{
	type_matches = !seen_type && !strcmp(value, "2");
	seen_type = true;
	return 1;
}
__setup("androidboot.tee_type=", utos_select);

static int __init utos_detect(void)
{
	struct device_node *np;
	struct reserved_mem *pool;
	const u8 *tag;
	int len;

	if ((IS_ENABLED(CONFIG_MT6877_BOOTINFO) && pissarro_ram_only()) ||
	    !type_matches || !of_machine_is_compatible("xiaomi,pissarro") ||
	    !of_machine_is_compatible("mediatek,mt6877"))
		return 0;
	tag = of_get_property(of_chosen, "atag,boot", &len);
	if (!tag || len < 16 || get_unaligned_le32(tag + 12) != 2)
		return 0;
	np = of_find_node_by_path("/utos");
	if (!of_device_is_available(np) || !of_device_is_compatible(np, "microtrust,utos")) {
		of_node_put(np);
		return 0;
	}
	of_node_put(np);
	np = of_find_node_by_path("/reserved-memory/soter-shared-mem");
	if (of_device_is_available(np) && of_device_is_compatible(np, "microtrust,shared_mem") &&
	    of_property_read_bool(np, "no-map") && !of_property_read_bool(np, "reusable")) {
		pool = of_reserved_mem_lookup(np);
		selected = pool && utos_valid_pool(pool->base, pool->size);
	}
	of_node_put(np);
	return 0;
}
core_initcall(utos_detect);

bool pissarro_utos_enabled(void)
{
	return selected;
}

int is_teei_ready(void)
{
	return READ_ONCE(teei_config_flag) && !READ_ONCE(soter_error_flag);
}

static long utos_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct init_param __user *data = (void __user *)arg;
	struct init_param *param;
	int ret;

	/* A second thread releases the post-decrypt barrier. Never wait for
	 * config_lock from this command or from the keymaster/VFS devices.
	 */
	if (cmd == TEEI_CONFIG_IOCTL_UNLOCK) {
		complete(&boot_decryto_lock);
		return 0;
	}
	if (cmd != TEEI_CONFIG_IOCTL_INIT_TEEI)
		return -ENOTTY;
	param = memdup_user(data, sizeof(*param));
	if (IS_ERR(param))
		return PTR_ERR(param);
	if (!utos_valid_init(param)) {
		kfree(param);
		return -EINVAL;
	}
	mutex_lock(&config_lock);
	if (!attempted) {
		attempted = true;
		ret = utos_start();
		if (ret)
			goto out;
	}
	if (!is_teei_ready()) {
		ret = -EIO;
		goto out;
	}
	ret = utos_load_services(param);
	if (!ret && put_user(1, &data->flag))
		ret = -EFAULT;
out:
	mutex_unlock(&config_lock);
	kfree(param);
	return ret;
}

/* Rely consumes the edge from the first UTOS SPI; replies are delivered
 * synchronously via N_GET_NON_IRQ_NUM on the switch thread, not this IRQ.
 */
static irqreturn_t utos_irq(int irq, void *dev)
{
	atomic_inc(&irq_count);
	return IRQ_HANDLED;
}

static ssize_t utos_status(struct file *file, char __user *buf, size_t size, loff_t *off)
{
	char status[80];
	int n = scnprintf(status, sizeof(status), "capi=%lu ready=%d error=%u irq=%u\n",
			  READ_ONCE(teei_capi_ready), is_teei_ready(),
			  READ_ONCE(soter_error_flag), atomic_read(&irq_count));

	return simple_read_from_buffer(buf, size, off, status, n);
}

static const struct file_operations status_ops = {
	.owner = THIS_MODULE,
	.read = utos_status,
};
static const struct file_operations config_ops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = utos_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};
static struct miscdevice client_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = TEEI_CLIENT_DEV,
	.fops = &status_ops,
};
static struct miscdevice config_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = TEEI_CONFIG_DEV,
	.fops = &config_ops,
};

static int utos_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int irq, ret;

	if (!pissarro_utos_enabled() || !of_node_name_eq(dev->of_node, "utos"))
		return -ENODEV;
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, utos_irq, 0, "tz_drivers_service", dev);
	if (ret)
		return ret;
	ret = utos_loader_register(dev);
	if (ret)
		return ret;
	client_dev.parent = dev;
	config_dev.parent = dev;
	ret = misc_register(&client_dev);
	if (ret)
		return ret;
	ret = misc_register(&config_dev);
	if (ret)
		goto client;
	ret = utos_rpmb_register(dev);
	if (!ret)
		return 0;
	misc_deregister(&config_dev);
client:
	misc_deregister(&client_dev);
	return ret;
}

static const struct of_device_id utos_matches[] = {
	{ .compatible = "microtrust,utos" }, {}
};
static struct platform_driver utos_driver = {
	.driver = {
		.name = "utos",
		.of_match_table = utos_matches,
		.suppress_bind_attrs = true,
	},
	.probe = utos_probe,
};

static int __init utos_register(void)
{
	if (!pissarro_utos_enabled())
		return 0;
	return platform_driver_register(&utos_driver);
}
device_initcall(utos_register);
