/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CI_USB_HOST_H
#define CI_USB_HOST_H

#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%zu-bit USB %s:%d: %s (%m)\n", sizeof(void *) * 8, __FILE__, __LINE__, #expr); \
	exit(1); \
} } while (0)

#define GADGET "/config/usb_gadget/g1/"
#define PORT "/sys/bus/usb/devices/1-1/"
#define LINK GADGET "configs/b.1/f1"

static void put(const char *attribute, const char *value)
{
	int fd = open(attribute, O_WRONLY);

	CHECK(fd >= 0);
	CHECK(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
	CHECK(close(fd) == 0);
}

static int number(const char *path)
{
	char buf[16];
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		CHECK(errno == ENOENT);
		return -1;
	}
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	CHECK(n >= 0);
	close(fd);
	buf[n] = '\0';
	return atoi(buf);
}

static int usb_host_open(void)
{
	while (number(PORT "bConfigurationValue") != 1)
		usleep(10000);
	CHECK(device_node(PORT "dev", "/dev/usb-host", S_IFCHR) == 0);
	int fd = open("/dev/usb-host", O_RDWR);
	CHECK(unlink("/dev/usb-host") == 0 && fd >= 0);
	return fd;
}

static int usb_events(void)
{
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int fd = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);

	CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	return fd;
}

static void expect_uevent(int fd, const char *path, const char *key, const char *value)
{
	char buf[8192];
	size_t len = strlen(key);

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		CHECK(n > 0 && buf[n - 1] == '\0');
		if (strcmp(buf, path))
			continue;
		for (const char *p = buf; p < buf + n; p += strlen(p) + 1) {
			if (!strncmp(p, key, len)) {
				if (strcmp(p + len, value)) {
					fprintf(stderr, "Expected %s%s, got %s\n", key, value, p);
					exit(1);
				}
				return;
			}
		}
	}
}

static void transfer(int fd, unsigned ep, void *data, unsigned len)
{
	struct usbdevfs_bulktransfer io = { .ep = ep, .len = len, .timeout = 3000, .data = data };

	CHECK(ioctl(fd, USBDEVFS_BULK, &io) == (int)len);
}
#endif
