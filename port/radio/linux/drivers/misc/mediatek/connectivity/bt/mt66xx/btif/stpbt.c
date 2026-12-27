// SPDX-License-Identifier: GPL-2.0
/* Android H4 endpoint for the MT6877 integrated controller. Protocol and
 * bring-up order derived from the MediaTek Rely mt66xx BTIF driver.
 * Copyright (c) 2019 MediaTek Inc.
 */
#include <linux/cdev.h>
#include <linux/cleanup.h>
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/uio.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "conn_power_throttling.h"
#include "connfem_api.h"
#include "conninfra.h"
#include "connsys_debug_utility.h"
#include "mtk_btif_exp.h"
#include "mtk_disp_notify.h"
#include "stpbt_hw.h"

#define STPBT_DEV MKDEV(192, 0)
#define STPBT_INTTRX _IOW(0xb0, 5, void *)
#define H4_CMD 1
#define H4_ACL 2
#define H4_SCO 3
#define H4_EVT 4
#define H4_ISO 5
#define OP_WMT 0xfc6f
#define OP_TX_POWER 0xfc2d
#define OP_THERMAL 0xfd91
#define WMT_FUNCTION 0x06
#define WMT_CAL 0x14
#define WMT_ANT 0x55
#define WMT_SYSTEM 0xf0
#define WMT_MAX_PAYLOAD 251
#define ACTIVE_MS 32

enum { WAKE_IRQ, FW_IRQ, BUS_IRQ, STPBT_IRQ_COUNT };
enum { FAULT = STPBT_IRQ_COUNT, CHANGE_POWER, CHANGE_SCREEN, CHANGE_TIME, TX_READY };
enum link_state { LINK_OFF, LINK_IDLE, LINK_FW, LINK_HOST };

static struct cdev stpbt_cdev;
static struct device *bt_dev;
static struct wakeup_source *bus_ws, *rx_ws;
static int irqs[STPBT_IRQ_COUNT];
static unsigned long armed, pending;
static bool ready, opened, resetting, screen_on = true;
static bool vote_pending;
static unsigned int generation;
static enum link_state link;
static unsigned long idle_deadline;
static unsigned long btif;
static int level;
static s8 max_dbm, min_dbm, low_dbm, requested_dbm;
static bool limits_valid;

/* Never hold link_lock across conninfra_pwr_{on,off}: they may wait for
 * our pre-calibration callbacks. RX must run while a command holds link_lock.
 * Only reply matching takes reply_lock, never bulk H4 stream processing.
 */
static DEFINE_MUTEX(session_lock);
static DEFINE_MUTEX(link_lock);
static DEFINE_MUTEX(read_lock);
static DEFINE_MUTEX(write_lock);
static DEFINE_SPINLOCK(reply_lock);
static DECLARE_WAIT_QUEUE_HEAD(read_wait);
static DECLARE_WAIT_QUEUE_HEAD(write_wait);
static DEFINE_KFIFO(rx_fifo, u8, 65536);
static DECLARE_COMPLETION(reply_ready);
static u16 expected_op;
static u8 expected_wmt, reply[3 + U8_MAX];
static unsigned int reply_len;
static u8 rx[BTIF_MAX_LEN_PER_PKT];
static unsigned int rx_len;

/* One producer under write_lock, one consumer under link_lock. Keep a
 * partially written frame private until its length and opcode are known.
 */
struct tx_frame {
	u16 len;
	u8 data[BTIF_MAX_LEN_PER_PKT];
};
static struct tx_frame queue[8];
static unsigned int head, tail, tx_len;
static const u8 hw_error[] = { H4_EVT, 0x10, 1, 0 };
static unsigned int error_pos;
static bool disconnected, report_error;

static void event_work(struct work_struct *work);
static void idle_work(struct work_struct *work);
static DECLARE_WORK(events, event_work);
static DECLARE_DELAYED_WORK(idle, idle_work);

static void post_event(int event)
{
	set_bit(event, &pending);
	schedule_work(&events);
}

static void arm_irq(int n)
{
	if (!test_and_set_bit(n, &armed))
		enable_irq(irqs[n]);
}

static void mask_irq(int n)
{
	if (test_and_clear_bit(n, &armed))
		disable_irq_nosync(irqs[n]);
}

static irqreturn_t bt_irq(int irq, void *data)
{
	int n = (int *)data - irqs;

	mask_irq(n);
	__pm_wakeup_event(rx_ws, 100);
	post_event(n);
	return IRQ_HANDLED;
}

static void delay_idle(void)
{
	idle_deadline = jiffies + msecs_to_jiffies(ACTIVE_MS);
	mod_delayed_work(system_percpu_wq, &idle, msecs_to_jiffies(ACTIVE_MS));
}

