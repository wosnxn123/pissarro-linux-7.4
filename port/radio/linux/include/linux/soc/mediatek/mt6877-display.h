/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SOC_MT6877_DISPLAY_H
#define _SOC_MT6877_DISPLAY_H

#include <linux/notifier.h>

enum {
	MTK_DISP_EVENT_BLANK = 1,
	MTK_DISP_BLANK_UNBLANK = 0,
	MTK_DISP_BLANK_POWERDOWN = 4,
};

int mtk_disp_notifier_register(const char *name, struct notifier_block *nb);
int mtk_disp_notifier_unregister(struct notifier_block *nb);
void mt6877_display_blank(bool blank);

#endif
