// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6877 AP BTIF and its two dedicated APDMA virtual FIFOs.
 * Based on MediaTek's BTIF HAL (Copyright (C) 2015 MediaTek Inc.).
 */
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "common/inc/mtk_btif_exp.h"

#define BTIF_IER		0x04
#define BTIF_IER_RX		BIT(0)
#define BTIF_FIFOCTRL		0x08
#define BTIF_CLR_RX		BIT(1)
#define BTIF_CLR_TX		BIT(2)
#define BTIF_FAKELCR		0x0c
#define BTIF_LSR		0x14
#define BTIF_DATA_READY		BIT(0)
#define BTIF_TX_EMPTY		BIT(6)
#define BTIF_DMA_EN		0x4c
#define BTIF_DMA_RX		BIT(0)
#define BTIF_DMA_TX		BIT(1)
#define BTIF_DMA_AUTORST	BIT(2)
#define BTIF_TRI_LVL		0x60
#define BTIF_RX_THRESHOLD	(1 << 4)
#define BTIF_TX_THRESHOLD	8
#define BTIF_WAK		0x64
#define BTIF_HANDSHAKE		0x6c

#define VFF_INT_FLAG		0x00
#define VFF_INT_EN		0x04
#define VFF_RX_IRQS		(BIT(0) | BIT(1)) /* threshold and done, W1C */
#define VFF_TX_IRQ		BIT(0) /* threshold, W0C */
#define VFF_EN			0x08
#define VFF_RST			0x0c
#define VFF_WARM_RST		BIT(0)
#define VFF_HARD_RST		BIT(1)
#define VFF_STOP		0x10
#define VFF_FLUSH		0x14
#define VFF_ADDR		0x1c
#define VFF_LEN			0x24
#define VFF_THRE		0x28
#define VFF_WPT			0x2c
#define VFF_RPT			0x30
#define VFF_INT_BUF		0x38
#define VFF_VALID		0x3c
#define VFF_LEFT		0x40
#define VFF_ADDR_H		0x54
#define VFF_OFFSET		GENMASK(15, 0)
#define VFF_WRAP		BIT(16)
#define VFF_SIZE		SZ_8K
#define VFF_BURST		8

struct btif_dma {
	void __iomem *base;
	int irq;
	u8 *buf;
	dma_addr_t addr;
};

enum btif_state {
	BTIF_OFF,
	BTIF_ACTIVE,
	BTIF_IDLE,	/* clocks gated, controller retains context */
	BTIF_SUSPENDED,	/* reinitialize on resume */
};

struct btif {
	struct device *dev;
	void __iomem *base;
	struct clk_bulk_data clks[2];
	struct btif_dma tx, rx;
	enum btif_state state;
	unsigned long id;

	/* Keep draining APDMA even while the HCI parser sleeps. */
	spinlock_t rx_lock;
	struct kfifo fifo;
	u8 *storage;
	bool stalled;
	unsigned long last_progress;
	wait_queue_head_t wait;
	struct task_struct *thread;
	MTK_WCN_BTIF_RX_CB receive;
};

/* One AP bus and one owner. Lock order: delivery -> bus -> rx_lock.
 * The callback runs with only delivery held; it may issue a write. Closing
 * or changing the callback waits for an in-flight delivery to return.
 */
static DEFINE_MUTEX(delivery);
static DEFINE_MUTEX(bus);
static struct btif *controller;
static unsigned long next_id;

static struct btif *btif_lookup(unsigned long id)
{
	lockdep_assert_held(&bus);
	return id && controller && controller->id == id ? controller : NULL;
}

static u32 vff_advance(u32 ptr, u32 count)
{
	u32 offset = (ptr & VFF_OFFSET) + count;
	u32 wrap = ptr & VFF_WRAP;

	if (offset >= VFF_SIZE) {
		offset -= VFF_SIZE;
		wrap ^= VFF_WRAP;
	}
	return wrap | offset;
}

static int vff_reset(void __iomem *base)
{
	u32 val;

	writel(0, base + VFF_INT_EN);
	writel(VFF_WARM_RST, base + VFF_RST);
	if (!readl_poll_timeout(base + VFF_EN, val, !(val & 1), 100, 1000))
		return 0;

	writel(VFF_HARD_RST, base + VFF_RST);
	writel(0, base + VFF_RST);
	return readl_poll_timeout(base + VFF_EN, val, !(val & 1), 100, 1000);
}