static int wake_bus(void)
{
	int ret;

	if (link == LINK_OFF)
		return -ENODEV;
	if (link != LINK_HOST) {
		mask_irq(WAKE_IRQ);
		__pm_stay_awake(bus_ws);
		if (link == LINK_IDLE && mtk_wcn_btif_dpidle_ctrl(btif, BTIF_DPIDLE_DISABLE))
			return -EIO;
		link = LINK_FW;
		ret = stpbt_fw_own(false);
		if (ret)
			return ret;
		link = LINK_HOST;
	}
	delay_idle();
	return 0;
}

static void idle_work(struct work_struct *work)
{
	unsigned long now;
	int done;

	mutex_lock(&link_lock);
	now = jiffies;
	if (link == LINK_OFF || link == LINK_IDLE)
		goto out;
	if (time_before(now, idle_deadline)) {
		mod_delayed_work(system_percpu_wq, &idle, idle_deadline - now);
		goto out;
	}
	if (link == LINK_HOST) {
		done = mtk_btif_is_tx_complete(btif);
		if (!done && time_before(now, idle_deadline + 2 * HZ)) {
			mod_delayed_work(system_percpu_wq, &idle, msecs_to_jiffies(5));
			goto out;
		}
		if (done <= 0 || stpbt_fw_own(true))
			goto fault;
		link = LINK_FW;
		arm_irq(WAKE_IRQ);
		delay_idle();
	} else {
		int ret;

		if (test_bit(WAKE_IRQ, &pending))
			goto out;
		ret = mtk_wcn_btif_dpidle_ctrl(btif, BTIF_DPIDLE_ENABLE);
		if (ret == -EBUSY && time_before(now, idle_deadline + 2 * HZ)) {
			mod_delayed_work(system_percpu_wq, &idle, msecs_to_jiffies(5));
			goto out;
		}
		if (ret)
			goto fault;
		link = LINK_IDLE;
		__pm_relax(bus_ws);
	}
	goto out;
fault:
	post_event(FAULT);
out:
	mutex_unlock(&link_lock);
}

/* BTIF delivers arbitrary parts of one or more H4 frames. */
static int frame_size(const u8 *p, unsigned int len, bool output)
{
	switch (p[0]) {
	case H4_CMD:
		if (!output)
			return -EPROTO;
		fallthrough;
	case H4_SCO:
		return len < 4 ? 4 : 4 + p[3];
	case H4_EVT:
		if (output)
			return -EPROTO;
		return len < 3 ? 3 : 3 + p[2];
	case H4_ACL:
		return len < 5 ? 5 : 5 + get_unaligned_le16(p + 3);
	case H4_ISO:
		return len < 5 ? 5 : 5 + (get_unaligned_le16(p + 3) & 0x3fff);
	default:
		return -EPROTO;
	}
}

static bool internal_event(void)
{
	if (rx[0] != H4_EVT)
		return false;
	guard(spinlock_irqsave)(&reply_lock);
	if (rx[1] == 0xe4) {
		if (rx_len < 7 || rx[3] != 2 || expected_op != OP_WMT || rx[4] != expected_wmt)
			return true;
	} else if (rx[1] == 0x0e && rx_len >= 6) {
		u16 op = get_unaligned_le16(rx + 4);

		if (op != OP_THERMAL && op != OP_TX_POWER)
			return false;
		if (op != expected_op)
			return true;
	} else {
		return false;
	}
	memcpy(reply, rx, rx_len);
	reply_len = rx_len;
	expected_op = 0;
	complete(&reply_ready);
	return true;
}

static void receive_frame(void)
{
	if (internal_event())
		return;
	if (rx[0] == H4_ACL) {
		u16 handle = get_unaligned_le16(rx + 1);

		/* Do not expose firmware crash or Picus streams as ACL data. */
		if (handle == 0xfc6f) {
			post_event(FAULT);
			return;
		}
		if (handle == 0x05ff || handle == 0x05fe)
			return;
	}
	if (kfifo_avail(&rx_fifo) < rx_len) {
		post_event(FAULT);
		return;
	}
	kfifo_in(&rx_fifo, rx, rx_len);
	wake_up_interruptible(&read_wait);
}

static int receive_data(unsigned char *buf, unsigned int len)
{
	int size;

	/* BTIF serializes delivery and synchronizes close with this callback. */
	__pm_wakeup_event(rx_ws, 100);
	while (len) {
		unsigned int n;

		size = rx_len ? frame_size(rx, rx_len, false) : 1;
		n = min_t(unsigned int, len, size - rx_len);
		memcpy(rx + rx_len, buf, n);
		rx_len += n;
		buf += n;
		len -= n;
		size = frame_size(rx, rx_len, false);
		if (size < 0 || size > BTIF_MAX_LEN_PER_PKT) {
			rx_len = 0;
			post_event(FAULT);
			break;
		}
		if (rx_len == size) {
			receive_frame();
			rx_len = 0;
		}
	}
	return 0;
}

