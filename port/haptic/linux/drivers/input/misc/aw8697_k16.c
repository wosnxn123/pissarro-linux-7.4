// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Xiaomi K16 Awinic LRA. Register sequences, FF protocol and firmware
 * format from drivers/input/misc/aw8697_haptic_k16 in the Rely kernel.
 * Copyright (c) 2021 AWINIC Technology CO., LTD
 */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "aw8697_k16.h"

#define AW_ID		0x00
#define AW_SYSST	0x01
#define AW_SYSINT	0x02
#define AW_SYSINTM	0x03
#define AW_FIFO_AE	BIT(4)
#define AW_FIFO_AF	BIT(3)
#define AW_DONE		BIT(0)
#define AW_FAULTS	(GENMASK(7, 5) | BIT(2) | BIT(1))
#define AW_RAMADDR	0x40
#define AW_RAMDATA	0x42
#define AW97_SYSCTRL	0x04
#define AW97_STANDBY	BIT(0)
#define AW97_BOOST	BIT(1)
#define AW97_RTP	BIT(2)
#define AW927_PLAYCFG1	0x06
#define AW927_PLAYCFG3	0x08
#define AW927_BOOST	BIT(7)
#define AW927_RTP	BIT(0)
#define AW927_RTP_GO	8
#define AW927_CHIPID	0x57
#define AW927_EFCFG6	0x61

#define K16_SLOTS	32
#define K16_SYSFS	K16_SLOTS
#define K16_IDLE	(-1)
#define K16_STANDBY_MS	250

/* Xiaomi activate_mode values. Continuous drive is not exposed. */
enum k16_mode {
	K16_RAM = 0,
	K16_RTP = 2,
	K16_LOOP = 3,
};

struct k16_effect {
	const struct firmware *rtp;
	unsigned int ms;
	u8 wave;
	u8 level;
};

struct k16_regs {
	u8 ctrl, raminit, base, seq, loop, gain, go, stop, state, fifo;
};

static const struct k16_regs aw97 = {
	.ctrl = AW97_SYSCTRL, .raminit = BIT(5), .base = 0x21, .seq = 0x07,
	.loop = 0x0f, .gain = 0x39, .go = 0x05, .stop = 0, .state = 0x46,
	.fifo = 0x06,
};

static const struct k16_regs aw927 = {
	.ctrl = 0x45, .raminit = BIT(2), .base = 0x2d, .seq = 0x0a,
	.loop = 0x12, .gain = 0x07, .go = 0x09, .stop = BIT(1), .state = 0x3f,
	.fifo = 0x32,
};

struct k16 {
	struct device *dev;
	struct gpio_desc *reset;
	struct regmap *map;
	const struct k16_regs *regs;
	struct work_struct work;
	struct hrtimer timer;

	/* FF callbacks run with input's event_lock held. Never take io there.
	 * Each play, even of the same slot, supersedes the old timer and IRQ.
	 */
	spinlock_t lock;
	int requested;
	u32 serial, playing_serial;
	u8 gain;
	bool blocked;

	struct mutex control;
	struct mutex io;
	int active;
	size_t sent;
	const struct firmware *ram;
	unsigned int base;
	bool initialized;
	struct k16_effect slots[K16_SLOTS + 1];
	unsigned int duration, mode, effect_id;
};

struct k16_setting {
	u8 reg, mask, value;
};

/* K16 pissarro-mt6877.dtsi aw8697_vib_* and aw86927_vib_* tuning.
 * Keep over-current/thermal shutdown and motor protection enabled. No
 * oscillator or F0 calibration, test excitation or trim writes at probe.
 */
