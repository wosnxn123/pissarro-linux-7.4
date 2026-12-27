/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MT6877_STPBT_HW_H
#define MT6877_STPBT_HW_H

#include <linux/types.h>

struct device;
struct device_node;

int stpbt_hw_map(struct device_node *node);
void stpbt_hw_unmap(void);
int stpbt_hw_on(struct device *dev);
int stpbt_hw_off(void);
int stpbt_fw_own(bool sleep);
int stpbt_sw_irq(void);
int stpbt_save_cal(u32 start, u16 len, u32 ready);
int stpbt_restore_cal(void);
bool stpbt_has_cal(void);

#endif