static int vff_start(struct btif_dma *dma, bool rx)
{
	void __iomem *base = dma->base;
	int ret;

	ret = vff_reset(base);
	if (ret)
		return ret;
	writel(lower_32_bits(dma->addr), base + VFF_ADDR);
	writel(upper_32_bits(dma->addr), base + VFF_ADDR_H);
	writel(VFF_SIZE, base + VFF_LEN);
	writel(0, base + VFF_WPT);
	writel(0, base + VFF_RPT);
	/* TX threshold measures free bytes; flush the sub-burst tail. */
	writel(rx ? 1 : VFF_SIZE - (VFF_BURST - 1), base + VFF_THRE);
	writel(rx ? VFF_RX_IRQS : 0, base + VFF_INT_FLAG);
	writel(rx ? VFF_RX_IRQS : 0, base + VFF_INT_EN);
	writel(1, base + VFF_EN);
	return (readl(base + VFF_EN) & 1) ? 0 : -EIO;
}

static int vff_stop(void __iomem *base)
{
	u32 val;
	int ret;

	writel(0, base + VFF_INT_EN);
	/* STOP and FLUSH must never be asserted together. */
	ret = readl_poll_timeout(base + VFF_FLUSH, val, !(val & 1), 10, 10000);
	if (!ret) {
		writel(1, base + VFF_STOP);
		ret = readl_poll_timeout(base + VFF_EN, val, !(val & 1), 10, 10000);
		writel(0, base + VFF_STOP);
	}
	return ret ? vff_reset(base) : 0;
}

static void btif_flush_tail(void __iomem *tx)
{
	u32 valid = readl(tx + VFF_VALID);

	if (valid && valid < VFF_BURST && !(readl(tx + VFF_FLUSH) & 1))
		writel(1, tx + VFF_FLUSH);
}

static irqreturn_t btif_tx_irq(int irq, void *data)
{
	struct btif *bt = data;
	void __iomem *tx = bt->tx.base;

	writel(0, tx + VFF_INT_EN);
	writel(0, tx + VFF_INT_FLAG);
	/* A previous threshold IRQ can still be pending in the GIC when
	 * a writer appends another packet. Keep watching for its tail.
	 */
	if (readl(tx + VFF_VALID) >= VFF_BURST)
		writel(VFF_TX_IRQ, tx + VFF_INT_EN);
	else
		btif_flush_tail(tx);
	return IRQ_HANDLED;
}

/* Called with rx_lock held, either from the IRQ or after making space in
 * the software FIFO. Leave unread bytes owned by APDMA on backpressure.
 */
static void btif_drain_rx(struct btif *bt)
{
	void __iomem *rx = bt->rx.base;
	u32 rpt, wpt, start, end, count, left, first;

	writel(0, rx + VFF_INT_EN);
	writel(VFF_RX_IRQS, rx + VFF_INT_FLAG);
	rpt = readl(rx + VFF_RPT);
	wpt = readl(rx + VFF_WPT);
	start = rpt & VFF_OFFSET;
	end = wpt & VFF_OFFSET;
	count = end - start;
	if ((rpt ^ wpt) & VFF_WRAP)
		count += VFF_SIZE;
	if (start >= VFF_SIZE || end >= VFF_SIZE || count > VFF_SIZE) {
		dev_err_ratelimited(bt->dev, "bad RX FIFO pointers, stopping RX\n");
		return;
	}

	left = min(count, kfifo_avail(&bt->fifo));
	bt->stalled = left != count;
	if (left) {
		if (kfifo_is_empty(&bt->fifo))
			bt->last_progress = jiffies;
		first = min_t(u32, left, VFF_SIZE - start);
		kfifo_in(&bt->fifo, bt->rx.buf + start, first);
		if (left > first)
			kfifo_in(&bt->fifo, bt->rx.buf, left - first);
		/* Finish all CPU reads before returning space to the device. */
		dma_mb();
		writel(vff_advance(rpt, left), rx + VFF_RPT);
	}
	if (!bt->stalled)
		writel(VFF_RX_IRQS, rx + VFF_INT_EN);
}

static irqreturn_t btif_rx_irq(int irq, void *data)
{
	struct btif *bt = data;

	scoped_guard(spinlock_irqsave, &bt->rx_lock)
		btif_drain_rx(bt);
	wake_up(&bt->wait);
	return IRQ_HANDLED;
}

static void btif_consumed(struct btif *bt)
{
	bt->last_progress = jiffies;
	if (bt->stalled && bt->state == BTIF_ACTIVE)
		btif_drain_rx(bt);
}