static int send_frame(const u8 *data, unsigned int len)
{
	int n, ret = wake_bus();
	unsigned long until = jiffies + 2 * HZ;

	if (ret)
		goto fail;
	while (len) {
		n = mtk_wcn_btif_write(btif, data, len);
		if (n < 0 || n > len) {
			ret = -EIO;
			goto fail;
		}
		data += n;
		len -= n;
		if (!len)
			break;
		if (time_after_eq(jiffies, until)) {
			ret = -ETIMEDOUT;
			goto fail;
		}
		usleep_range(5000, 5500);
	}
	return 0;
fail:
	post_event(FAULT);
	return ret;
}

/* Only one command may intercept an event. The match is armed before TX
 * and removed under rx_lock even on error or timeout.
 */
static int transact(const u8 *cmd, unsigned int len)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&reply_lock, flags);
	reinit_completion(&reply_ready);
	expected_op = get_unaligned_le16(cmd + 1);
	if (expected_op == OP_WMT)
		expected_wmt = cmd[5];
	spin_unlock_irqrestore(&reply_lock, flags);
	ret = send_frame(cmd, len);
	if (!ret && !wait_for_completion_timeout(&reply_ready, 2 * HZ)) {
		ret = -ETIMEDOUT;
		post_event(FAULT);
	}
	spin_lock_irqsave(&reply_lock, flags);
	expected_op = 0;
	spin_unlock_irqrestore(&reply_lock, flags);
	return ret;
}

static int wmt(u8 opcode, const u8 *params, size_t len)
{
	u8 cmd[8 + WMT_MAX_PAYLOAD] = { H4_CMD, 0x6f, 0xfc, 0, 1, opcode };
	int ret;

	if (len > WMT_MAX_PAYLOAD)
		return -EMSGSIZE;
	cmd[3] = len + 4;
	put_unaligned_le16(len, cmd + 6);
	memcpy(cmd + 8, params, len);
	ret = transact(cmd, len + 8);
	if (ret)
		return ret;
	if (get_unaligned_le16(reply + 5) != reply_len - 7)
		return -EPROTO;
	switch (opcode) {
	case WMT_FUNCTION:
		if (reply_len != 8)
			return -EPROTO;
		return reply[7] ? -EIO : 0;
	case WMT_CAL:
		if (reply_len != 19 || reply[8] != params[0])
			return -EPROTO;
		return reply[7] ? -EIO : 0;
	default:
		if (reply_len != 9 || reply[7] != params[0])
			return -EPROTO;
		return reply[8] ? -EIO : 0;
	}
}

static int function_ctrl(bool on)
{
	u8 params[] = { 0, on };

	return wmt(WMT_FUNCTION, params, sizeof(params));
}

static int send_fem(void)
{
	struct connfem_epaelna_fem_info fem;
	struct connfem_epaelna_pin_info pins;
	struct connfem_epaelna_flags_bt flags = {};
	struct connfem_part *bt = &fem.part[CONNFEM_PORT_BT];
	u8 data[9 + 3 * CONNFEM_EPAELNA_PIN_COUNT] = { 1 };
	int i, n = 6, ret;

	if (!connfem_is_available(CONNFEM_TYPE_EPAELNA))
		return 0;
	ret = connfem_epaelna_get_fem_info(&fem);
	if (ret || (!bt->vid && !bt->pid))
		return ret;
	ret = connfem_epaelna_get_pin_info(&pins);
	if (ret)
		return ret;
	if (pins.count > ARRAY_SIZE(pins.pin))
		return -ERANGE;
	/* Flags are optional; the no-flag board routing is bypass. */
	ret = connfem_epaelna_get_flags(CONNFEM_SUBSYS_BT, &flags);
	if (ret && ret != -EINVAL)
		return ret;
	put_unaligned_le32(fem.id, data + 1);
	data[5] = pins.count;
	for (i = 0; i < pins.count; i++) {
		data[n++] = pins.pin[i].antsel;
		data[n++] = pins.pin[i].fem;
		data[n++] = pins.pin[i].polarity;
	}
	data[n++] = flags.epa_elna ? 3 : flags.epa ? 2 : flags.elna ? 1 : 0;
	data[n++] = bt->vid;
	data[n++] = bt->pid;
	return wmt(WMT_ANT, data, n);
}

