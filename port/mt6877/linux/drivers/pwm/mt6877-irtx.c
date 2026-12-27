// SPDX-License-Identifier: GPL-2.0-only
/* Xiaomi Pissarro consumerir.common: pre-encoded 26 MHz PWM memory mode. */
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/kref.h>
#include <linux/mfd/syscon.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "mt6877-irtx.h"

/* Rely pwm/mt6877/mtk_pwm_hal.c: PWM1 is hardware channel zero. */
#define PWM_ENABLE	0x00
#define PWM_IRQ_EN	0x04
#define PWM_IRQ_STA	0x0c
#define PWM_IRQ_ACK	0x14
#define PWM_EN_STA	0x1c
#define PWM1_CON	0x80
#define PWM1_HIGH	0x84
#define PWM1_LOW	0x88
#define PWM1_GUARD	0x8c
#define PWM1_ADDR	0x90
#define PWM1_SIZE	0x94
#define PWM1_WAVES	0xa8
#define PWM1_ADDR_HI	0xbc
#define PWM1		BIT(0)
#define PWM1_MEM	(BIT(5) | (31 << 9))
#define INFRA_PWM_SRC	0x410
#define PWM_SRC_MASK	(GENMASK(13, 12) | GENMASK(1, 0))
#define PWM_SRC_26M	(BIT(12) | BIT(0))

struct mt6877_ir {
	struct miscdevice misc;
	struct kref refs;
	struct mutex lock;
	struct completion done;
	struct regmap *infra;
	void __iomem *base;
	struct clk_bulk_data clks[3];
	struct pinctrl *pins;
	struct pinctrl_state *idle, *tx;
	int irq;
	u32 carrier, duty;
	bool opened, removed, stalled;
};

static void ir_put(struct kref *ref)
{
	kfree(container_of(ref, struct mt6877_ir, refs));
}

static void ir_drop_driver_ref(void *data)
{
	struct mt6877_ir *ir = data;

	kref_put(&ir->refs, ir_put);
}

static irqreturn_t ir_finished(int irq, void *data)
{
	struct mt6877_ir *ir = data;

	if (!(readl(ir->base + PWM_IRQ_STA) & PWM1))
		return IRQ_NONE;
	writel(PWM1, ir->base + PWM_IRQ_ACK);
	complete(&ir->done);
	return IRQ_HANDLED;
}

static int ir_send(struct mt6877_ir *ir, dma_addr_t addr, const struct mt6877_wave *wave)
{
	void __iomem *base = ir->base;
	unsigned int saved, status;
	int ret, err;

	ret = clk_bulk_prepare_enable(ARRAY_SIZE(ir->clks), ir->clks);
	if (ret)
		return ret;
	/* PWM BCLK is shared. Do not retune it under a live LK consumer. */
	if (readl(base + PWM_ENABLE) || readl(base + PWM_EN_STA) || readl(base + PWM_IRQ_EN)) {
		ret = -EBUSY;
		goto clocks;
	}
	ret = regmap_read(ir->infra, INFRA_PWM_SRC, &saved);
	if (ret)
		goto clocks;
	ret = regmap_update_bits(ir->infra, INFRA_PWM_SRC, PWM_SRC_MASK, PWM_SRC_26M);
	if (ret)
		goto clocks;

	writel(PWM1_MEM, base + PWM1_CON);
	writel(wave->duration, base + PWM1_HIGH);
	writel(wave->duration, base + PWM1_LOW);
	writel(0, base + PWM1_GUARD);
	writel(lower_32_bits(addr), base + PWM1_ADDR);
	writel(readl(base + PWM1_ADDR_HI) & ~0xf, base + PWM1_ADDR_HI);
	writel(wave->last_word, base + PWM1_SIZE);
	writel(1, base + PWM1_WAVES);
	ret = pinctrl_select_state(ir->pins, ir->tx);
	if (ret)
		goto restore;

	reinit_completion(&ir->done);
	writel(PWM1, base + PWM_IRQ_ACK);
	writel(PWM1, base + PWM_IRQ_EN);
	enable_irq(ir->irq);
	/* Ordered MMIO publishes the entire coherent buffer before DMA. */
	writel(PWM1, base + PWM_ENABLE);
	if (!wait_for_completion_timeout(&ir->done, usecs_to_jiffies(wave->usec) +
					 msecs_to_jiffies(50)))
		ret = -ETIMEDOUT;
	writel(0, base + PWM_ENABLE);
	writel(0, base + PWM_IRQ_EN);
	disable_irq(ir->irq);
	writel(PWM1, base + PWM_IRQ_ACK);
	err = readl_poll_timeout(base + PWM_EN_STA, status, !(status & PWM1), 20, 5000);
	if (err) {
		/* Do not give a still-active DMA buffer back to the allocator. */
		ir->stalled = true;
		ret = err;
	}
restore:
	err = pinctrl_select_state(ir->pins, ir->idle);
	if (!ret)
		ret = err;
	err = regmap_update_bits(ir->infra, INFRA_PWM_SRC, PWM_SRC_MASK, saved);
	if (!ret)
		ret = err;
clocks:
	clk_bulk_disable_unprepare(ARRAY_SIZE(ir->clks), ir->clks);
	return ret;
}

