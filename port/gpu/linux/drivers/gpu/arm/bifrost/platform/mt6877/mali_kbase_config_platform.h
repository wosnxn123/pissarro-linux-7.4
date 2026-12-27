/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_MALI_CONFIG_PLATFORM_H
#define PISSARRO_MALI_CONFIG_PLATFORM_H

struct kbase_device;
extern struct kbase_pm_callback_conf mt6877_pm;
extern struct kbase_platform_funcs_conf mt6877_platform;
extern struct kbase_clk_rate_trace_op_conf clk_rate_trace_ops;
int mt6877_mfg_idle(struct kbase_device *kbdev);

#define POWER_MANAGEMENT_CALLBACKS (&mt6877_pm)
#define PLATFORM_FUNCS (&mt6877_platform)
#define CLK_RATE_TRACE_OPS (&clk_rate_trace_ops)

#endif