static const struct k16_setting aw97_init[] = {
	{ AW97_SYSCTRL, AW97_STANDBY, AW97_STANDBY },
	{ 0x20, BIT(2), BIT(2) },	/* DBGCTRL: edge IRQ */
	{ 0x2e, GENMASK(6, 5), 2 << 5 }, /* PWMDBG: 24 kHz */
	{ 0x31, 0xff, 0x30 },		/* BSTDBG1..4 */
	{ 0x32, 0xff, 0xeb },
	{ 0x33, 0xff, 0xd4 },
	{ 0x3a, GENMASK(5, 1), 0x0e << 1 },
	{ 0x4d, 0xff, 0x1a },		/* TSET */
	{ 0x5d, 0xff, 0x68 },		/* R_SPARE */
	{ 0x35, GENMASK(3, 2), 3 << 2 }, /* ANADBG: IOC 4.65 A */
	{ 0x34, GENMASK(2, 0), 5 },	/* BSTCFG: peak 3.5 A */
	{ 0x5f, BIT(5), 0 },		/* DETCTRL: shutdown */
	{ 0x2d, BIT(7), BIT(7) },	/* PWMPRC */
	{ 0x3e, BIT(7), BIT(7) },	/* PRLVL */
	{ 0x47, BIT(2), 0 },		/* manual boost */
	{ 0x66, BIT(6), BIT(6) },	/* hardware VBAT compensation */
	{ 0x74, 0xff, 0x00 },		/* BEMF thresholds */
	{ 0x75, 0xff, 0x08 },
	{ 0x76, 0xff, 0x03 },
	{ 0x77, 0xff, 0xf8 },
};

static const struct k16_setting aw927_init[] = {
	{ 0x46, GENMASK(6, 3) | BIT(0), BIT(3) | BIT(0) }, /* 24 kHz, edge, gain */
	{ 0x5b, 0xff, 0x7d },		/* TMCFG unlock */
	{ 0x47, 0xff, 0x5a },		/* SYSCTRL5 */
	{ 0x71, BIT(7), BIT(7) },	/* ANACFG12: boost skip shutdown */
	{ 0x74, BIT(7), BIT(7) },	/* ANACFG15: peak back */
	{ 0x75, BIT(4), 0 },		/* ANACFG16: 3 ns */
	{ 0x72, GENMASK(7, 4), 8 << 4 }, /* ANACFG13: peak 3.75 A */
	{ 0x5b, 0xff, 0 },		/* TMCFG lock */
	{ AW927_PLAYCFG1, 0x7f, 0x47 },
	{ AW927_PLAYCFG3, BIT(4) | BIT(2), 0 }, /* manual boost, no auto brake */
	{ 0x18, BIT(6), 0 },		/* brake boost off */
	{ 0x1c, 0xff, 0x58 },		/* brake gains */
	{ 0x21, 0xff, 0x08 },		/* brake time */
	{ 0x24, 0xff, 0x62 },		/* TSET / BEMF */
	{ 0x4e, GENMASK(2, 0), 4 },	/* DETCFG2: D2S gain */
	{ 0x4c, BIT(6), BIT(6) },	/* hardware VBAT compensation */
	/* PWMCFG1/3/4 protection settings from Linux input/misc/aw86927.c */
	{ 0x48, BIT(7), 0 },
	{ 0x4a, 0xff, 0xbf },
	{ 0x4b, 0xff, 0x32 },
};

static int k16_hw_init(struct k16 *aw)
{
	const struct k16_setting *settings;
	const struct k16_regs *regs;
	unsigned int count, i, id;
	u8 idbuf[2];
	int ret;

	/* GPIO_ACTIVE_LOW: physical high-low-high before reading either ID. */
	ret = gpiod_set_value_cansleep(aw->reset, 0);
	if (ret)
		return ret;
	usleep_range(5000, 5500);
	ret = gpiod_set_value_cansleep(aw->reset, 1);
	if (ret)
		return ret;
	usleep_range(5000, 5500);
	ret = gpiod_set_value_cansleep(aw->reset, 0);
	if (ret)
		return ret;
	usleep_range(8000, 8500);

	ret = regmap_read(aw->map, AW_ID, &id);
	if (ret)
		return ret;
	if (id == 0x97) {
		regs = &aw97;
		settings = aw97_init;
		count = ARRAY_SIZE(aw97_init);
	} else {
		ret = regmap_bulk_read(aw->map, AW927_CHIPID, idbuf, sizeof(idbuf));
		if (ret)
			return ret;
		if (k16_be16(idbuf) != 0x9270)
			return -ENODEV;
		regs = &aw927;
		settings = aw927_init;
		count = ARRAY_SIZE(aw927_init);
	}
	if (aw->regs && aw->regs != regs)
		return -ENODEV;
	ret = regmap_write(aw->map, AW_ID, 0xaa);
	if (ret)
		return ret;
	usleep_range(2000, 2500);
	if (regs == &aw927) {
		ret = regmap_read(aw->map, AW927_EFCFG6, &id);
		if (ret)
			return ret;
		if (!(id & BIT(7)))
			return -ENODEV;
	}
	ret = regmap_write(aw->map, AW_SYSINTM, 0xff);
	if (ret)
		return ret;
	for (i = 0; i < count; i++) {
		const struct k16_setting *s = &settings[i];

		if (s->mask == 0xff)
			ret = regmap_write(aw->map, s->reg, s->value);
		else
			ret = regmap_update_bits(aw->map, s->reg, s->mask, s->value);
		if (ret)
			return ret;
	}
	if (!aw->regs)
		aw->regs = regs;
	aw->initialized = true;
	return 0;
}

