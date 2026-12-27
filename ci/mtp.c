// SPDX-License-Identifier: GPL-2.0-only
/* QEMU initramfs only. One dummy_hcd port, no physical USB passthrough. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/usb/ch9.h>
#include <linux/usb/f_mtp.h>
#include <linux/usb/functionfs.h>
#include <linux/usbdevice_fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%zu-bit USB %s:%d: %s (%m)\n", sizeof(void *) * 8, __FILE__, __LINE__, #expr); \
	exit(1); \
} } while (0)

#define GADGET "/config/usb_gadget/g1/"
#define PORT "/sys/bus/usb/devices/1-1/"
#define TRANSPORT "/dev/mtp_usb"
#define MTP_DEV "/sys/class/misc/mtp_usb/dev"
#define LINK GADGET "configs/b.1/f1"
#define ADB_LINK GADGET "configs/b.1/f2"
#define OS_LINK GADGET "os_desc/b.1"
#define GUID_KEY "DeviceInterfaceGUID"
#define ADB_GUID "{F72FE0D4-CBCB-407D-8814-9ED673D0DD6B}"

static unsigned char object[16384 + 181];
static const unsigned char command[] = { 12, 0, 0, 0, 1, 0, 9, 0x10, 42, 0, 0, 0 };
static const unsigned char event[] = { 12, 0, 0, 0, 4, 0, 2, 0x40, 42, 0, 0, 0 };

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

static void state_is(const char *expected)
{
	char buf[32];
	int fd = open("/sys/class/android_usb/android0/state", O_RDONLY);

	CHECK(fd >= 0);
	ssize_t n = read(fd, buf, sizeof(buf));
	CHECK(n == (ssize_t)strlen(expected) + 1 && buf[n - 1] == '\n');
	buf[n - 1] = '\0';
	CHECK(!strcmp(buf, expected));
	close(fd);
}

/* UsbDeviceManager observes this exact devpath, not the UDC's state attribute. */
static void expect_event(int fd, const char *state)
{
	char buf[8192];

	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		CHECK(n > 0 && buf[n - 1] == '\0');
		if (strcmp(buf, "change@/devices/virtual/android_usb/android0"))
			continue;
		for (const char *p = buf; p < buf + n; p += strlen(p) + 1) {
			if (!strncmp(p, "USB_STATE=", 10)) {
				if (strcmp(p + 10, state)) {
					fprintf(stderr, "Expected USB_STATE=%s, got %s\n", state, p);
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

/* Android 13 daemon/usb_ffs.cpp v2 layout. All CI guests are little endian.
 * Only the two bulk pipes and OS descriptors are under test, not adbd auth.
 */
static int adb_open(void)
{
	static const struct {
		struct usb_functionfs_descs_head_v2 hdr;
		uint32_t fs_count, hs_count, ss_count, os_count;
		unsigned char fs[23], hs[23], ss[35];
		struct usb_os_desc_header compat;
		struct usb_ext_compat_desc id;
		struct usb_os_desc_header properties;
		struct usb_ext_prop_desc prop;
		char key[sizeof(GUID_KEY)];
		uint32_t length;
		char value[sizeof(ADB_GUID)];
	} __attribute__((packed)) desc = {
		.hdr = { FUNCTIONFS_DESCRIPTORS_MAGIC_V2, sizeof(desc),
			 FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
			 FUNCTIONFS_HAS_SS_DESC | FUNCTIONFS_HAS_MS_OS_DESC },
		.fs_count = 3, .hs_count = 3, .ss_count = 5, .os_count = 2,
		.fs = { 9, 4, 0, 0, 2, 0xff, 0x42, 1, 1,
			7, 5, 1, 2, 64, 0, 0, 7, 5, 0x82, 2, 64, 0, 0 },
		.hs = { 9, 4, 0, 0, 2, 0xff, 0x42, 1, 1,
			7, 5, 1, 2, 0, 2, 0, 7, 5, 0x82, 2, 0, 2, 0 },
		.ss = { 9, 4, 0, 0, 2, 0xff, 0x42, 1, 1,
			7, 5, 1, 2, 0, 4, 0, 6, 0x30, 4, 0, 0, 0,
			7, 5, 0x82, 2, 0, 4, 0, 6, 0x30, 4, 0, 0, 0 },
		.compat = { .dwLength = 35, .bcdVersion = 1, .wIndex = 4, .bCount = 1 },
		.id = { .Reserved1 = 1, .CompatibleID = "WINUSB" },
		.properties = { .dwLength = 84, .bcdVersion = 1, .wIndex = 5, .wCount = 1 },
		.prop = { .dwSize = 73, .dwPropertyDataType = 1, .wPropertyNameLength = sizeof(GUID_KEY) },
		.key = GUID_KEY, .length = sizeof(ADB_GUID), .value = ADB_GUID,
	};
	static const struct {
		struct usb_functionfs_strings_head hdr;
		uint16_t lang;
		char name[sizeof("ADB Interface")];
	} __attribute__((packed)) strings = {
		.hdr = { FUNCTIONFS_STRINGS_MAGIC, sizeof(strings), 1, 1 },
		.lang = 0x409, .name = "ADB Interface",
	};
	int fd = open("/adb/ep0", O_RDWR);

	CHECK(fd >= 0 && write(fd, &desc, sizeof(desc)) == sizeof(desc));
	CHECK(write(fd, &strings, sizeof(strings)) == sizeof(strings));
	return fd;
}

static void winusb(int fd, unsigned int intf)
{
	unsigned char buf[142];
	struct usbdevfs_ctrltransfer ctl = {
		.bRequestType = USB_DIR_IN, .bRequest = USB_REQ_GET_DESCRIPTOR,
		.wValue = (USB_DT_STRING << 8) | 0xee, .wLength = 18, .timeout = 3000, .data = buf,
	};

	CHECK(ioctl(fd, USBDEVFS_CONTROL, &ctl) == 18);
	CHECK(!memcmp(buf + 2, u"MSFT100", 14) && buf[16] == 1);
	ctl.bRequestType = USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE;
	ctl.bRequest = buf[16];
	ctl.wValue = 0;
	ctl.wIndex = 4;
	ctl.wLength = 64;
	CHECK(ioctl(fd, USBDEVFS_CONTROL, &ctl) == 64);
	CHECK(buf[8] == 2 && buf[16] == 0 && !memcmp(buf + 18, "MTP\0", 4));
	CHECK(buf[40] == intf && !memcmp(buf + 42, "WINUSB\0", 7));
	ctl.bRequestType |= USB_RECIP_INTERFACE;
	ctl.wValue = intf;
	ctl.wIndex = 5;
	ctl.wLength = 10;
	CHECK(ioctl(fd, USBDEVFS_CONTROL, &ctl) == 10 && buf[0] == sizeof(buf) && buf[8] == 1);
	ctl.wLength = sizeof(buf);
	CHECK(ioctl(fd, USBDEVFS_CONTROL, &ctl) == sizeof(buf));
	CHECK(buf[14] == 1 && buf[18] == 40 && !memcmp(buf + 20, u"" GUID_KEY, 40));
	CHECK(buf[60] == 78 && !memcmp(buf + 64, u"" ADB_GUID, 78));
}

static void adb_device(void)
{
	unsigned char buf[512];
	int out = open("/adb/ep1", O_RDONLY), in = open("/adb/ep2", O_WRONLY);

	CHECK(out >= 0 && in >= 0);
	CHECK(read(out, buf, sizeof(buf)) == 97 && !memcmp(buf, object, 97));
	CHECK(write(in, object + 97, 257) == 257);
	close(out);
	close(in);
}

static void host(int mtp)
{
	unsigned char desc[512], data[sizeof(object) + 12];
	unsigned in = 0, out = 0, intr = 0, intf = 0, adb = 0, adb_in = 0, adb_out = 0;
	int fd, n;

	/* Enumeration and SET_CONFIGURATION are asynchronous. */
	while (number(PORT "bConfigurationValue") != 1)
		usleep(10000);
	fd = open(PORT "descriptors", O_RDONLY);
	CHECK(fd >= 0);
	n = read(fd, desc, sizeof(desc));
	close(fd);
	CHECK(n >= USB_DT_DEVICE_SIZE + USB_DT_CONFIG_SIZE);
	for (int i = 0; i < n; i += desc[i]) {
		CHECK(desc[i] >= 2 && i + desc[i] <= n);
		if (desc[i + 1] == USB_DT_INTERFACE) {
			CHECK(desc[i] >= USB_DT_INTERFACE_SIZE);
			if (desc[i + 5] == USB_CLASS_VENDOR_SPEC) {
				CHECK(mtp && desc[i + 6] == 0x42 && desc[i + 7] == 1);
				adb = desc[i + 2];
				continue;
			}
			CHECK(desc[i + 5] == USB_CLASS_STILL_IMAGE);
			CHECK((desc[i + 8] != 0) == mtp);
			intf = desc[i + 2];
		} else if (desc[i + 1] == USB_DT_ENDPOINT) {
			CHECK(desc[i] >= USB_DT_ENDPOINT_SIZE);
			unsigned addr = desc[i + 2];
			if ((desc[i + 3] & USB_ENDPOINT_XFERTYPE_MASK) == USB_ENDPOINT_XFER_INT)
				intr = addr;
			else if (adb && (addr & USB_DIR_IN))
				adb_in = addr;
			else if (adb)
				adb_out = addr;
			else if (addr & USB_DIR_IN)
				in = addr;
			else
				out = addr;
		}
	}
	CHECK(in && out && (intr & USB_DIR_IN));
	CHECK(device_node(PORT "dev", "/dev/usb-host", S_IFCHR) == 0);
	fd = open("/dev/usb-host", O_RDWR);
	CHECK(unlink("/dev/usb-host") == 0);
	CHECK(fd >= 0 && ioctl(fd, USBDEVFS_CLAIMINTERFACE, &intf) == 0);
	if (mtp) {
		CHECK(adb == 1 && adb_in && adb_out && ioctl(fd, USBDEVFS_CLAIMINTERFACE, &adb) == 0);
		winusb(fd, adb);
		transfer(fd, adb_out, object, 97);
		transfer(fd, adb_in, data, 257);
		CHECK(!memcmp(data, object + 97, 257));
	}
	struct usbdevfs_ctrltransfer status = {
		.bRequestType = USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
		.bRequest = 0x67, .wIndex = intf, .wLength = 4, .timeout = 3000, .data = data,
	};
	CHECK(ioctl(fd, USBDEVFS_CONTROL, &status) == 4);
	CHECK(!memcmp(data, "\x04\x00\x01\x20", 4));
	memcpy(data, command, sizeof(command));
	transfer(fd, out, data, sizeof(command));
	transfer(fd, in, data, sizeof(data));
	CHECK(!memcmp(data, &(uint32_t){ sizeof(data) }, 4));
	CHECK(!memcmp(data + 4, "\x02\x00", 2) && !memcmp(data + 6, command + 6, 6));
	CHECK(!memcmp(data + 12, object, sizeof(object)));
	transfer(fd, out, object, sizeof(object));
	transfer(fd, intr, data, sizeof(event));
	CHECK(!memcmp(event, data, sizeof(event)));
	close(fd);
}

static void session(int fd, const char *function, int mtp)
{
	unsigned char buf[sizeof(object)];
	struct mtp_event notice = { .length = sizeof(event), .data = (void *)event };
	struct mtp_file_range range = {
		.fd = memfd_create("camera-object", 0), .length = sizeof(object),
		.offset = 7, .command = 0x1009, .transaction_id = 42,
	};
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int events = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);
	int status;

	CHECK(events >= 0 && bind(events, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	state_is("DISCONNECTED");
	CHECK(range.fd >= 0 && pwrite(range.fd, object, sizeof(object), range.offset) == sizeof(object));
	CHECK(symlink(function, LINK) == 0);
	int ep0 = -1;
	if (mtp) {
		ep0 = adb_open();
		CHECK(symlink(GADGET "functions/ffs.adb", ADB_LINK) == 0);
	}
	put(GADGET "UDC", "dummy_udc.0");
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		alarm(12);
		host(mtp);
		_exit(0);
	}
	expect_event(events, "CONNECTED");
	expect_event(events, "CONFIGURED");
	state_is("CONFIGURED");
	if (mtp)
		adb_device();
	CHECK(read(fd, buf, 512) == sizeof(command) && !memcmp(buf, command, sizeof(command)));
	CHECK(ioctl(fd, MTP_SEND_FILE_WITH_HEADER, &range) == 0);
	CHECK(ftruncate(range.fd, 0) == 0);
	CHECK(ioctl(fd, MTP_RECEIVE_FILE, &range) == 0);
	CHECK(pread(range.fd, buf, sizeof(buf), range.offset) == sizeof(buf));
	CHECK(!memcmp(buf, object, sizeof(buf)));
	close(range.fd);
	CHECK(ioctl(fd, MTP_SEND_EVENT, &notice) == 0);
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	put(PORT "bConfigurationValue", "-1");
	expect_event(events, "CONNECTED");
	state_is("CONNECTED");
	put(PORT "bConfigurationValue", "1");
	expect_event(events, "CONFIGURED");
	state_is("CONFIGURED");
	put(GADGET "UDC", mtp ? "none" : "\n");
	expect_event(events, "DISCONNECTED");
	state_is("DISCONNECTED");
	close(events);
	if (mtp) {
		CHECK(unlink(ADB_LINK) == 0);
		close(ep0);
		puts("Composite MTP + FunctionFS ADB: WinUSB GUID and two bulk directions passed");
	}
	CHECK(unlink(LINK) == 0);
	CHECK(write(fd, command, sizeof(command)) == -1 && errno == ENODEV);
	while (access(PORT "devnum", F_OK) == 0)
		usleep(10000);
}

int main(void)
{
	alarm(30);
	for (size_t i = 0; i < sizeof(object); ++i)
		object[i] = (i ^ (i >> 8)) & 255;
	put(GADGET "idVendor", "0x2717");
	put(GADGET "idProduct", "0xff48");
	put(GADGET "os_desc/use", "1");
	put(GADGET "os_desc/b_vendor_code", "1");
	put(GADGET "os_desc/qw_sign", "MSFT100");
	CHECK(mkdir(GADGET "configs/b.1", 0770) == 0);
	CHECK(symlink(GADGET "configs/b.1", OS_LINK) == 0);
	CHECK(mkdir(GADGET "functions/mtp.gs0", 0770) == 0);
	CHECK(mkdir(GADGET "functions/ptp.gs1", 0770) == 0);
	put(GADGET "functions/mtp.gs0/os_desc/interface.MTP/compatible_id", "MTP");
	CHECK(device_node(MTP_DEV, TRANSPORT, S_IFCHR) == 0);
	int fd = open(TRANSPORT, O_RDWR);
	CHECK(fd >= 0 && open(TRANSPORT, O_RDWR) == -1 && errno == EBUSY);
	CHECK(ioctl(fd, _IO('M', 99)) == -1 && errno == ENOTTY);
	session(fd, GADGET "functions/mtp.gs0", 1);
	session(fd, GADGET "functions/ptp.gs1", 0);
	CHECK(rmdir(GADGET "functions/mtp.gs0") == 0);
	CHECK(rmdir(GADGET "functions/ptp.gs1") == 0);
	CHECK(access(MTP_DEV, F_OK) == -1 && errno == ENOENT);
	CHECK(unlink(TRANSPORT) == 0);
	CHECK(mkdir(GADGET "functions/mtp.gs0", 0770) == 0);
	CHECK(device_node(MTP_DEV, TRANSPORT, S_IFCHR) == 0);
	int fresh = open(TRANSPORT, O_RDWR);
	CHECK(fresh >= 0 && write(fd, command, sizeof(command)) == -1 && errno == ENODEV);
	close(fresh);
	close(fd);
	CHECK(rmdir(GADGET "functions/mtp.gs0") == 0);
	CHECK(access(MTP_DEV, F_OK) == -1 && errno == ENOENT);
	CHECK(unlink(TRANSPORT) == 0);
	CHECK(unlink(OS_LINK) == 0);
	CHECK(rmdir(GADGET "configs/b.1") == 0);
	printf("%zu-bit MTP/PTP: command, file upload/download, event, USB_STATE, disconnect and rebind passed\n",
	       sizeof(void *) * 8);
	return 0;
}