static ssize_t ir_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct mt6877_ir *ir = file->private_data;
	struct mt6877_wave wave;
	dma_addr_t addr;
	void *data;
	u32 trailer;
	int ret;

	if (!count)
		return 0;
	if (!mt6877_ir_valid_size(count))
		return -EINVAL;
	if (copy_from_user(&trailer, buf + count - sizeof(trailer), sizeof(trailer)))
		return -EFAULT;
	guard(mutex)(&ir->lock);
	if (ir->removed)
		return -ENODEV;
	if (ir->stalled)
		return -EIO;
	if (!mt6877_ir_wave(ir->carrier, ir->duty, count, trailer, &wave))
		return -EINVAL;
	data = dmam_alloc_coherent(ir->misc.parent, count - sizeof(trailer), &addr, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	if (copy_from_user(data, buf, count - sizeof(trailer)))
		ret = -EFAULT;
	else
		ret = ir_send(ir, addr, &wave);
	if (!ir->stalled)
		dmam_free_coherent(ir->misc.parent, count - sizeof(trailer), data, addr);
	if (ret)
		return ret;
	return count;
}

static long ir_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct mt6877_ir *ir = file->private_data;
	u32 __user *ptr = (void __user *)arg;
	struct mt6877_wave one;
	u32 value;

	guard(mutex)(&ir->lock);
	if (ir->removed)
		return -ENODEV;
	if (cmd == IRTX_GET_SOLUTION)
		return put_user(1, ptr);
	if (cmd != IRTX_SET_CARRIER && cmd != IRTX_SET_DUTY && cmd != IRTX_SET_LED)
		return -ENOTTY;
	if (get_user(value, ptr))
		return -EFAULT;
	if (cmd == IRTX_SET_LED) {
		int ret;

		if (!(value & 0xf))
			return pinctrl_select_state(ir->pins, ir->idle);
		if (ir->stalled)
			return -EIO;
		ret = clk_bulk_prepare_enable(ARRAY_SIZE(ir->clks), ir->clks);
		if (ret)
			return ret;
		if ((readl(ir->base + PWM_ENABLE) | readl(ir->base + PWM_EN_STA)) & PWM1)
			ret = -EBUSY;
		else {
			writel(PWM1_MEM, ir->base + PWM1_CON);
			ret = pinctrl_select_state(ir->pins, ir->tx);
		}
		clk_bulk_disable_unprepare(ARRAY_SIZE(ir->clks), ir->clks);
		return ret;
	}
	if (cmd == IRTX_SET_CARRIER) {
		if (!mt6877_ir_wave(value, ir->duty, 8, 0, &one))
			return -EINVAL;
		ir->carrier = value;
	} else {
		if (!mt6877_ir_wave(ir->carrier, value, 8, 0, &one))
			return -EINVAL;
		ir->duty = value;
	}
	return 0;
}

static int ir_open(struct inode *inode, struct file *file)
{
	struct mt6877_ir *ir = container_of(file->private_data, struct mt6877_ir, misc);

	guard(mutex)(&ir->lock);
	if (ir->opened)
		return -EBUSY;
	ir->opened = true;
	kref_get(&ir->refs);
	ir->carrier = 38009;
	ir->duty = (1U << 16) | 3;
	file->private_data = ir;
	return stream_open(inode, file);
}

static int ir_release(struct inode *inode, struct file *file)
{
	struct mt6877_ir *ir = file->private_data;

	mutex_lock(&ir->lock);
	if (!ir->removed)
		pinctrl_select_state(ir->pins, ir->idle);
	ir->opened = false;
	mutex_unlock(&ir->lock);
	kref_put(&ir->refs, ir_put);
	return 0;
}

static const struct file_operations ir_fops = {
	.owner = THIS_MODULE,
	.open = ir_open,
	.release = ir_release,
	.write = ir_write,
	.unlocked_ioctl = ir_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int ir_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_ir *ir;
	int ret;

	ir = kzalloc(sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;
	kref_init(&ir->refs);
	ret = devm_add_action_or_reset(dev, ir_drop_driver_ref, ir);
	if (ret)
		return ret;
	mutex_init(&ir->lock);
	init_completion(&ir->done);
	ir->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ir->base))
		return PTR_ERR(ir->base);
	ir->infra = syscon_regmap_lookup_by_phandle(dev->of_node, "mediatek,infracfg");
	if (IS_ERR(ir->infra))
		return PTR_ERR(ir->infra);
	ir->clks[0].id = "PWM-main";
	ir->clks[1].id = "PWM-HCLK-main";
	ir->clks[2].id = "PWM1-main";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(ir->clks), ir->clks);
	if (ret)
		return ret;
	ir->pins = devm_pinctrl_get(dev);
	if (IS_ERR(ir->pins))
		return PTR_ERR(ir->pins);
	ir->idle = pinctrl_lookup_state(ir->pins, PINCTRL_STATE_DEFAULT);
	if (IS_ERR(ir->idle))
		return PTR_ERR(ir->idle);
	ir->tx = pinctrl_lookup_state(ir->pins, "transmit");
	if (IS_ERR(ir->tx))
		return PTR_ERR(ir->tx);
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	ir->irq = platform_get_irq(pdev, 0);
	if (ir->irq < 0)
		return ir->irq;
	ret = devm_request_irq(dev, ir->irq, ir_finished, IRQF_NO_AUTOEN, dev_name(dev), ir);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, ir);
	ir->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR, .name = "irtx", .parent = dev, .fops = &ir_fops,
	};
	return misc_register(&ir->misc);
}

static void ir_remove(struct platform_device *pdev)
{
	struct mt6877_ir *ir = platform_get_drvdata(pdev);

	misc_deregister(&ir->misc);
	guard(mutex)(&ir->lock);
	ir->removed = true;
	pinctrl_select_state(ir->pins, ir->idle);
}

static const struct of_device_id ir_match[] = {
	{ .compatible = "xiaomi,pissarro-irtx-pwm" },
	{ }
};

static struct platform_driver ir_driver = {
	.probe = ir_probe,
	.remove = ir_remove,
	.driver = { .name = "mt6877-irtx", .of_match_table = ir_match },
};
builtin_platform_driver(ir_driver);