static void k16_reset(struct k16 *aw)
{
	if (gpiod_set_value_cansleep(aw->reset, 1))
		dev_err(aw->dev, "cannot assert reset\n");
	aw->base = 0;
	aw->initialized = false;
}

static int k16_transfer_ram(struct k16 *aw, bool verify)
{
	const struct firmware *fw = aw->ram;
	u8 buf[128];
	size_t pos, n;
	int ret;

	ret = regmap_bulk_write(aw->map, AW_RAMADDR, fw->data + 2, 2);
	if (ret)
		return ret;
	for (pos = 4; pos < fw->size; pos += n) {
		n = min(sizeof(buf), fw->size - pos);
		if (verify) {
			ret = regmap_noinc_read(aw->map, AW_RAMDATA, buf, n);
			if (!ret && memcmp(buf, fw->data + pos, n))
				return -EBADMSG;
		} else {
			ret = regmap_noinc_write(aw->map, AW_RAMDATA, fw->data + pos, n);
		}
		if (ret)
			return ret;
	}
	return 0;
}

/* /vendor may mount well after probe. Pin the verified image for resume;
 * never try to open a firmware file from an IRQ or suspend/resume path.
 */
static int k16_prepare(struct k16 *aw)
{
	const struct k16_regs *r = aw->regs;
	unsigned int base, count;
	u8 fifo[6];
	int ret;

	if (aw->base)
		return 0;
	if (!aw->ram) {
		ret = request_firmware_direct(&aw->ram, K16_RAM_FILE, aw->dev);
		if (ret)
			return ret;
	}
	base = k16_ram_base(aw->ram->data, aw->ram->size, r == &aw927);
	if (!base) {
		release_firmware(aw->ram);
		aw->ram = NULL;
		return -EBADMSG;
	}
	count = k16_fifo_config(fifo, base, r == &aw927);
	ret = aw->initialized ? 0 : k16_hw_init(aw);
	if (!ret)
		ret = regmap_set_bits(aw->map, r->ctrl, r->raminit);
	if (!ret)
		ret = regmap_bulk_write(aw->map, r->base, fifo, count);
	if (!ret)
		ret = k16_transfer_ram(aw, false);
	if (!ret)
		ret = k16_transfer_ram(aw, true);
	if (!ret)
		ret = regmap_clear_bits(aw->map, r->ctrl, r->raminit);
	if (ret)
		k16_reset(aw);
	else
		aw->base = base;
	return ret;
}

static int k16_stop(struct k16 *aw)
{
	const struct k16_regs *r = aw->regs;
	unsigned int state;
	int ret;

	if (aw->active == K16_IDLE)
		return 0;
	hrtimer_cancel(&aw->timer);
	aw->active = K16_IDLE;
	ret = regmap_write(aw->map, AW_SYSINTM, 0xff);
	if (!ret)
		ret = regmap_write(aw->map, r->go, r->stop);
	if (!ret)
		ret = regmap_read_poll_timeout(aw->map, r->state, state,
					       !(state & 0xf), 2000,
					       K16_STANDBY_MS * 1000);
	if (!ret && r == &aw97)
		ret = regmap_set_bits(aw->map, AW97_SYSCTRL, AW97_STANDBY);
	if (ret) {
		dev_err_ratelimited(aw->dev, "stop failed: %d, resetting\n", ret);
		k16_reset(aw);
	}
	return ret;
}