static void btif_deliver(struct btif *bt)
{
	unsigned int len;
	u8 *buf;

	guard(mutex)(&delivery);
	if (!bt->receive)
		return;
	scoped_guard(spinlock_irqsave, &bt->rx_lock)
		len = kfifo_out_linear_ptr(&bt->fifo, &buf, SZ_64K);
	if (!len)
		return;

	/* The consumer pointer stays put until the parser releases buf. */
	bt->receive(buf, len);
	guard(mutex)(&bus);
	guard(spinlock_irqsave)(&bt->rx_lock);
	kfifo_skip_count(&bt->fifo, len);
	btif_consumed(bt);
}

static int btif_rx_thread(void *arg)
{
	struct btif *bt = arg;

	for (;;) {
		wait_event(bt->wait, kthread_should_stop() ||
			   (READ_ONCE(bt->receive) && !kfifo_is_empty(&bt->fifo)));
		if (kthread_should_stop())
			return 0;
		btif_deliver(bt);
	}
}

static void btif_enable_irqs(struct btif *bt)
{
	enable_irq(bt->tx.irq);
	enable_irq(bt->rx.irq);
}

static void btif_disable_irqs(struct btif *bt)
{
	disable_irq(bt->rx.irq);
	disable_irq(bt->tx.irq);
}

static int btif_start(struct btif *bt)
{
	void __iomem *base = bt->base;
	int ret;

	ret = clk_bulk_prepare_enable(ARRAY_SIZE(bt->clks), bt->clks);
	if (ret)
		return ret;

	writel(0, base + BTIF_IER);
	writel(0, base + BTIF_FAKELCR);
	writel(1, base + BTIF_HANDSHAKE);
	writel(BTIF_CLR_RX, base + BTIF_FIFOCTRL);
	writel(0, base + BTIF_FIFOCTRL);
	writel(BTIF_CLR_TX, base + BTIF_FIFOCTRL);
	writel(0, base + BTIF_FIFOCTRL);
	writel(BTIF_RX_THRESHOLD | BTIF_TX_THRESHOLD, base + BTIF_TRI_LVL);
	writel(BTIF_DMA_AUTORST, base + BTIF_DMA_EN);
	ret = vff_start(&bt->tx, false);
	if (!ret)
		ret = vff_start(&bt->rx, true);
	if (ret) {
		vff_stop(bt->tx.base);
		vff_stop(bt->rx.base);
		clk_bulk_disable_unprepare(ARRAY_SIZE(bt->clks), bt->clks);
		return ret;
	}
	writel(BTIF_DMA_AUTORST | BTIF_DMA_TX | BTIF_DMA_RX, base + BTIF_DMA_EN);
	writel(BTIF_IER_RX, base + BTIF_IER);
	bt->stalled = false;
	bt->state = BTIF_ACTIVE;
	btif_enable_irqs(bt);
	return 0;
}

static int btif_stop(struct btif *bt)
{
	int ret, rx_ret;

	if (bt->state == BTIF_IDLE) {
		ret = clk_bulk_prepare_enable(ARRAY_SIZE(bt->clks), bt->clks);
		if (ret)
			return ret;
	} else if (bt->state == BTIF_ACTIVE) {
		btif_disable_irqs(bt);
	} else {
		return 0;
	}

	writel(0, bt->base + BTIF_IER);
	ret = vff_stop(bt->tx.base);
	rx_ret = vff_stop(bt->rx.base);
	writel(0, bt->base + BTIF_DMA_EN);
	clk_bulk_disable_unprepare(ARRAY_SIZE(bt->clks), bt->clks);
	bt->state = BTIF_OFF;
	return ret ?: rx_ret;
}

static bool btif_tx_done(struct btif *bt)
{
	void __iomem *tx = bt->tx.base;

	return !readl(tx + VFF_VALID) && !readl(tx + VFF_INT_BUF) &&
	       !(readl(tx + VFF_FLUSH) & 1) &&
	       (readl(bt->base + BTIF_LSR) & (BTIF_TX_EMPTY | BTIF_DATA_READY)) == BTIF_TX_EMPTY;
}

static bool btif_rx_dma_pending(struct btif *bt)
{
	void __iomem *rx = bt->rx.base;

	return readl(rx + VFF_RPT) != readl(rx + VFF_WPT) || readl(rx + VFF_INT_BUF);
}

