/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CI_DEVICE_NODE_H
#define CI_DEVICE_NODE_H

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* The stock system uses ueventd on tmpfs, not the kernel devtmpfs daemon.
 * The isolated smoke initramfs needs only these explicitly named devices.
 */
static int device_node(const char *dev_attr, const char *path, mode_t type)
{
	unsigned int major_id, minor_id;
	FILE *attr = fopen(dev_attr, "r");

	if (!attr)
		return -1;
	int fields = fscanf(attr, "%u:%u", &major_id, &minor_id);
	fclose(attr);
	if (fields != 2) {
		errno = EINVAL;
		return -1;
	}
	return mknod(path, type | 0600, makedev(major_id, minor_id));
}

#endif