static int k16_refill(struct k16 *aw)
{
	const struct firmware *fw = aw->slots[aw->active].rtp;
	unsigned int status;
	size_t n;
	int ret;

	while (aw->sent < fw->size) {
		if (READ_ONCE(aw->serial) != aw->playing_serial)
			return -ECANCELED;
		ret = regmap_read(aw->map, AW_SYSST, &status);
		if (ret)
			return ret;
		if (status & AW_FAULTS)
			return -EIO;
		if (aw->sent && (status & AW_DONE))
			return -EPIPE;
		if (status & AW_FIFO_AF)
			return regmap_clear_bits(aw->map, AW_SYSINTM, AW_FIFO_AE);
		n = min_t(size_t, fw->size - aw->sent, aw->base / 4);
		ret = regmap_noinc_write(aw->map, aw->regs->fifo,
					 fw->data + aw->sent, n);
		if (ret)
			return ret;
		aw->sent += n;
		if (aw->sent < fw->size) {
			ret = regmap_read(aw->map, aw->regs->state, &status);
			if (ret)
				return ret;
			if (!(status & 0xf))
				return -EPIPE;
		}
	}
	/* Last samples are in the FIFO, not yet played. Wait for DONE. */
	return regmap_set_bits(aw->map, AW_SYSINTM, AW_FIFO_AE);
}

static int k16_write_gain(struct k16 *aw, u8 gain)
{
	return regmap_write(aw->map, aw->regs->gain,
			    aw->slots[aw->active].level * gain / K16_MAX_GAIN);
}

static int k16_start(struct k16 *aw, u8 gain)
{
	const struct k16_effect *fx = &aw->slots[aw->active];
	const struct k16_regs *r = aw->regs;
	bool loop = fx->wave == K16_LOOP_WAVE;
	u8 seq[] = { fx->wave, 0 };
	u8 mask = AW_FIFO_AE | AW_FIFO_AF;
	unsigned int status, ms = fx->ms;
	int ret;

	if (!fx->rtp) {
		ret = regmap_bulk_write(aw->map, r->seq, seq, sizeof(seq));
		if (ret)
			return ret;
		ret = regmap_write(aw->map, r->loop, loop ? 0xf0 : 0);
		if (ret)
			return ret;
	}
	ret = k16_write_gain(aw, gain);
	if (ret)
		return ret;
	if (r == &aw927) {
		mask |= BIT(6); /* K16: mask boost OVP, not SCP */
		ret = regmap_update_bits(aw->map, AW927_PLAYCFG3, GENMASK(1, 0),
					 fx->rtp ? AW927_RTP : 0);
		if (!ret)
			ret = regmap_update_bits(aw->map, AW927_PLAYCFG1, AW927_BOOST,
						 loop ? 0 : AW927_BOOST);
	} else {
		mask |= BIT(7); /* K16: mask BSTERR */
		ret = regmap_update_bits(aw->map, AW97_SYSCTRL,
					 GENMASK(3, 2) | AW97_STANDBY,
					 fx->rtp ? AW97_RTP : 0);
		if (!ret)
			ret = regmap_update_bits(aw->map, AW97_SYSCTRL, AW97_BOOST,
						 loop ? 0 : AW97_BOOST);
	}
	if (ret)
		return ret;
	ret = regmap_read(aw->map, AW_SYSINT, &status);
	if (ret)
		return ret;
	ret = regmap_write(aw->map, AW_SYSINTM, mask);
	if (ret)
		return ret;
	ret = regmap_write(aw->map, r->go, 1);
	if (ret)
		return ret;
	/* Loops need an exact stop. For one-shots DONE normally wins; allow
	 * the same settling window as standby before forcing a stop.
	 */
	if (!loop)
		ms += K16_STANDBY_MS;
	hrtimer_start(&aw->timer, ms_to_ktime(ms), HRTIMER_MODE_REL);
	if (!fx->rtp)
		return 0;
	if (r == &aw927) {
		ret = regmap_read_poll_timeout(aw->map, r->state, status,
					       (status & 0xf) == AW927_RTP_GO,
					       2000, K16_STANDBY_MS * 1000);
		if (ret)
			return ret;
	}
	aw->sent = 0;
	return k16_refill(aw);
}

/* May run with IRQs disabled. Only the worker starts the motor. */
static void k16_select_locked(struct k16 *aw, int slot)
{
	aw->requested = slot;
	WRITE_ONCE(aw->serial, aw->serial + 1);
	schedule_work(&aw->work);
}