static int send_antenna(void)
{
	static const char tag[] = "[driver_antenna][6877] ";
	const struct firmware *fw;
	const char *p, *end;
	char line[160], *rest, *token;
	u8 data[3 + 25] = {};
	unsigned int n;
	int ret;

	ret = firmware_request_nowarn(&fw, "BT_FW.cfg", bt_dev);
	if (ret)
		return ret == -ENOENT ? 0 : ret;
	if (fw->size > SZ_64K) {
		ret = -E2BIG;
		goto out;
	}
	p = strnstr((const char *)fw->data, tag, fw->size);
	if (!p)
		goto out;
	p += sizeof(tag) - 1;
	end = (const char *)fw->data + fw->size;
	n = 0;
	while (p < end && *p != '\r' && *p != '\n' && *p != '#') {
		if (n == sizeof(line) - 1) {
			ret = -E2BIG;
			goto out;
		}
		line[n++] = *p++;
	}
	line[n] = 0;
	rest = line;
	n = 1;
	while ((token = strsep(&rest, " \t"))) {
		if (!*token)
			continue;
		if (n >= sizeof(data) || kstrtou8(token, 16, &data[n])) {
			ret = -EINVAL;
			goto out;
		}
		n++;
	}
	if (n < 3 || data[2] != n - 3)
		ret = -EINVAL;
	else
		ret = wmt(WMT_ANT, data, n);
out:
	release_firmware(fw);
	return ret;
}

static int send_time(void)
{
	u8 data[9] = { 2 };
	u32 sec, usec;

	connsys_log_get_utc_time(&sec, &usec);
	put_unaligned_le32(sec, data + 1);
	put_unaligned_le32(usec, data + 5);
	return wmt(WMT_SYSTEM, data, sizeof(data));
}

static int send_screen(void)
{
	u8 data[] = { 3, READ_ONCE(screen_on) };

	return wmt(WMT_SYSTEM, data, sizeof(data));
}

static int query_limits(void)
{
	static const u8 cmd[] = { H4_CMD, 0x2d, 0xfc, 1, 1 };
	int ret = transact(cmd, sizeof(cmd));

	if (ret)
		return ret;
	if (reply_len != 11 || reply[7] != 1)
		return -EPROTO;
	if (reply[6])
		return -EIO;
	if ((s8)reply[8] <= (s8)reply[9] || (s8)reply[10] < (s8)reply[9])
		return -ERANGE;
	max_dbm = reply[8];
	min_dbm = reply[9];
	low_dbm = reply[10];
	if (!limits_valid)
		requested_dbm = max_dbm;
	limits_valid = true;
	return 0;
}

static int apply_limit(s8 dbm)
{
	u8 cmd[] = { H4_CMD, 0x2d, 0xfc, 2, 2, 0 };
	int ret;

	if (dbm < min_dbm)
		return -ERANGE;
	cmd[5] = min(dbm, max_dbm);
	if (READ_ONCE(level) >= CONN_PWR_THR_LV_4)
		cmd[5] = min((s8)cmd[5], low_dbm);
	ret = transact(cmd, sizeof(cmd));
	if (ret)
		return ret;
	if (reply_len != 9 || reply[7] != 2)
		return -EPROTO;
	if (reply[6])
		return -EIO;
	requested_dbm = dbm;
	return 0;
}

static int update_limit(void)
{
	int ret;

	if (!limits_valid) {
		if (READ_ONCE(level) < CONN_PWR_THR_LV_4)
			return 0;
		ret = query_limits();
		if (ret)
			return ret;
	}
	return apply_limit(requested_dbm);
}

static int power_event(enum conn_pwr_event_type type, void *data)
{
	if (type != CONN_PWR_EVENT_LEVEL)
		return -EOPNOTSUPP;
	WRITE_ONCE(level, *(int *)data);
	post_event(CHANGE_POWER);
	return 0;
}

static int display_event(struct notifier_block *nb, unsigned long event, void *data)
{
	int state;

	if (event != MTK_DISP_EVENT_BLANK || !data)
		return NOTIFY_DONE;
	state = *(int *)data;
	if (state != MTK_DISP_BLANK_UNBLANK && state != MTK_DISP_BLANK_POWERDOWN)
		return NOTIFY_DONE;
	WRITE_ONCE(screen_on, state == MTK_DISP_BLANK_UNBLANK);
	post_event(CHANGE_SCREEN);
	return NOTIFY_OK;
}

static struct notifier_block display_nb = { .notifier_call = display_event };

static void time_change(void)
{
	post_event(CHANGE_TIME);
}

static int thermal_query(void)
{
	static const u8 cmd[] = { H4_CMD, 0x91, 0xfd, 0 };
	int ret = -ENODEV;

	mutex_lock(&link_lock);
	if (link != LINK_OFF) {
		ret = transact(cmd, sizeof(cmd));
		if (!ret) {
			if (reply_len != 11 || reply[6])
				ret = -EIO;
			else
				ret = get_unaligned_le32(reply + 7);
		}
	}
	mutex_unlock(&link_lock);
	return ret;
}

