/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SOC_MEDIATEK_PISSARRO_RESTART_H
#define _SOC_MEDIATEK_PISSARRO_RESTART_H

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

/* Rely wd_api.c:arch_reset(), MT6358_MISC's spare layout on MT6359P,
 * and WDT_COMMON_V2. PDN1 and NONRST_REG2 are distinct register banks.
 */
#define PISSARRO_PDN1_RECOVERY	(1U << 4)
#define PISSARRO_PDN1_FASTBOOT	(1U << 13)
#define PISSARRO_PDN1_KPOC	(1U << 14)
#define PISSARRO_PDN1_MODES	((3U << 4) | PISSARRO_PDN1_FASTBOOT | PISSARRO_PDN1_KPOC)
#define PISSARRO_PDN1_ALARM	(1U << 7)
#define PISSARRO_NONRST2_AUTO	(1U << 13)

struct pissarro_restart {
	unsigned int pdn1_mask;
	unsigned int pdn1_value;
	unsigned int nonrst2_auto;
};

static inline struct pissarro_restart pissarro_restart_reason(const char *cmd)
{
	struct pissarro_restart reason = { 0 };

	if (cmd && !strcmp(cmd, "recovery")) {
		reason.pdn1_mask = PISSARRO_PDN1_MODES | PISSARRO_PDN1_ALARM;
		reason.pdn1_value = PISSARRO_PDN1_RECOVERY;
	} else if (cmd && !strcmp(cmd, "bootloader")) {
		reason.pdn1_mask = PISSARRO_PDN1_MODES;
		reason.pdn1_value = PISSARRO_PDN1_FASTBOOT;
	} else if (cmd && !strcmp(cmd, "kpoc")) {
		reason.pdn1_mask = PISSARRO_PDN1_MODES;
		reason.pdn1_value = PISSARRO_PDN1_KPOC;
	} else if (!cmd || strcmp(cmd, "charger")) {
		reason.nonrst2_auto = PISSARRO_NONRST2_AUTO;
	}
	return reason;
}

static inline unsigned int pissarro_nonrst2(unsigned int old, const char *cmd)
{
	return (old & ~PISSARRO_NONRST2_AUTO) | pissarro_restart_reason(cmd).nonrst2_auto;
}

#endif