static enum hrtimer_restart k16_timeout(struct hrtimer *timer)
{
	struct k16 *aw = container_of(timer, struct k16, timer);
	unsigned long flags;

	spin_lock_irqsave(&aw->lock, flags);
	if (aw->playing_serial == aw->serial)
		k16_select_locked(aw, K16_IDLE);
	spin_unlock_irqrestore(&aw->lock, flags);
	return HRTIMER_NORESTART;
}

static void k16_finish(struct k16 *aw)
{
	unsigned long flags;

	k16_stop(aw);
	spin_lock_irqsave(&aw->lock, flags);
	if (aw->playing_serial == aw->serial)
		aw->requested = K16_IDLE;
	spin_unlock_irqrestore(&aw->lock, flags);
}

static irqreturn_t k16_irq(int irq, void *data)
{
	struct k16 *aw = data;
	unsigned int status;
	int ret;

	mutex_lock(&aw->io);
	if (aw->active == K16_IDLE)
		goto out;
	ret = regmap_read(aw->map, AW_SYSINT, &status);
	if (ret)
		goto stop;
	if (status & AW_FAULTS) {
		dev_err_ratelimited(aw->dev, "haptic fault: %#x\n", status);
		goto stop;
	}
	if (status & AW_DONE) {
		const struct firmware *rtp = aw->slots[aw->active].rtp;

		if (rtp && aw->sent < rtp->size)
			ret = -EPIPE;
		goto stop;
	}
	if ((status & AW_FIFO_AE) && aw->slots[aw->active].rtp) {
		ret = k16_refill(aw);
		if (ret)
			goto stop;
	}
	goto out;
stop:
	if (ret && ret != -ECANCELED)
		dev_err_ratelimited(aw->dev, "IRQ transfer failed: %d\n", ret);
	k16_finish(aw);
out:
	mutex_unlock(&aw->io);
	return IRQ_HANDLED;
}

static void k16_work(struct work_struct *work)
{
	struct k16 *aw = container_of(work, struct k16, work);
	unsigned long flags;
	int slot, ret;
	u32 serial;
	u8 gain;

	mutex_lock(&aw->io);
	spin_lock_irqsave(&aw->lock, flags);
	slot = aw->requested;
	serial = aw->serial;
	gain = aw->gain;
	spin_unlock_irqrestore(&aw->lock, flags);
	if (slot == K16_IDLE) {
		k16_stop(aw);
		goto out;
	}
	if (aw->active == slot && aw->playing_serial == serial) {
		ret = k16_write_gain(aw, gain);
	} else {
		ret = k16_stop(aw);
		if (!ret)
			ret = k16_prepare(aw);
		if (serial != READ_ONCE(aw->serial))
			goto out;
		aw->playing_serial = serial;
		if (!ret) {
			aw->active = slot;
			ret = k16_start(aw, gain);
		}
	}
	if (ret) {
		if (ret != -ECANCELED)
			dev_err_ratelimited(aw->dev, "playback failed: %d\n", ret);
		k16_finish(aw);
	}
out:
	mutex_unlock(&aw->io);
}

static int k16_playback(struct input_dev *input, int id, int value)
{
	struct k16 *aw = input_get_drvdata(input);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&aw->lock, flags);
	if (aw->blocked)
		ret = -EBUSY;
	else if (value > 0)
		k16_select_locked(aw, id);
	else if (aw->requested == id)
		k16_select_locked(aw, K16_IDLE);
	spin_unlock_irqrestore(&aw->lock, flags);
	return ret;
}

static void k16_set_level(struct k16 *aw, u8 level)
{
	unsigned long flags;

	spin_lock_irqsave(&aw->lock, flags);
	aw->gain = level;
	if (aw->requested != K16_IDLE)
		schedule_work(&aw->work);
	spin_unlock_irqrestore(&aw->lock, flags);
}

static void k16_set_gain(struct input_dev *input, u16 gain)
{
	k16_set_level(input_get_drvdata(input), gain ? k16_strength(gain) : 0);
}

static int k16_erase(struct input_dev *input, int id)
{
	struct k16 *aw = input_get_drvdata(input);
	unsigned long flags;

	mutex_lock(&aw->io);
	spin_lock_irqsave(&aw->lock, flags);
	if (aw->requested == id)
		k16_select_locked(aw, K16_IDLE);
	spin_unlock_irqrestore(&aw->lock, flags);
	if (aw->active == id)
		k16_stop(aw);
	release_firmware(aw->slots[id].rtp);
	aw->slots[id] = (struct k16_effect){};
	mutex_unlock(&aw->io);
	return 0;
}

