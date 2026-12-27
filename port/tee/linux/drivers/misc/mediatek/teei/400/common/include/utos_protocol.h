/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PISSARRO_UTOS_PROTOCOL_H
#define PISSARRO_UTOS_PROTOCOL_H

#include <linux/types.h>
#include <teei_ioc.h>

/* Rely drivers/char/rpmb/rpmb-mtk.h. No key programming operation. */
#define UT_RPMB_WRITE       5
#define UT_RPMB_READ        6
#define UT_RPMB_COUNTER     7
#define UT_RPMB_WRITE_LIMIT 8
#define UT_RPMB_FRAME       512U

static inline int utos_valid_transfer(__u32 cmd, __u32 bytes, __u32 limit)
{
	if (!bytes || bytes % UT_RPMB_FRAME || bytes > 24 * 1024 - sizeof(__u32))
		return 0;
	return cmd == UT_RPMB_READ ||
		(cmd == UT_RPMB_WRITE && bytes / UT_RPMB_FRAME <= limit);
}

static inline int utos_valid_uuid(const char *text)
{
	for (unsigned int i = 0; i < UUID_LEN; i++) {
		char c = text[i];

		if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f') &&
		    !(c >= 'A' && c <= 'F'))
			return 0;
	}
	return 1;
}

static inline int utos_valid_init(const struct init_param *param)
{
	if (param->uuid_count > MAX_DRV_UUIDS)
		return 0;
	for (unsigned int i = 0; i < param->uuid_count; i++)
		if (!utos_valid_uuid(param->uuids[i]) || param->uuids[i][UUID_LEN])
			return 0;
	return 1;
}

static inline int utos_valid_pool(__u64 base, __u64 size)
{
	return size == 0xc00000 && !(base & 0xffffff) &&
		base >= 0x40000000 && base <= 0x90000000 - size;
}

static inline int utos_contains(__u64 base, __u64 size, __u64 addr, __u64 bytes)
{
	return bytes && bytes <= size && addr >= base && addr - base <= size - bytes;
}

#endif