/* Only the local BGF/BTIF belongs to us in the pre-cal and reset paths. */
static int stop_link(bool reset)
{
	int i, ret = 0, err;

	if (link == LINK_OFF)
		return 0;
	if (!reset)
		ret = function_ctrl(false);
	cancel_delayed_work(&idle);
	for (i = 0; i < STPBT_IRQ_COUNT; i++) {
		mask_irq(i);
		synchronize_irq(irqs[i]);
		clear_bit(i, &pending);
	}
	link = LINK_OFF;
	connsys_log_irq_handler(CONN_DEBUG_TYPE_BT);
	if (mtk_wcn_btif_close(btif))
		ret = -EIO;
	clear_bit(FAULT, &pending);
	err = stpbt_hw_off();
	__pm_relax(bus_ws);
	return ret ?: err;
}

static int start_link(void)
{
	int ret;

	__pm_stay_awake(bus_ws);
	ret = stpbt_hw_on(bt_dev);
	if (ret)
		goto relax;
	INIT_KFIFO(rx_fifo);
	rx_len = 0;
	tx_len = 0;
	head = 0;
	tail = 0;
	limits_valid = false;
	ret = mtk_wcn_btif_open("CONSYS_BT", &btif);
	if (ret) {
		stpbt_hw_off();
		goto relax;
	}
	link = LINK_FW;
	if (mtk_wcn_btif_rx_cb_register(btif, receive_data) ||
	    mtk_wcn_btif_dpidle_ctrl(btif, BTIF_DPIDLE_ENABLE)) {
		ret = -EIO;
		goto stop;
	}
	link = LINK_IDLE;
	ret = stpbt_restore_cal();
	if (ret)
		goto stop;
	arm_irq(FW_IRQ);
	arm_irq(BUS_IRQ);
	ret = send_fem();
	if (!ret)
		ret = send_antenna();
	if (!ret)
		ret = function_ctrl(true);
	if (ret)
		goto stop;
	ret = send_time();
	if (!ret)
		ret = send_screen();
	if (!ret)
		ret = update_limit();
	if (!ret)
		return 0;
stop:
	stop_link(true);
	return ret;
relax:
	__pm_relax(bus_ws);
	return ret;
}

static int pre_cal_on(void)
{
	int ret = 0;

	mutex_lock(&link_lock);
	if (resetting || (opened && disconnected))
		ret = -EBUSY;
	else if (link == LINK_OFF)
		ret = start_link();
	mutex_unlock(&link_lock);
	return ret;
}

static int calibrate(void)
{
	u8 subop = 3;
	int ret = 0, result;

	mutex_lock(&link_lock);
	if (link == LINK_OFF) {
		ret = -ENODEV;
	} else if (!stpbt_has_cal()) {
		ret = wmt(WMT_CAL, &subop, 1);
		if (!ret)
			ret = stpbt_save_cal(get_unaligned_le32(reply + 9),
					     get_unaligned_le16(reply + 13),
					     get_unaligned_le32(reply + 15));
	}
	if (!opened || link == LINK_OFF) {
		if (stop_link(false))
			ret = -EIO;
		result = ret ? CONNINFRA_CB_RET_CAL_FAIL_POWER_OFF :
			       CONNINFRA_CB_RET_CAL_PASS_POWER_OFF;
	} else {
		result = ret ? CONNINFRA_CB_RET_CAL_FAIL_POWER_ON :
			       CONNINFRA_CB_RET_CAL_PASS_POWER_ON;
	}
	mutex_unlock(&link_lock);
	return result;
}

static void notify_error(void)
{
	if (opened && !report_error) {
		WRITE_ONCE(report_error, true);
		wake_up_interruptible(&read_wait);
		wake_up_interruptible(&write_wait);
	}
}

static int before_reset(enum consys_drv_type who, char *reason)
{
	int ret;

	mutex_lock(&link_lock);
	resetting = true;
	generation++;
	if (opened)
		WRITE_ONCE(disconnected, true);
	ret = stop_link(true);
	mutex_unlock(&link_lock);
	return ret;
}

/* Conninfra snapshots active votes before pre-reset and restores them
 * before post-reset. A close in that interval cannot drop its vote yet.
 */
static int drop_vote(void)
{
	int ret = conninfra_pwr_off(CONNDRV_TYPE_BT);

	vote_pending = ret == CONNINFRA_ERR_RST_ONGOING;
	return vote_pending ? 0 : ret;
}

static void release_vote(struct work_struct *work)
{
	mutex_lock(&session_lock);
	if (vote_pending && drop_vote())
		dev_err(bt_dev, "failed to release BT power after reset\n");
	mutex_unlock(&session_lock);
}

static DECLARE_WORK(vote_work, release_vote);

static int after_reset(void)
{
	mutex_lock(&link_lock);
	resetting = false;
	notify_error();
	mutex_unlock(&link_lock);
	schedule_work(&vote_work);
	return 0;
}