/* Never block the IRQ refill path while looking up another RTP file. */
static int k16_load_effect(struct k16 *aw, struct k16_effect *fx, int id)
{
	const char *name;
	int ret;

	if (id >= 0 && id < K16_RTP_FIRST) {
		fx->wave = id + 1;
		fx->ms = k16_ram_ms(id);
		return 0;
	}
	name = k16_rtp_name(id);
	if (!name)
		return -EINVAL;
	ret = request_firmware_direct(&fx->rtp, name, aw->dev);
	if (ret)
		return ret;
	if (!fx->rtp->size || fx->rtp->size > K16_RTP_MAX_MS * K16_SAMPLES_PER_MS) {
		release_firmware(fx->rtp);
		return -EBADMSG;
	}
	fx->ms = DIV_ROUND_UP(fx->rtp->size, K16_SAMPLES_PER_MS);
	return 0;
}

static int k16_install(struct k16 *aw, int slot, struct k16_effect *fx)
{
	unsigned long flags;
	int ret;

	mutex_lock(&aw->io);
	ret = READ_ONCE(aw->blocked) ? -EBUSY : k16_prepare(aw);
	if (ret)
		goto out;
	if (aw->active == slot) {
		ret = k16_stop(aw);
		if (ret)
			goto out;
	}
	spin_lock_irqsave(&aw->lock, flags);
	if (aw->blocked)
		ret = -EBUSY;
	else if (slot == K16_SYSFS || aw->requested == slot)
		k16_select_locked(aw, slot);
	spin_unlock_irqrestore(&aw->lock, flags);
	if (!ret) {
		release_firmware(aw->slots[slot].rtp);
		aw->slots[slot] = *fx;
	}
out:
	mutex_unlock(&aw->io);
	if (ret)
		release_firmware(fx->rtp);
	return ret;
}

static int k16_upload(struct input_dev *input, struct ff_effect *effect,
		      struct ff_effect *old)
{
	struct k16 *aw = input_get_drvdata(input);
	struct ff_periodic_effect *periodic = &effect->u.periodic;
	struct k16_effect fx = {};
	s16 data[3];
	int ret;

	switch (effect->type) {
	case FF_PERIODIC:
		if (periodic->waveform != FF_CUSTOM ||
		    periodic->custom_len < ARRAY_SIZE(data))
			return -EINVAL;
		if (copy_from_user(data, periodic->custom_data, sizeof(data)))
			return -EFAULT;
		ret = k16_load_effect(aw, &fx, data[0]);
		if (ret)
			return ret;
		fx.level = k16_strength(abs(periodic->magnitude));
		k16_timing(data, aw->regs == &aw927);
		if (copy_to_user(periodic->custom_data, data, sizeof(data))) {
			release_firmware(fx.rtp);
			return -EFAULT;
		}
		break;
	case FF_CONSTANT:
	case FF_RUMBLE:
		fx.wave = K16_LOOP_WAVE;
		fx.ms = effect->replay.length;
		if (!fx.ms)
			return -EINVAL;
		/* The K16 HAL sets duration and FF_GAIN, not constant.level. */
		if (effect->type == FF_CONSTANT)
			fx.level = K16_MAX_GAIN;
		else
			fx.level = DIV_ROUND_UP(max(effect->u.rumble.strong_magnitude,
						    effect->u.rumble.weak_magnitude), 512);
		break;
	default:
		return -EINVAL;
	}
	return k16_install(aw, effect->id, &fx);
}

