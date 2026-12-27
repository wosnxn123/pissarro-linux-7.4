/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Android ABI and GPIO timing from Rely drivers/nfc/pn553.[ch].
 * Copyright (C) 2010 Trusted Logic S.A.
 * Copyright (C) 2013-2019 NXP Semiconductors
 */
#ifndef PISSARRO_PN553_H
#define PISSARRO_PN553_H

#include <linux/errno.h>
#include <linux/ioctl.h>

#define PN544_MAGIC		0xe9
#define PN544_SET_PWR		_IOW(PN544_MAGIC, 0x01, unsigned int)
#define PN553_MAX_XFER		554

enum pn553_action {
	PN553_WAIT, PN553_VEN_LOW, PN553_VEN_HIGH, PN553_FIRM_LOW, PN553_FIRM_HIGH,
};

struct pn553_step {
	unsigned char action;
	unsigned char delay_ms;
};

struct pn553_sequence {
	unsigned char count;
	struct pn553_step steps[4];
};

/* PN544_SET_PWR takes a scalar, not a pointer, also for the 32-bit HAL.
 * Keep the reset-only operation independent of the download strap.
 */
static inline int pn553_decode_ioctl(unsigned int cmd, unsigned long arg,
				     const struct pn553_sequence **sequence)
{
	static const struct pn553_sequence power[] = {
		[0] = { 2, { { PN553_FIRM_LOW, 0 }, { PN553_VEN_LOW, 0 } } },
		[1] = { 2, { { PN553_FIRM_LOW, 0 }, { PN553_VEN_HIGH, 0 } } },
		[2] = { 4, { { PN553_VEN_HIGH, 10 }, { PN553_FIRM_HIGH, 10 },
			     { PN553_VEN_LOW, 10 }, { PN553_VEN_HIGH, 10 } } },
		[4] = { 1, { { PN553_FIRM_HIGH, 10 } } },
		[5] = { 3, { { PN553_WAIT, 10 }, { PN553_VEN_LOW, 10 },
			     { PN553_VEN_HIGH, 10 } } },
		[6] = { 1, { { PN553_FIRM_LOW, 0 } } },
	};

	/* No P61 access, service signals, secure timers or JCOP operations. */
	if (cmd != PN544_SET_PWR)
		return -ENOTTY;
	if (arg == 3) /* eSE ISO reset */
		return -EOPNOTSUPP;
	if (arg >= sizeof(power) / sizeof(power[0]))
		return -EINVAL;
	*sequence = &power[arg];
	return 0;
}

#endif