static int btif_idle(struct btif *bt)
{
	int ret;
	bool done;

	if (bt->state != BTIF_ACTIVE)
		return bt->state == BTIF_IDLE ? 0 : E_BTIF_INVAL_STATE;
	ret = read_poll_timeout(btif_tx_done, done, done, 1000, 5000000, false, bt);
	if (ret)
		return ret;
	btif_disable_irqs(bt);
	/* Bytes already copied to the software FIFO need no clocks. */
	if (btif_rx_dma_pending(bt) || !btif_tx_done(bt)) {
		btif_enable_irqs(bt);
		return -EBUSY;
	}
	clk_bulk_disable_unprepare(ARRAY_SIZE(bt->clks), bt->clks);
	bt->state = BTIF_IDLE;
	return 0;
}

static int btif_activate(struct btif *bt)
{
	int ret;

	if (bt->state != BTIF_IDLE)
		return bt->state == BTIF_ACTIVE ? 0 : E_BTIF_INVAL_STATE;
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(bt->clks), bt->clks);
	if (ret)
		return ret;
	bt->state = BTIF_ACTIVE;
	btif_enable_irqs(bt);
	return 0;
}

int mtk_wcn_btif_open(char *owner, unsigned long *id)
{
	struct btif *bt;
	int ret;

	if (!owner || !id)
		return E_BTIF_INVAL_PARAM;
	guard(mutex)(&bus);
	bt = controller;
	if (!bt)
		return -ENODEV;
	if (bt->id)
		return E_BTIF_ALREADY_OPEN;
	kfifo_reset(&bt->fifo);
	ret = btif_start(bt);
	if (ret)
		return ret;
	if (!++next_id)
		++next_id;
	*id = bt->id = next_id;
	return 0;
}
EXPORT_SYMBOL(mtk_wcn_btif_open);

static int btif_close(struct btif *bt)
{
	WRITE_ONCE(bt->receive, NULL);
	bt->id = 0;
	return btif_stop(bt);
}

int mtk_wcn_btif_close(unsigned long id)
{
	struct btif *bt;

	guard(mutex)(&delivery);
	guard(mutex)(&bus);
	bt = btif_lookup(id);
	return bt ? btif_close(bt) : E_BTIF_INVAL_PARAM;
}
EXPORT_SYMBOL(mtk_wcn_btif_close);

int mtk_wcn_btif_write(unsigned long id, const unsigned char *buf, unsigned int len)
{
	struct btif *bt;
	void __iomem *tx;
	u32 wpt, start, first;
	int ret;

	if (!buf || !len || len > BTIF_MAX_LEN_PER_PKT)
		return E_BTIF_INVAL_PARAM;
	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	ret = btif_activate(bt);
	if (ret)
		return ret;

	tx = bt->tx.base;
	disable_irq(bt->tx.irq);
	ret = E_BTIF_AGAIN;
	if (!(readl(tx + VFF_FLUSH) & 1) && readl(tx + VFF_LEFT) >= len) {
		wpt = readl(tx + VFF_WPT);
		start = wpt & VFF_OFFSET;
		if (start >= VFF_SIZE) {
			enable_irq(bt->tx.irq);
			return -EIO;
		}
		writel(0, tx + VFF_INT_EN);
		writel(0, tx + VFF_INT_FLAG);
		first = min_t(u32, len, VFF_SIZE - start);
		memcpy(bt->tx.buf + start, buf, first);
		if (len > first)
			memcpy(bt->tx.buf, buf + first, len - first);
		writel(1, tx + VFF_EN);
		writel(vff_advance(wpt, len), tx + VFF_WPT);
		btif_flush_tail(tx);
		writel(VFF_TX_IRQ, tx + VFF_INT_EN);
		ret = len;
	}
	enable_irq(bt->tx.irq);
	return ret;
}
EXPORT_SYMBOL(mtk_wcn_btif_write);

int mtk_wcn_btif_read(unsigned long id, unsigned char *buf, unsigned int max_len)
{
	struct btif *bt;
	unsigned int len;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt || !buf || !max_len)
		return E_BTIF_INVAL_PARAM;
	if (bt->receive)
		return E_BTIF_INVAL_STATE;
	guard(spinlock_irqsave)(&bt->rx_lock);
	len = kfifo_out(&bt->fifo, buf, max_len);
	if (len)
		btif_consumed(bt);
	return len;
}
EXPORT_SYMBOL(mtk_wcn_btif_read);