static ssize_t activate_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct k16 *aw = dev_get_drvdata(dev);
	bool running;

	mutex_lock(&aw->io);
	running = aw->active != K16_IDLE;
	mutex_unlock(&aw->io);
	return sysfs_emit(buf, "%u\n", running);
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct k16 *aw = dev_get_drvdata(dev);
	struct k16_effect fx = {};
	unsigned long flags;
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 0, &value);
	if (ret || value > 1)
		return -EINVAL;
	mutex_lock(&aw->control);
	if (!value) {
		spin_lock_irqsave(&aw->lock, flags);
		if (aw->requested == K16_SYSFS)
			k16_select_locked(aw, K16_IDLE);
		spin_unlock_irqrestore(&aw->lock, flags);
		goto out;
	}
	if (aw->mode == K16_LOOP) {
		fx.ms = aw->duration;
		fx.wave = K16_LOOP_WAVE;
		if (!fx.ms) {
			ret = -EINVAL;
			goto out;
		}
	} else {
		if ((aw->mode == K16_RTP) != (aw->effect_id >= K16_RTP_FIRST)) {
			ret = -EINVAL;
			goto out;
		}
		ret = k16_load_effect(aw, &fx, aw->effect_id);
		if (ret)
			goto out;
	}
	fx.level = K16_MAX_GAIN;
	ret = k16_install(aw, K16_SYSFS, &fx);
out:
	mutex_unlock(&aw->control);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(activate);
static DEVICE_ATTR(state, 0444, activate_show, NULL);

static ssize_t duration_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct k16 *aw = dev_get_drvdata(dev);
	s64 ms = 0;

	mutex_lock(&aw->io);
	if (aw->active != K16_IDLE && aw->slots[aw->active].wave == K16_LOOP_WAVE)
		ms = ktime_to_ms(hrtimer_get_remaining(&aw->timer));
	mutex_unlock(&aw->io);
	return sysfs_emit(buf, "%lld\n", max_t(s64, ms, 0));
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct k16 *aw = dev_get_drvdata(dev);
	u16 duration;
	int ret = kstrtou16(buf, 0, &duration);

	if (ret)
		return ret;
	mutex_lock(&aw->control);
	if (duration)
		aw->duration = duration;
	mutex_unlock(&aw->control);
	return count;
}
static DEVICE_ATTR_RW(duration);

static ssize_t activate_mode_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned int mode = READ_ONCE(aw->mode);

	if (aw->regs == &aw927)
		return sysfs_emit(buf, "activate_mode = %u\n", mode);
	return sysfs_emit(buf, "activate_mode=%u\n", mode);
}

static ssize_t activate_mode_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned int mode;
	int ret = kstrtouint(buf, 0, &mode);

	if (ret || (mode != K16_RAM && mode != K16_RTP && mode != K16_LOOP))
		return -EINVAL;
	mutex_lock(&aw->control);
	WRITE_ONCE(aw->mode, mode);
	mutex_unlock(&aw->control);
	return count;
}
static DEVICE_ATTR_RW(activate_mode);

static ssize_t effect_id_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct k16 *aw = dev_get_drvdata(dev);

	return sysfs_emit(buf, "effect_id =%u\n", READ_ONCE(aw->effect_id));
}

static ssize_t effect_id_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned int id;
	int ret = kstrtouint(buf, 0, &id);

	if (ret || (id >= K16_RTP_FIRST && !k16_rtp_name(id)))
		return -EINVAL;
	mutex_lock(&aw->control);
	WRITE_ONCE(aw->effect_id, id);
	mutex_unlock(&aw->control);
	return count;
}
static DEVICE_ATTR_RW(effect_id);

static ssize_t gain_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned long flags;
	u8 gain;

	spin_lock_irqsave(&aw->lock, flags);
	gain = aw->gain;
	spin_unlock_irqrestore(&aw->lock, flags);
	return sysfs_emit(buf, "0x%02x\n", gain);
}

static ssize_t gain_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned int gain;
	int ret = kstrtouint(buf, 0, &gain);

	if (ret || gain > K16_MAX_GAIN)
		return -EINVAL;
	k16_set_level(aw, gain);
	return count;
}
static DEVICE_ATTR_RW(gain);

static struct attribute *k16_attrs[] = {
	&dev_attr_activate.attr,
	&dev_attr_state.attr,
	&dev_attr_duration.attr,
	&dev_attr_activate_mode.attr,
	&dev_attr_effect_id.attr,
	&dev_attr_gain.attr,
	NULL,
};
ATTRIBUTE_GROUPS(k16);

