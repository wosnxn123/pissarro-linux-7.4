/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef K16_FP_PROTOCOL_H
#define K16_FP_PROTOCOL_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Rely drivers/input/fingerprint/{goodix_cap/gf_spi_tee,fpc/fpc1022_tee}.c */
#define K16_TA_GOODIX 0x8888c03fU
#define K16_TA_FPC    0x7778c03fU
#define K16_FP_TA(id) { (id), 0xc30c, 0x4dd0, { 0xa3, 0x19, 0xea, 0x29, 0x64, 0x3d, 0x4d, 0x4b } }

static inline int k16_goodix_id(const __u8 id[4])
{
	return (id[0] == 0x07 || id[0] == 0x10 || id[0] == 0x08) && id[3] == 0x25;
}

static inline int k16_fpc_id(const __u8 id[2])
{
	return id[0] == 0x1c || id[0] == 0x1f || id[0] == 0x18;
}

/* gf_spi_tee.c returns protocol 29 in INIT, not the unused DT value 30. */
#define GF_NETLINK_ROUTE 29
#define GF_NETLINK_IRQ 1
#define GF_NETLINK_SCREEN_OFF 2
#define GF_NETLINK_SCREEN_ON 3
#define GF_EVENT_SIZE 16

struct gf_chip_info {
	__u8 vendor_id, mode, operation, reserved[5];
};

#define GF_INIT             _IOR('g', 0, __u8)
#define GF_EXIT             _IO('g', 1)
#define GF_RESET            _IO('g', 2)
#define GF_ENABLE_IRQ       _IO('g', 3)
#define GF_DISABLE_IRQ      _IO('g', 4)
#define GF_ENABLE_SPI_CLK   _IOW('g', 5, __u32)
#define GF_DISABLE_SPI_CLK  _IO('g', 6)
#define GF_ENABLE_POWER     _IO('g', 7)
#define GF_DISABLE_POWER    _IO('g', 8)
#define GF_ENTER_SLEEP_MODE _IO('g', 10)
#define GF_GET_FW_INFO      _IOR('g', 11, __u8)
#define GF_REMOVE           _IO('g', 12)
#define GF_CHIP_INFO        _IOW('g', 13, struct gf_chip_info)
#define GF_NAV_EVENT        _IOW('g', 14, __u32)

#endif