int mtk_wcn_btif_rx_cb_register(unsigned long id, MTK_WCN_BTIF_RX_CB cb)
{
	struct btif *bt;

	guard(mutex)(&delivery);
	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	WRITE_ONCE(bt->receive, cb);
	if (cb)
		wake_up(&bt->wait);
	return 0;
}
EXPORT_SYMBOL(mtk_wcn_btif_rx_cb_register);

struct task_struct *mtk_btif_exp_rx_thread_get(unsigned long id)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	return bt ? bt->thread : NULL;
}
EXPORT_SYMBOL(mtk_btif_exp_rx_thread_get);

int mtk_wcn_btif_dpidle_ctrl(unsigned long id, enum _ENUM_BTIF_DPIDLE_ flag)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	if (flag == BTIF_DPIDLE_ENABLE)
		return btif_idle(bt);
	if (flag == BTIF_DPIDLE_DISABLE)
		return btif_activate(bt);
	return E_BTIF_INVAL_PARAM;
}
EXPORT_SYMBOL(mtk_wcn_btif_dpidle_ctrl);

int mtk_wcn_btif_wakeup_consys(unsigned long id)
{
	struct btif *bt;
	int ret;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	ret = btif_activate(bt);
	if (ret)
		return ret;
	writel(0, bt->base + BTIF_WAK);
	usleep_range(128, 160);
	writel(1, bt->base + BTIF_WAK);
	return 0;
}
EXPORT_SYMBOL(mtk_wcn_btif_wakeup_consys);

int mtk_btif_is_tx_complete(unsigned long id)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	return bt->state == BTIF_IDLE || (bt->state == BTIF_ACTIVE && btif_tx_done(bt));
}
EXPORT_SYMBOL(mtk_btif_is_tx_complete);

int mtk_btif_exp_tx_has_pending_data(unsigned long id)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	return bt->state == BTIF_ACTIVE && (readl(bt->tx.base + VFF_VALID) ||
					    readl(bt->tx.base + VFF_INT_BUF));
}
EXPORT_SYMBOL(mtk_btif_exp_tx_has_pending_data);

int mtk_btif_exp_rx_has_pending_data(unsigned long id)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt)
		return E_BTIF_INVAL_PARAM;
	guard(spinlock_irqsave)(&bt->rx_lock);
	return !kfifo_is_empty(&bt->fifo) ||
	       (bt->state == BTIF_ACTIVE && btif_rx_dma_pending(bt));
}
EXPORT_SYMBOL(mtk_btif_exp_rx_has_pending_data);

int mtk_btif_rxd_be_blocked_flag_get(void)
{
	struct btif *bt;

	guard(mutex)(&bus);
	bt = controller;
	if (!bt || !bt->id)
		return 0;
	guard(spinlock_irqsave)(&bt->rx_lock);
	return bt->receive && !kfifo_is_empty(&bt->fifo) &&
	       time_after(jiffies, bt->last_progress + HZ);
}
EXPORT_SYMBOL(mtk_btif_rxd_be_blocked_flag_get);

bool mtk_wcn_btif_parser_wmt_evt(unsigned long id, const char *str, unsigned int len)
{
	unsigned int tail, size, pos, first;
	struct btif *bt;

	guard(mutex)(&bus);
	bt = btif_lookup(id);
	if (!bt || !str || !len)
		return false;
	/* The bus lock pins the consumer pointer. The producer can append,
	 * but never overwrites this snapshot while we search across wrap.
	 */
	scoped_guard(spinlock_irqsave, &bt->rx_lock) {
		size = kfifo_len(&bt->fifo);
		if (len > size || !kfifo_out_linear(&bt->fifo, &tail, size))
			return false;
	}
	for (pos = 0; pos <= size - len; pos++) {
		first = min_t(unsigned int, SZ_64K - tail, len);
		if (!memcmp(bt->storage + tail, str, first) &&
		    !memcmp(bt->storage, str + first, len - first))
			return true;
		tail = (tail + 1) & (SZ_64K - 1);
	}
	return false;
}
EXPORT_SYMBOL(mtk_wcn_btif_parser_wmt_evt);

/* Preserve the vendor entry point without exposing packet or MMIO dumps. */
int mtk_wcn_btif_dbg_ctrl(unsigned long id, enum _ENUM_BTIF_DBG_ID_ flag)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(mtk_wcn_btif_dbg_ctrl);

