// SPDX-License-Identifier: GPL-2.0-only
/* Pissarro's production subset of Rely tz_driver/sysfs.c,
 * Copyright (c) 2015-2019 MICROTRUST Incorporated.
 */
#include <linux/device.h>
#include <linux/hex.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <imsg_log.h>
#include <pissarro_utos.h>
#include <utos_protocol.h>
#include <teei_client_main.h>
#include <ut_drv.h>
#include "teei_fp/fp_func.h"

static LIST_HEAD(services);
static DEFINE_MUTEX(loader_lock);
static struct TEEC_Context loader;
static bool initialized;
static unsigned int nr_services;
unsigned long spi_ready_flag;

uint32_t get_imsg_log_level(void)
{
	return IMSG_LOG_LEVEL;
}

static const struct TEEC_UUID spi_uuid = {
	0x93feffcc, 0xd8ca, 0x11e7, { 0x96, 0xc7, 0xc7, 0xa2, 0x1a, 0xcb, 0x49, 0x32 }
};

static int load_service(const char *text, bool ta, bool unload)
{
	struct TEEC_UUID uuid;
	struct ut_drv_entry *entry;
	u8 raw[16];
	bool spi;

	if (!is_teei_ready())
		return -EAGAIN;
	if (hex2bin(raw, text, sizeof(raw)))
		return -EINVAL;
	uuid.timeLow = get_unaligned_be32(raw);
	uuid.timeMid = get_unaligned_be16(raw + 4);
	uuid.timeHiAndVersion = get_unaligned_be16(raw + 6);
	memcpy(uuid.clockSeqAndNode, raw + 8, sizeof(uuid.clockSeqAndNode));
	spi = !memcmp(&uuid, &spi_uuid, sizeof(uuid));
	guard(mutex)(&loader_lock);
	list_for_each_entry(entry, &services, list) {
		if (memcmp(&entry->uuid, &uuid, sizeof(uuid)))
			continue;
		if (!unload)
			return 0;
		if (spi)
			WRITE_ONCE(spi_ready_flag, 0);
		list_del(&entry->list);
		nr_services--;
		TEEC_CloseSession(&entry->session);
		kfree(entry);
		return 0;
	}
	if (unload)
		return -ENOENT;
	if (nr_services >= MAX_DRV_UUIDS)
		return -ENOSPC;
	if (!initialized) {
		if (TEEC_InitializeContext("bta_loader", &loader) != TEEC_SUCCESS)
			return -EIO;
		initialized = true;
	}
	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;
	entry->uuid = uuid;
	if (TEEC_OpenSession(&loader, &entry->session, &uuid, TEEC_LOGIN_PUBLIC,
			     NULL, NULL, NULL) != TEEC_SUCCESS) {
		kfree(entry);
		return -EIO;
	}
	if (!ta) {
		struct TEEC_Operation op = {};
		struct ut_drv_param param = { .cmd_id = UT_DRV_GET_DRIVER_ID };

		prepare_params(&op, &param, sizeof(param));
		if (TEEC_InvokeCommand(&entry->session, param.cmd_id, &op, NULL) != TEEC_SUCCESS) {
			TEEC_CloseSession(&entry->session);
			kfree(entry);
			return -EIO;
		}
		entry->driver_id = get_result(&op);
	}
	list_add_tail(&entry->list, &services);
	nr_services++;
	if (spi) {
		WRITE_ONCE(spi_ready_flag, 1);
		wake_up(&__wait_spi_wq);
	}
	return 0;
}

int utos_load_services(const struct init_param *param)
{
	int ret = 0;

	for (unsigned int i = 0; i < param->uuid_count; i++) {
		int err = load_service(param->uuids[i], param->flag & BIT(i), false);

		/* A failed optional TA must not prevent registration of later drivers. */
		if (err && !ret)
			ret = err;
	}
	return ret;
}

static ssize_t change_service(const char *buf, size_t len, bool unload)
{
	int ret;

	if (len != UUID_LEN && (len != UUID_LEN + 1 || buf[UUID_LEN] != '\n'))
		return -EINVAL;
	ret = load_service(buf, false, unload);
	return ret ? ret : (ssize_t)len;
}

static ssize_t load_ut_drv_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t len)
{
	return change_service(buf, len, false);
}
static DEVICE_ATTR_WO(load_ut_drv);

static ssize_t unload_ut_drv_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t len)
{
	return change_service(buf, len, true);
}
static DEVICE_ATTR_WO(unload_ut_drv);

static struct attribute *utos_attrs[] = {
	&dev_attr_load_ut_drv.attr, &dev_attr_unload_ut_drv.attr, NULL,
};
static const struct attribute_group utos_group = { .attrs = utos_attrs };

int utos_loader_register(struct device *dev)
{
	return devm_device_add_group(dev, &utos_group);
}
