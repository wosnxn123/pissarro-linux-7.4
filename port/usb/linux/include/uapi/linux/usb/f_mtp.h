/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* Android /dev/mtp_usb ABI. Copyright (C) 2014 Google, Inc. */
#ifndef _UAPI_LINUX_USB_F_MTP_H
#define _UAPI_LINUX_USB_F_MTP_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct mtp_file_range {
	__s32 fd;
	__s64 offset;
	__s64 length;
	/* Only used with MTP_SEND_FILE_WITH_HEADER. */
	__u16 command;
	__u32 transaction_id;
};

struct mtp_event {
	__kernel_size_t length;
	void __user *data;
};

#define MTP_SEND_FILE		_IOW('M', 0, struct mtp_file_range)
#define MTP_RECEIVE_FILE	_IOW('M', 1, struct mtp_file_range)
#define MTP_SEND_EVENT		_IOW('M', 3, struct mtp_event)
#define MTP_SEND_FILE_WITH_HEADER _IOW('M', 4, struct mtp_file_range)

#endif /* _UAPI_LINUX_USB_F_MTP_H */
