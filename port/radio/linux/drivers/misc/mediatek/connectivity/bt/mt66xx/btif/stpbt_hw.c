// SPDX-License-Identifier: GPL-2.0
/* MT6877 BGF power sequence and EMI format, derived from MediaTek Rely BTIF.
 * Copyright (c) 2019 MediaTek Inc.
 */
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include "pissarro_bgf_patch.h"
#include "pissarro_radio_memory.h"

#include "conninfra.h"
#include "platform_mt6877.h"
#include "stpbt_hw.h"

/* Shared conninfra windows, not exclusive resources of the BT function. */
enum { CCIF = 6, MD_ACK, SW_IRQ, TOP_CK, SEMAPHORE, NR_REGS };
static void __iomem *bt_regs[NR_REGS];
static char flavor[2];

void stpbt_hw_unmap(void)
{
	int i;

	for (i = 0; i < NR_REGS; i++) {
		if (bt_regs[i])
			iounmap(bt_regs[i]);
		bt_regs[i] = NULL;
	}
}

int stpbt_hw_map(struct device_node *node)
{
	static const struct {
		phys_addr_t base;
		u32 size;
	} windows[NR_REGS] = {
		{ 0x18000000, SZ_4K }, { 0x18001000, SZ_4K },
		{ 0x18050000, SZ_4K }, { 0x18060000, SZ_4K },
		{ 0x18800000, SZ_4K }, { 0x18812000, SZ_4K },
		/* Fixed MT6877 sidebands outside the Rely BT node. */
		[CCIF] = { 0x10003204, 4 }, [MD_ACK] = { 0x1025c014, 4 },
		[SW_IRQ] = { BGF_SW_IRQ_STATUS, 8 },
		[TOP_CK] = { 0x18005128, 4 }, [SEMAPHORE] = { 0x18071200, 0x64 },
	};
	struct resource res;
	const char *str;
	int i;

	if (!of_property_read_string(node, "flavor_bin", &str)) {
		if (!isalnum(str[0]))
			return -EINVAL;
		flavor[0] = str[0];
	}
	for (i = 0; i < CCIF; i++) {
		if (of_address_to_resource(node, i, &res) ||
		    res.start != windows[i].base || resource_size(&res) < windows[i].size)
			return -EINVAL;
	}
	for (i = 0; i < NR_REGS; i++) {
		bt_regs[i] = ioremap(windows[i].base, windows[i].size);
		if (!bt_regs[i]) {
			stpbt_hw_unmap();
			return -ENOMEM;
		}
	}
	return 0;
}

static int load_patch(struct device *dev, const char *stem, bool bluetooth)
{
	const struct firmware *fw;
	phys_addr_t base = 0, limit;
	unsigned int size = 0;
	void __iomem *dst;
	char name[48];
	u32 offset;
	size_t len;
	int ret;

	snprintf(name, sizeof(name), "%s%s_1_hdr.bin", stem, flavor);
	ret = request_firmware(&fw, name, dev);
	if (ret)
		return ret;
	ret = bgf_patch_offset(fw->data, fw->size, bluetooth, &offset);
	if (ret)
		goto out;
	len = fw->size - BGF_EMI_HEADER;
	conninfra_get_phy_addr(&base, &size);
	ret = -ERANGE;
	if (!radio_window_valid(RADIO_CONN, base, size) ||
	    check_add_overflow(base, (phys_addr_t)size, &limit) ||
	    !radio_conn_range(offset, len))
		goto out;
	dst = ioremap(base + offset, len);
	if (!dst) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy_toio(dst, fw->data + BGF_EMI_HEADER, len);
	wmb();
	iounmap(dst);
	ret = 0;
out:
	release_firmware(fw);
	if (ret)
		dev_err(dev, "cannot install %s: %d\n", name, ret);
	return ret;
}

static void change_bits(void __iomem *reg, u32 bits, bool set)
{
	u32 val = readl(reg);

	writel(set ? val | bits : val & ~bits, reg);
}

static int wait_bits(void __iomem *reg, u32 mask, bool set)
{
	int i;

	for (i = 0; i < 100; i++) {
		u32 value = readl(reg) & mask;

		usleep_range(500, 550);
		if (value == (set ? mask : 0))
			return 0;
	}
	return -ETIMEDOUT;
}

static int force_on(void)
{
	int i;

	change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), true);
	for (i = 0; i < 10; i++) {
		if (readl(CONN_INFRA_CFG_VERSION) == CONN_INFRA_CFG_ID)
			return 0;
		usleep_range(1000, 1100);
	}
	change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), false);
	if (conninfra_is_bus_hang() > 0)
		conninfra_trigger_whole_chip_rst(CONNDRV_TYPE_BT, "BGF bus hang");
	return -ETIMEDOUT;
}

static void ack_sw_irq(u32 bits)
{
	writel(bits, bt_regs[SW_IRQ] + (BGF_SW_IRQ_RESET_ADDR - BGF_SW_IRQ_STATUS));
}