static void k16_quiesce(struct k16 *aw)
{
	unsigned long flags;

	/* Invalidate outstanding work before waiting for any FIFO write. */
	spin_lock_irqsave(&aw->lock, flags);
	WRITE_ONCE(aw->blocked, true);
	aw->requested = K16_IDLE;
	WRITE_ONCE(aw->serial, aw->serial + 1);
	spin_unlock_irqrestore(&aw->lock, flags);
	cancel_work_sync(&aw->work);
	mutex_lock(&aw->io);
	k16_stop(aw);
	k16_reset(aw);
	mutex_unlock(&aw->io);
}

static int k16_suspend(struct device *dev)
{
	k16_quiesce(dev_get_drvdata(dev));
	return 0;
}

static int k16_resume(struct device *dev)
{
	struct k16 *aw = dev_get_drvdata(dev);
	unsigned long flags;

	/* Reinitialize and restore RAM only on the next request. */
	spin_lock_irqsave(&aw->lock, flags);
	WRITE_ONCE(aw->blocked, false);
	spin_unlock_irqrestore(&aw->lock, flags);
	return 0;
}
static DEFINE_SIMPLE_DEV_PM_OPS(k16_pm, k16_suspend, k16_resume);

static void k16_shutdown(struct i2c_client *client)
{
	k16_quiesce(i2c_get_clientdata(client));
}

static void k16_release(void *data)
{
	struct k16 *aw = data;
	int i;

	k16_quiesce(aw);
	for (i = 0; i < ARRAY_SIZE(aw->slots); i++)
		release_firmware(aw->slots[i].rtp);
	release_firmware(aw->ram);
}

static const struct regmap_config k16_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int k16_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct k16 *aw;
	int ret;

	if (!client->irq)
		return dev_err_probe(dev, -EINVAL, "missing FIFO interrupt\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;
	aw->dev = dev;
	aw->active = K16_IDLE;
	aw->requested = K16_IDLE;
	aw->gain = K16_MAX_GAIN;
	mutex_init(&aw->io);
	mutex_init(&aw->control);
	spin_lock_init(&aw->lock);
	INIT_WORK(&aw->work, k16_work);
	hrtimer_setup(&aw->timer, k16_timeout, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	i2c_set_clientdata(client, aw);
	aw->map = devm_regmap_init_i2c(client, &k16_regmap);
	if (IS_ERR(aw->map))
		return dev_err_probe(dev, PTR_ERR(aw->map), "regmap\n");
	aw->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(aw->reset))
		return dev_err_probe(dev, PTR_ERR(aw->reset), "reset GPIO\n");
	/* Unregister input and IRQ before freeing any backing firmware. */
	ret = devm_add_action_or_reset(dev, k16_release, aw);
	if (ret)
		return ret;
	ret = k16_hw_init(aw);
	if (ret)
		return dev_err_probe(dev, ret, "haptic identification/setup\n");
	ret = devm_request_threaded_irq(dev, client->irq, NULL, k16_irq,
					IRQF_ONESHOT, dev_name(dev), aw);
	if (ret)
		return dev_err_probe(dev, ret, "FIFO interrupt\n");
	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "awinic_haptic";
	input->id.bustype = BUS_I2C;
	input_set_drvdata(input, aw);
	input_set_capability(input, EV_FF, FF_CONSTANT);
	input_set_capability(input, EV_FF, FF_PERIODIC);
	input_set_capability(input, EV_FF, FF_CUSTOM);
	input_set_capability(input, EV_FF, FF_GAIN);
	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create(input, K16_SLOTS);
	if (ret)
		return ret;
	input->ff->upload = k16_upload;
	input->ff->playback = k16_playback;
	input->ff->erase = k16_erase;
	input->ff->set_gain = k16_set_gain;
	return input_register_device(input);
}

static const struct of_device_id k16_match[] = {
	{ .compatible = "awinic,awinic_haptic" },
	{ }
};
MODULE_DEVICE_TABLE(of, k16_match);

static struct i2c_driver k16_driver = {
	.driver = {
		.name = "awinic_haptic",
		.of_match_table = k16_match,
		.dev_groups = k16_groups,
		.pm = pm_sleep_ptr(&k16_pm),
	},
	.probe = k16_probe,
	.shutdown = k16_shutdown,
};
module_i2c_driver(k16_driver);

MODULE_DESCRIPTION("Xiaomi K16 AW8697/AW86927 haptics");
MODULE_FIRMWARE(K16_RAM_FILE);
MODULE_LICENSE("GPL");
