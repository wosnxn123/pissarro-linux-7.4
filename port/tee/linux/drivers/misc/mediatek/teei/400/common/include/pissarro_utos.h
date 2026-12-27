/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_UTOS_H
#define PISSARRO_UTOS_H

#include <linux/errno.h>
#include <linux/types.h>

struct platform_device;
struct device;
struct init_param;

bool pissarro_utos_enabled(void);
extern unsigned long teei_capi_ready;
extern unsigned long teei_config_flag;
extern unsigned int soter_error_flag;
int utos_start(void);
int utos_wait_capi(void);
int utos_rpmb_register(struct device *parent);
int utos_loader_register(struct device *dev);
int utos_load_services(const struct init_param *param);
int teei_forward_call(unsigned long long cmd, unsigned long long addr,
		      unsigned long long size);

#endif
