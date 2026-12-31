/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Android USB accessory protocol and /dev/usb_accessory ABI.
 * Copyright (C) 2011 Google, Inc.
 * Mike Lockwood <lockwood@android.com>
 */
#ifndef _UAPI_LINUX_USB_F_ACCESSORY_H
#define _UAPI_LINUX_USB_F_ACCESSORY_H

#include <linux/ioctl.h>

#define USB_ACCESSORY_VENDOR_ID		0x18d1
#define USB_ACCESSORY_PRODUCT_ID	0x2d00
#define USB_ACCESSORY_ADB_PRODUCT_ID	0x2d01

/* Device-recipient vendor requests. GET_PROTOCOL returns a little-endian u16. */
#define ACCESSORY_GET_PROTOCOL		51
#define ACCESSORY_SEND_STRING		52
#define ACCESSORY_START			53
/* Requests 54 through 57 (HID) are not supported. */
#define ACCESSORY_SET_AUDIO_MODE	58

/* wIndex for SEND_STRING: up to 256 bytes of NUL-terminated UTF-8. */
#define ACCESSORY_STRING_MANUFACTURER	0
#define ACCESSORY_STRING_MODEL		1
#define ACCESSORY_STRING_DESCRIPTION	2
#define ACCESSORY_STRING_VERSION	3
#define ACCESSORY_STRING_URI		4
#define ACCESSORY_STRING_SERIAL		5

/* Historical direction bits: these copy OUT and return bytes including NUL. */
#define ACCESSORY_GET_STRING_MANUFACTURER	_IOW('M', 1, char[256])
#define ACCESSORY_GET_STRING_MODEL		_IOW('M', 2, char[256])
#define ACCESSORY_GET_STRING_DESCRIPTION	_IOW('M', 3, char[256])
#define ACCESSORY_GET_STRING_VERSION		_IOW('M', 4, char[256])
#define ACCESSORY_GET_STRING_URI		_IOW('M', 5, char[256])
#define ACCESSORY_GET_STRING_SERIAL		_IOW('M', 6, char[256])
/* Scalar return values: pending START and audio mode (1 = 44.1 kHz stereo). */
#define ACCESSORY_IS_START_REQUESTED		_IO('M', 7)
#define ACCESSORY_GET_AUDIO_MODE		_IO('M', 8)

#endif /* _UAPI_LINUX_USB_F_ACCESSORY_H */