static int sw_status(void)
{
	u32 mailbox = readl(CON_REG_SPM_BASE_ADDR + 0x268);
	u32 val;

	if (mailbox && (mailbox & 0xff000000) != 0x87000000)
		return -EIO;
	val = readl(bt_regs[SW_IRQ]);
	if (val == 0xdeadfeed)
		return -EIO;
	val &= BGF_WHOLE_CHIP_RESET | BGF_SUBSYS_CHIP_RESET | BGF_FW_LOG_NOTIFY;
	if (val)
		ack_sw_irq(val);
	return val;
}

int stpbt_sw_irq(void)
{
	int ret = force_on();

	if (ret)
		return ret;
	ret = sw_status();
	change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), false);
	if (ret < 0 || (ret & BGF_WHOLE_CHIP_RESET))
		return -EIO;
	if (ret & BGF_SUBSYS_CHIP_RESET)
		return -ECONNRESET;
	return ret & BGF_FW_LOG_NOTIFY;
}

int stpbt_fw_own(bool sleep)
{
	int i;

	for (i = 0; i < 4096; i++) {
		if (!(i % 16))
			writel(sleep ? BGF_HOST_SET_FW_OWN_B : BGF_HOST_CLR_FW_OWN_B,
			       BGF_LPCTL);
		usleep_range(500, 550);
		if (sleep && (readl(BGF_IRQ_STAT2) & BGF_IRQ_FW_OWN_SET_B)) {
			writel(BGF_IRQ_FW_OWN_SET_B, BGF_IRQ_STAT2);
			return 0;
		}
		if (!sleep && !(readl(BGF_LPCTL) & BGF_OWNER_STATE_SYNC_B)) {
			writel(BGF_IRQ_FW_OWN_CLR_B, BGF_IRQ_STAT);
			return 0;
		}
	}
	return -ETIMEDOUT;
}

static void power_top(bool on)
{
	u32 val = readl(CONN_INFRA_RGU_BGFSYS_ON_TOP_PWR_CTL);

	val &= ~(GENMASK(31, 16) | BGF_PWR_CTL_B);
	writel(0x42540000 | val | (on ? BGF_PWR_CTL_B : 0),
	       CONN_INFRA_RGU_BGFSYS_ON_TOP_PWR_CTL);
}

/* Disable protections in RX/TX order. Reassert in reverse order, attempting
 * all four acknowledgements even after a timeout during shutdown.
 */
static int sleep_protection(bool enable)
{
	const struct {
		void __iomem *ctl, *status;
		u32 bit, ack;
	} gates[] = {
		{ CONN_INFRA_CONN2BT_GALS_SLP_CTL, CONN_INFRA_CONN2BT_GALS_SLP_STATUS,
		  CONN2BT_SLP_PROT_RX_EN_B, CONN2BT_SLP_PROT_RX_ACK_B },
		{ CONN_INFRA_CONN2BT_GALS_SLP_CTL, CONN_INFRA_CONN2BT_GALS_SLP_STATUS,
		  CONN2BT_SLP_PROT_TX_EN_B, CONN2BT_SLP_PROT_TX_ACK_B },
		{ CONN_INFRA_BT2CONN_GALS_SLP_CTL, CONN_INFRA_BT2CONN_GALS_SLP_STATUS,
		  BT2CONN_SLP_PROT_RX_EN_B, BT2CONN_SLP_PROT_RX_ACK_B },
		{ CONN_INFRA_BT2CONN_GALS_SLP_CTL, CONN_INFRA_BT2CONN_GALS_SLP_STATUS,
		  BT2CONN_SLP_PROT_TX_EN_B, BT2CONN_SLP_PROT_TX_ACK_B },
	};
	int i, ret = 0;

	for (i = 0; i < ARRAY_SIZE(gates); i++) {
		int n = enable ? ARRAY_SIZE(gates) - 1 - i : i;

		change_bits(gates[n].ctl, gates[n].bit, enable);
		if (wait_bits(gates[n].status, gates[n].ack, enable)) {
			ret = -ETIMEDOUT;
			if (!enable)
				break;
		}
	}
	return ret;
}

static int boot_mcu(void)
{
	int i;

	change_bits(CONN_INFRA_RGU_BGFSYS_CPU_SW_RST, BGF_CPU_SW_RST_B, false);
	power_top(true);
	if (wait_bits(CONN_INFRA_RGU_BGFSYS_ON_TOP_PWR_ACK_ST, BGF_ON_PWR_ACK_B, true))
		return -ETIMEDOUT;
	change_bits(CONN_INFRA_CFG_BT_PWRCTLCR0, BT_FUNC_EN_B, true);
	if (!conninfra_reg_readable())
		return -EIO;
	if (wait_bits(CONN_INFRA_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST, BGF_OFF_PWR_ACK_B, true) ||
	    wait_bits(CONN_INFRA_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST, BGF_OFF_PWR_ACK_S, true) ||
	    sleep_protection(false))
		return -ETIMEDOUT;
	usleep_range(400, 440);
	if (readl(BGF_IP_VERSION) != BGF_IP_VER_ID)
		return -ENODEV;
	change_bits(BGF_MCCR, BGF_CON_CR_AHB_AUTO_DIS, false);
	writel(BGF_CON_CR_AHB_STOP, BGF_MCCR_SET);
	writel(BGF_IRQ_FW_OWN_CLR_B, BGF_IRQ_STAT);
	writel(BGF_IRQ_FW_OWN_SET_B, BGF_IRQ_STAT2);
	change_bits(CONN_INFRA_RGU_BGFSYS_CPU_SW_RST, BGF_CPU_SW_RST_B, true);
	for (i = 0; i < 100; i++) {
		if (!conninfra_reg_readable())
			return -EIO;
		if (readl(BGF_MCU_CFG_SW_DBG_CTL) == 0x1d1e) {
			ack_sw_irq(BGF_FW_LOG_NOTIFY);
			ack_sw_irq(BGF_SUBSYS_CHIP_RESET);
			return 0;
		}
		msleep(5);
	}
	return -ETIMEDOUT;
}