static struct sub_drv_ops_cb bt_ops = {
	.rst_cb = {
		.pre_whole_chip_rst = before_reset,
		.post_whole_chip_rst = after_reset,
	},
	.pre_cal_cb = {
		.pwr_on_cb = pre_cal_on,
		.do_cal_cb = calibrate,
	},
	.thermal_qry = thermal_query,
	.time_change_notify = time_change,
};

static bool tx_space(void)
{
	return READ_ONCE(head) - smp_load_acquire(&tail) < ARRAY_SIZE(queue);
}

static int drain_tx(void)
{
	unsigned int end = smp_load_acquire(&head);

	while (tail != end) {
		struct tx_frame *frame = &queue[tail % ARRAY_SIZE(queue)];
		int ret = send_frame(frame->data, frame->len);

		if (ret)
			return ret;
		smp_store_release(&tail, tail + 1);
		wake_up_interruptible(&write_wait);
	}
	return 0;
}

static void event_work(struct work_struct *work)
{
	unsigned long bits;
	int ret = 0;

	mutex_lock(&link_lock);
	bits = xchg(&pending, 0UL);
	if (link == LINK_OFF)
		goto out;
	if (bits & BIT(BUS_IRQ)) {
		if (conninfra_is_bus_hang() > 0)
			goto whole_reset;
		goto local_reset;
	}
	if (bits & BIT(FW_IRQ)) {
		ret = stpbt_sw_irq();
		if (ret == -ECONNRESET)
			goto local_reset;
		if (ret < 0)
			goto whole_reset;
		if (ret)
			connsys_log_irq_handler(CONN_DEBUG_TYPE_BT);
		arm_irq(FW_IRQ);
	}
	if (bits & BIT(FAULT))
		goto local_reset;
	if ((bits & BIT(WAKE_IRQ)) && wake_bus())
		goto local_reset;
	if ((bits & BIT(CHANGE_POWER)) && update_limit())
		goto local_reset;
	if ((bits & BIT(CHANGE_SCREEN)) && send_screen())
		goto local_reset;
	if ((bits & BIT(CHANGE_TIME)) && send_time())
		goto local_reset;
	if ((bits & BIT(TX_READY)) && drain_tx())
		goto local_reset;
	goto out;
whole_reset:
	if (conninfra_trigger_whole_chip_rst(CONNDRV_TYPE_BT, "BT firmware or bus fault") >= 0)
		goto out;
local_reset:
	if (opened)
		WRITE_ONCE(disconnected, true);
	if (stop_link(true))
		dev_err(bt_dev, "BGF recovery shutdown failed\n");
	notify_error();
out:
	mutex_unlock(&link_lock);
}

static int bt_open(struct inode *inode, struct file *file)
{
	enum conn_pwr_low_battery_level initial = CONN_PWR_THR_LV_0;
	unsigned int seq;
	int ret;

	if (!smp_load_acquire(&ready))
		return -ENODEV;
	ret = stream_open(inode, file);
	if (ret)
		return ret;
	mutex_lock(&session_lock);
	mutex_lock(&link_lock);
	if (opened || resetting || vote_pending) {
		mutex_unlock(&link_lock);
		ret = -EBUSY;
		goto out;
	}
	seq = generation;
	mutex_unlock(&link_lock);
	ret = conn_pwr_drv_pre_on(CONN_PWR_DRV_BT, &initial);
	if (ret)
		goto post;
	WRITE_ONCE(level, initial);
	ret = conninfra_pwr_on(CONNDRV_TYPE_BT);
	if (ret) {
		ret = -EIO;
		goto post;
	}
	mutex_lock(&link_lock);
	if (seq != generation || resetting || link != LINK_OFF) {
		ret = -EBUSY;
	} else {
		ret = start_link();
		if (!ret) {
			opened = true;
			disconnected = false;
			report_error = false;
			error_pos = 0;
		}
	}
	mutex_unlock(&link_lock);
	if (!ret)
		goto out;
	if (drop_vote())
		dev_err(bt_dev, "failed to release BT power after open failure\n");
post:
	conn_pwr_drv_post_off(CONN_PWR_DRV_BT);
out:
	mutex_unlock(&session_lock);
	return ret;
}

static int bt_release(struct inode *inode, struct file *file)
{
	int ret, err;

	mutex_lock(&session_lock);
	mutex_lock(&link_lock);
	opened = false;
	ret = link == LINK_OFF ? 0 : drain_tx();
	err = stop_link(ret != 0);
	if (!ret)
		ret = err;
	mutex_unlock(&link_lock);
	if (drop_vote())
		ret = -EIO;
	err = conn_pwr_drv_post_off(CONN_PWR_DRV_BT);
	mutex_unlock(&session_lock);
	return ret ?: err;
}

static bool readable(void)
{
	if (READ_ONCE(disconnected))
		return READ_ONCE(report_error) && READ_ONCE(error_pos) < sizeof(hw_error);
	return !kfifo_is_empty(&rx_fifo);
}