static int btif_suspend(struct device *dev)
{
	struct btif *bt = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&bus);
	if (!bt->id)
		return 0;
	if (bt->state != BTIF_IDLE || !kfifo_is_empty(&bt->fifo))
		return -EBUSY;
	ret = btif_stop(bt);
	if (!ret) {
		bt->state = BTIF_SUSPENDED;
	} else if (bt->state == BTIF_OFF) {
		/* A failed suspend gets no resume callback. */
		int err = btif_start(bt);

		if (!err)
			err = btif_idle(bt);
		if (err)
			dev_err(dev, "failed to restore BTIF after suspend error: %d\n", err);
	}
	return ret;
}

static int btif_resume(struct device *dev)
{
	struct btif *bt = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&bus);
	if (bt->state != BTIF_SUSPENDED || !bt->id)
		return 0;
	ret = btif_start(bt);
	return ret ?: btif_idle(bt);
}

static DEFINE_SIMPLE_DEV_PM_OPS(btif_pm, btif_suspend, btif_resume);

static int btif_dma_probe(struct platform_device *pdev, struct btif_dma *dma,
			  unsigned int index, irq_handler_t handler, const char *name)
{
	struct device *dev = &pdev->dev;

	dma->base = devm_platform_ioremap_resource(pdev, index);
	if (IS_ERR(dma->base))
		return PTR_ERR(dma->base);
	dma->irq = platform_get_irq(pdev, index);
	if (dma->irq < 0)
		return dma->irq;
	dma->buf = dmam_alloc_coherent(dev, VFF_SIZE, &dma->addr, GFP_KERNEL);
	if (!dma->buf)
		return -ENOMEM;
	return devm_request_irq(dev, dma->irq, handler, IRQF_NO_AUTOEN,
				name, platform_get_drvdata(pdev));
}

static int btif_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct btif *bt;
	int ret;

	if (!of_device_is_compatible(dev->of_node, "mediatek,btif"))
		return -ENODEV;
	bt = devm_kzalloc(dev, sizeof(*bt), GFP_KERNEL);
	if (!bt)
		return -ENOMEM;
	platform_set_drvdata(pdev, bt);
	bt->dev = dev;
	bt->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(bt->base))
		return PTR_ERR(bt->base);
	/* SPI 202 is the controller's PIO interrupt. As in the Rely DMA
	 * configuration it stays masked at the GIC. Only SPIs 190/191
	 * service data, via the Linux IRQs mapped from resources 1 and 2.
	 */
	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;
	bt->clks[0].id = "btifc";
	bt->clks[1].id = "apdmac";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(bt->clks), bt->clks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get BTIF clocks\n");
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	ret = btif_dma_probe(pdev, &bt->tx, 1, btif_tx_irq, "btif-tx");
	if (ret)
		return dev_err_probe(dev, ret, "cannot acquire TX DMA\n");
	ret = btif_dma_probe(pdev, &bt->rx, 2, btif_rx_irq, "btif-rx");
	if (ret)
		return dev_err_probe(dev, ret, "cannot acquire RX DMA\n");
	bt->storage = devm_kmalloc(dev, SZ_64K, GFP_KERNEL);
	if (!bt->storage)
		return -ENOMEM;
	ret = kfifo_init(&bt->fifo, bt->storage, SZ_64K);
	if (ret)
		return ret;
	spin_lock_init(&bt->rx_lock);
	init_waitqueue_head(&bt->wait);

	guard(mutex)(&bus);
	if (controller)
		return -EBUSY;
	bt->thread = kthread_run(btif_rx_thread, bt, "btif_rxd");
	if (IS_ERR(bt->thread))
		return PTR_ERR(bt->thread);
	controller = bt;
	return 0;
}

static void btif_remove(struct platform_device *pdev)
{
	struct btif *bt = platform_get_drvdata(pdev);

	scoped_guard(mutex, &delivery) {
		guard(mutex)(&bus);
		controller = NULL;
		if (btif_close(bt))
			dev_err(bt->dev, "failed to quiesce BTIF DMA\n");
	}
	kthread_stop(bt->thread);
}

static const struct of_device_id btif_match[] = {
	{ .compatible = "mediatek,btif" },
	{}
};

static struct platform_driver btif_driver = {
	.probe = btif_probe,
	.remove = btif_remove,
	.shutdown = btif_remove,
	.driver = {
		.name = "mt6877-btif",
		.of_match_table = btif_match,
		.pm = pm_sleep_ptr(&btif_pm),
		.suppress_bind_attrs = true,
	},
};

static int __init btif_init(void)
{
	struct device_node *np;

	for_each_matching_node(np, btif_match) {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return platform_driver_register(&btif_driver);
		}
	}
	return 0;
}
subsys_initcall(btif_init);

MODULE_LICENSE("GPL");
