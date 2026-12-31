// SPDX-License-Identifier: GPL-2.0-only
/* Host side of the RAM diagnostic test, appended by CI only. Use a second
 * process so the very same /init is PID 1 and owns the only ACM function. */
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <termios.h>
#include <unistd.h>

#include "device_node.h"

#define PORT "/sys/bus/usb/devices/1-1/"
#define CHECK(expr) do { if (!(expr)) { \
	dprintf(2, "USB host %d: %s failed (%m)\n", __LINE__, #expr); \
	reboot(RB_POWER_OFF); _exit(1); } } while (0)

static int matches(const char *file, const char *expected)
{
	char value[128] = {};
	int fd = open(file, O_RDONLY);
	if (fd < 0)
		return 0;
	ssize_t n = read(fd, value, sizeof(value) - 1);
	close(fd);
	return n > 0 && !strcmp(value, expected);
}

static void host(void)
{
	unsigned char desc[512];
	int in = 0, out = 0, control = 0, data = -1;
	struct utsname u;

	alarm(20);
	while (!matches(PORT "bConfigurationValue", "2\n"))
		usleep(10000);
	CHECK(matches(PORT "product", "Pissarro Linux 7.4 RAM probe\n"));
	CHECK(matches(PORT "idVendor", "0525\n") && matches(PORT "idProduct", "a4a7\n"));
	CHECK((access(PORT "serial", F_OK) && errno == ENOENT) || matches(PORT "serial", "\n"));
	int fd = open(PORT "descriptors", O_RDONLY);
	CHECK(fd >= 0);
	int n = read(fd, desc, sizeof(desc));
	close(fd);
	CHECK(n >= USB_DT_DEVICE_SIZE + USB_DT_CONFIG_SIZE && desc[4] == USB_CLASS_COMM);
	for (int i = 0; i < n; i += desc[i]) {
		CHECK(desc[i] >= 2 && i + desc[i] <= n);
		if (desc[i + 1] == USB_DT_INTERFACE) {
			CHECK(desc[i] >= USB_DT_INTERFACE_SIZE);
			if (desc[i + 5] == USB_CLASS_COMM) {
				CHECK(desc[i + 6] == 2);
				control++;
			} else {
				CHECK(data == -1 && desc[i + 5] == USB_CLASS_CDC_DATA);
				data = desc[i + 2];
			}
		} else if (desc[i + 1] == USB_DT_ENDPOINT && data >= 0) {
			CHECK(desc[i] >= USB_DT_ENDPOINT_SIZE && (desc[i + 3] & 3) == USB_ENDPOINT_XFER_BULK);
			if (desc[i + 2] & USB_DIR_IN)
				in = desc[i + 2];
			else
				out = desc[i + 2];
		}
	}
	CHECK(control == 1 && data == 1 && in && out);
	CHECK(!device_node(PORT "dev", "/dev/host", S_IFCHR));
	fd = open("/dev/host", O_RDWR);
	CHECK(fd >= 0 && !ioctl(fd, USBDEVFS_CLAIMINTERFACE, &data));
	CHECK(!uname(&u));
	for (int tick = 0; tick < 2; tick++) {
		char buf[256], expected[160];
		int len = snprintf(expected, sizeof(expected), "Pissarro %s PID1 RAM-only tick=%d\r\n", u.release, tick);
		struct usbdevfs_bulktransfer io = { .ep = in, .len = sizeof(buf), .data = buf, .timeout = 5000 };
		CHECK(ioctl(fd, USBDEVFS_BULK, &io) == len && !memcmp(buf, expected, len));
		if (!tick) {
			/* No line discipline echo, even with input on the other pipe. */
			io.ep = out;
			io.data = "no-echo\n";
			io.len = 8;
			CHECK(ioctl(fd, USBDEVFS_BULK, &io) == 8);
		}
	}
	close(fd);
	puts("PASS: ACM-only RAM probe, PID 1, two live heartbeats and no echo");
	fflush(stdout);
	tcdrain(STDOUT_FILENO);
	reboot(RB_POWER_OFF);
	_exit(1);
}

int main(void)
{
	int fd = open("/dummy_hcd.ko", O_RDONLY);
	CHECK(fd >= 0 && !syscall(SYS_finit_module, fd, "", 0));
	close(fd);
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid)
		host();
	execl("/init", "/init", NULL);
	CHECK(0);
}