static ssize_t bt_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
	unsigned int copied = 0;
	int ret;

	if (!len)
		return 0;
	ret = mutex_lock_interruptible(&read_lock);
	if (ret)
		return ret;
	for (;;) {
		if (READ_ONCE(disconnected)) {
			if (READ_ONCE(report_error) && error_pos < sizeof(hw_error)) {
				len = min(len, sizeof(hw_error) - error_pos);
				copied = len - copy_to_user(buf, hw_error + error_pos, len);
				WRITE_ONCE(error_pos, error_pos + copied);
				ret = copied ? 0 : -EFAULT;
				break;
			}
		} else if (!kfifo_is_empty(&rx_fifo)) {
			ret = kfifo_to_user(&rx_fifo, buf, min_t(size_t, len, sizeof(rx)), &copied);
			break;
		}
		if (file->f_flags & O_NONBLOCK) {
			ret = READ_ONCE(disconnected) ? -EIO : -EAGAIN;
			break;
		}
		ret = wait_event_interruptible(read_wait, readable());
		if (ret)
			break;
	}
	mutex_unlock(&read_lock);
	return copied ? (ssize_t)copied : ret;
}

static __poll_t bt_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	poll_wait(file, &read_wait, wait);
	poll_wait(file, &write_wait, wait);
	if (readable())
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!READ_ONCE(disconnected) && tx_space())
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static int queue_frame(struct tx_frame *frame)
{
	const u8 *tx = frame->data;
	u16 op;

	if (tx[0] == H4_CMD) {
		op = get_unaligned_le16(tx + 1);
		/* WMT, register access, firmware logs, test modes and control
		 * transactions are not part of the Android data path.
		 */
		if (op == OP_WMT || op == OP_TX_POWER || op == OP_THERMAL ||
		    op == 0xfcd0 || op == 0xfcd1 || op == 0xfc5d || op == 0xfd5b ||
		    (op >> 10) == 6 || (op >= 0x201d && op <= 0x201f) ||
		    op == 0x2033 || op == 0x2034 || op == 0x204f || op == 0x2050 ||
		    (op >= 0x2070 && op <= 0x2073) || op == 0x207b ||
		    op == 0x2095 || op == 0x2096)
			return -EPERM;
	} else if (tx[0] == H4_ACL && get_unaligned_le16(tx + 1) == OP_WMT) {
		return -EPERM;
	}
	if (READ_ONCE(disconnected))
		return -EIO;
	frame->len = tx_len;
	smp_store_release(&head, head + 1);
	post_event(TX_READY);
	return 0;
}

static ssize_t bt_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	size_t count = min_t(size_t, iov_iter_count(from), BTIF_MAX_LEN_PER_PKT);
	size_t left = count, sent = 0;
	int ret;

	if (!count)
		return 0;
	if (iocb->ki_filp->f_flags & O_NONBLOCK) {
		if (!mutex_trylock(&write_lock))
			return -EAGAIN;
	} else if (mutex_lock_interruptible(&write_lock)) {
		return -ERESTARTSYS;
	}
	if (READ_ONCE(disconnected)) {
		ret = -EIO;
		goto out;
	}
	while (left) {
		struct tx_frame *frame = &queue[head % ARRAY_SIZE(queue)];
		u8 *tx = frame->data;
		int size;
		size_t n;

		if (!tx_space()) {
			if (sent || (iocb->ki_filp->f_flags & O_NONBLOCK)) {
				ret = -EAGAIN;
				goto out;
			}
			ret = wait_event_interruptible(write_wait,
					tx_space() || READ_ONCE(disconnected));
			if (ret)
				goto out;
			if (READ_ONCE(disconnected)) {
				ret = -EIO;
				goto out;
			}
		}
		size = tx_len ? frame_size(tx, tx_len, true) : 1;
		n = min_t(size_t, left, size - tx_len);
		if (!copy_from_iter_full(tx + tx_len, n, from)) {
			ret = -EFAULT;
			goto discard;
		}
		tx_len += n;
		left -= n;
		size = frame_size(tx, tx_len, true);
		if (size < 0 || size > BTIF_MAX_LEN_PER_PKT) {
			ret = size < 0 ? size : -EMSGSIZE;
			goto discard;
		}
		if (tx_len == size) {
			ret = queue_frame(frame);
			tx_len = 0;
			if (ret)
				goto out;
			sent = count - left;
		}
	}
	ret = count;
	goto out;
discard:
	tx_len = 0;
out:
	mutex_unlock(&write_lock);
	return ret < 0 && sent ? (ssize_t)sent : ret;
}