static void ccif_off(void)
{
	writel(0, bt_regs[CCIF]);
	writel(0xff, bt_regs[MD_ACK]);
}

int stpbt_hw_on(struct device *dev)
{
	int ret;

	writel(0, bt_regs[CCIF]);
	ret = force_on();
	if (ret)
		goto err;
	ret = load_patch(dev, BIN_NAME_MCU, false);
	if (!ret)
		ret = load_patch(dev, BIN_NAME_BT, true);
	if (ret) {
		change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), false);
		goto err;
	}
	ret = boot_mcu();
	change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), false);
	if (ret)
		stpbt_hw_off();
	return ret;
err:
	ccif_off();
	return ret;
}

int stpbt_hw_off(void)
{
	void __iomem *req = CONN_INFRA_CFG_EMI_CTL_BT_EMI_REQ_BT;
	int i, ret = force_on();

	if (ret)
		goto out;
	ret = sleep_protection(true);
	change_bits(CONN_INFRA_CFG_BT_PWRCTLCR0, BT_FUNC_EN_B, false);
	power_top(false);
	change_bits(CONN_INFRA_RGU_BGFSYS_CPU_SW_RST, BGF_CPU_SW_RST_B, false);
	usleep_range(1000, 1100);
	if (sw_status() < 0)
		ret = -EIO;
	change_bits(bt_regs[TOP_CK], BIT(0), false);
	if (wait_bits(bt_regs[TOP_CK], BIT(1), false))
		ret = -ETIMEDOUT;
	for (i = 0; i <= 0x60; i += 4)
		writel(1, bt_regs[SEMAPHORE] + i);
	change_bits(req, BT_EMI_CTRL_BIT, true);
	change_bits(req, BT_EMI_CTRL_BIT, false);
	change_bits(req, CONN_INFRA_CFG_EMI_CTL_BT_SW_CONN_SRCCLKENA_BT, true);
	change_bits(req, CONN_INFRA_CFG_EMI_CTL_BT_SW_CONN_SRCCLKENA_BT, false);
	change_bits(req, CONN_INFRA_CFG_EMI_CTL_BT_SW_CONN_AP_BUS_REQ_BT, false);
	change_bits(req, CONN_INFRA_CFG_EMI_CTL_BT_SW_CONN_APSRC_REQ_BT, false);
	change_bits(req, BT_INFRA_CTRL_BIT, true);
	change_bits(req, BT_INFRA_CTRL_BIT, false);
	udelay(50);
	change_bits(CONN_INFRA_WAKEUP_BT, BIT(0), false);
	if (ret)
		conninfra_trigger_whole_chip_rst(CONNDRV_TYPE_BT, "BGF power off failed");
out:
	ccif_off();
	return ret;
}

#define SYSRAM_FW_BASE 0x7c050000
#define CAL_READY 0x5ad02ea5
static struct {
	u16 start, len, ready;
	u8 data[SZ_4K];
} cal;

bool stpbt_has_cal(void)
{
	return cal.len != 0;
}

int stpbt_save_cal(u32 start, u16 len, u32 ready)
{
	start -= SYSRAM_FW_BASE;
	ready -= SYSRAM_FW_BASE;
	if (!len || start >= SZ_4K || len > SZ_4K - start ||
	    !IS_ALIGNED(ready, 4) || ready > SZ_4K - 4)
		return -ERANGE;
	if (!conninfra_reg_readable())
		return -EIO;
	memcpy_fromio(cal.data, CON_REG_INFRA_SYS_ADDR + start, len);
	cal.start = start;
	cal.ready = ready;
	cal.len = len;
	return 0;
}

int stpbt_restore_cal(void)
{
	if (!cal.len)
		return 0;
	if (!conninfra_reg_readable())
		return -EIO;
	memcpy_toio(CON_REG_INFRA_SYS_ADDR + cal.start, cal.data, cal.len);
	writel(CAL_READY, CON_REG_INFRA_SYS_ADDR + cal.ready);
	return readl(CON_REG_INFRA_SYS_ADDR + cal.ready) == CAL_READY ? 0 : -EIO;
}