static long bt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	u8 data[128];
	int ret;

	if (cmd != STPBT_INTTRX && cmd != _IOW(0xb0, 5, u32))
		return -ENOTTY;
	if (copy_from_user(data, user, sizeof(data)))
		return -EFAULT;
	if (data[0] != H4_CMD || get_unaligned_le16(data + 1) != OP_TX_POWER ||
	    !((data[3] == 1 && data[4] == 1) || (data[3] == 2 && data[4] == 2)))
		return -EINVAL;
	mutex_lock(&link_lock);
	if (disconnected || link == LINK_OFF) {
		ret = -EIO;
	} else {
		ret = data[4] == 1 || !limits_valid ? query_limits() : 0;
		if (!ret && data[4] == 2)
			ret = apply_limit((s8)data[5]);
		if (!ret) {
			memset(data, 0, sizeof(data));
			memcpy(data, reply, reply_len);
		}
	}
	mutex_unlock(&link_lock);
	if (!ret && copy_to_user(user, data, sizeof(data)))
		return -EFAULT;
	return ret;
}

static const struct file_operations stpbt_fops = {
	.owner = THIS_MODULE,
	.open = bt_open,
	.release = bt_release,
	.read = bt_read,
	.write_iter = bt_write_iter,
	.poll = bt_poll,
	.unlocked_ioctl = bt_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

int mtk_wcn_stpbt_drv_init(void);
int mtk_wcn_stpbt_drv_init(void)
{
	static const char * const names[] = { "BTIF_WAKEUP_IRQ", "BGF_SW_IRQ", "BUS_SW_IRQ" };
	struct device_node *node;
	struct class *cls;
	int i, ret;

	node = of_find_compatible_node(NULL, NULL, "mediatek,bt");
	if (!node || !of_device_is_available(node)) {
		of_node_put(node);
		return -ENODEV;
	}
	ret = stpbt_hw_map(node);
	if (ret)
		goto put_node;
	for (i = 0; i < STPBT_IRQ_COUNT; i++) {
		irqs[i] = of_irq_get(node, i);
		if (irqs[i] <= 0) {
			ret = irqs[i] ?: -EINVAL;
			goto free_irqs;
		}
		ret = request_irq(irqs[i], bt_irq, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN,
				  names[i], &irqs[i]);
		if (ret)
			goto free_irqs;
		ret = enable_irq_wake(irqs[i]);
		if (ret) {
			free_irq(irqs[i], &irqs[i]);
			goto free_irqs;
		}
	}
	ret = register_chrdev_region(STPBT_DEV, 1, "mtk_bt_chrdev");
	if (ret)
		goto free_irqs;
	cls = class_create("stpbt");
	if (IS_ERR(cls)) {
		ret = PTR_ERR(cls);
		goto unregister;
	}
	cdev_init(&stpbt_cdev, &stpbt_fops);
	ret = cdev_add(&stpbt_cdev, STPBT_DEV, 1);
	if (ret)
		goto destroy_class;
	bt_dev = device_create(cls, NULL, STPBT_DEV, NULL, "stpbt");
	if (IS_ERR(bt_dev)) {
		ret = PTR_ERR(bt_dev);
		goto del_cdev;
	}
	bus_ws = wakeup_source_register(bt_dev, "stpbt_bus");
	rx_ws = wakeup_source_register(bt_dev, "stpbt_rx");
	if (!bus_ws || !rx_ws) {
		ret = -ENOMEM;
		goto free_ws;
	}
	ret = connsys_log_init(CONN_DEBUG_TYPE_BT);
	if (ret)
		goto free_ws;
	ret = mtk_disp_notifier_register("btmtk_disp_notifier", &display_nb);
	if (ret)
		goto deinit_log;
	ret = conn_pwr_register_event_cb(CONN_PWR_DRV_BT, power_event);
	if (ret)
		goto unregister_display;
	/* Register last: this can start joint Wi-Fi/BT pre-calibration. */
	ret = conninfra_sub_drv_ops_register(CONNDRV_TYPE_BT, &bt_ops);
	if (ret)
		goto unregister_power;
	smp_store_release(&ready, true);
	of_node_put(node);
	return 0;

unregister_power:
	conn_pwr_register_event_cb(CONN_PWR_DRV_BT, NULL);
unregister_display:
	mtk_disp_notifier_unregister(&display_nb);
	cancel_work_sync(&events);
deinit_log:
	connsys_log_deinit(CONN_DEBUG_TYPE_BT);
free_ws:
	wakeup_source_unregister(rx_ws);
	wakeup_source_unregister(bus_ws);
	device_destroy(cls, STPBT_DEV);
del_cdev:
	cdev_del(&stpbt_cdev);
destroy_class:
	class_destroy(cls);
unregister:
	unregister_chrdev_region(STPBT_DEV, 1);
free_irqs:
	while (i--) {
		disable_irq_wake(irqs[i]);
		free_irq(irqs[i], &irqs[i]);
	}
	stpbt_hw_unmap();
put_node:
	of_node_put(node);
	return ret;
}
