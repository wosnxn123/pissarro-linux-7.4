// SPDX-License-Identifier: GPL-2.0-only
/* RAM-only diagnostic PID 1. No block nodes, Android init, shell, network,
 * command parser, serial console, or automatic restart. Report progress on
 * the kernel log and an output-only CDC ACM tty, even without a display.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/utsname.h>
#include <termios.h>
#include <unistd.h>

#include "device_node.h"

#define DT "/sys/firmware/devicetree/base/"
#define G "/config/usb_gadget/probe/"
#define TTY "/dev/ttyGS0"

static int logfd = -1;

static void report(const char *message)
{
	if (logfd >= 0)
		dprintf(logfd, "<5>pissarro-probe: %s\n", message);
	else
		dprintf(STDOUT_FILENO, "pissarro-probe: %s\n", message);
}

static _Noreturn void stop(const char *why)
{
	report(why);
	for (;;)
		pause();
}

static int attr_is(const char *path, const char *value, size_t size)
{
	char buf[32];
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	ssize_t n = read(fd, buf, sizeof(buf));
	close(fd);
	return n == (ssize_t)size && !memcmp(buf, value, size);
}

static int no_disks(void)
{
	DIR *dir = opendir("/sys/block");
	struct dirent *d;
	if (!dir)
		return 0;
	errno = 0;
	while ((d = readdir(dir))) {
		const char *name = d->d_name;
		if (name[0] == '.')
			continue;
		if (strncmp(name, "loop", 4) && strncmp(name, "zram", 4))
			break;
		if (!name[4] || name[4 + strspn(name + 4, "0123456789")])
			break;
	}
	int clean = !d && !errno;
	closedir(dir);
	return clean;
}

static void require_profile(void)
{
	static const char *const hosts[] = {
		DT "ufshci@11270000/", DT "msdc@11230000/", DT "msdc@11240000/",
	};
	char path[128];

	if (access(DT "xiaomi,ram-probe", F_OK))
		stop("refused: not the RAM probe tree");
	if (!access(DT "aliases/bootdevice", F_OK) || errno != ENOENT)
		stop("refused: bootdevice alias");
	for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
		snprintf(path, sizeof(path), "%sstatus", hosts[i]);
		if (!attr_is(path, "disabled", sizeof("disabled")))
			stop("refused: controller not disabled");
		snprintf(path, sizeof(path), "%scompatible", hosts[i]);
		if (!access(path, F_OK) || errno != ENOENT)
			stop("refused: controller still has a driver match");
	}
	if (!no_disks())
		stop("refused: block device present");
}

static void put(const char *file, const char *value)
{
	int fd = open(file, O_WRONLY);
	if (fd < 0 || write(fd, value, strlen(value)) != (ssize_t)strlen(value) || close(fd))
		stop(file);
}

/* The peripheral mode DT has one UDC. A missing PHY or PMIC can defer
 * registration, but two controllers would make the status signal ambiguous. */
static void bind_udc(char *name, size_t size)
{
	for (;;) {
		DIR *dir = opendir("/sys/class/udc");
		struct dirent *d;
		if (!dir)
			stop("UDC class not registered");
		errno = 0;
		while ((d = readdir(dir))) {
			if (d->d_name[0] == '.')
				continue;
			if (*name || strlen(d->d_name) >= size)
				stop("ambiguous UDC");
			strcpy(name, d->d_name);
		}
		if (errno)
			stop("cannot list UDCs");
		closedir(dir);
		if (*name)
			break;
		sleep(1);
	}
	require_profile();
	put(G "UDC", name);
}

static int open_output(void)
{
	struct termios t;
	int fd = open(TTY, O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd < 0 || tcgetattr(fd, &t))
		stop("cannot open ACM output");
	cfmakeraw(&t);
	if (tcsetattr(fd, TCSANOW, &t) || tcgetattr(fd, &t) || (t.c_lflag & (ECHO | ECHONL)))
		stop("cannot disable tty echo");
	return fd;
}

int main(void)
{
	struct utsname kernel;
	unsigned long tick = 0;
	char udc[64] = {}, state[128], line[160];
	unsigned long flags = MS_NODEV | MS_NOSUID | MS_NOEXEC;

	if (getpid() != 1 || uname(&kernel) || mount("sysfs", "/sys", "sysfs", flags | MS_RDONLY, NULL))
		stop("cannot start PID 1");
	if (!device_node("/sys/class/mem/kmsg/dev", "/dev/kmsg", S_IFCHR))
		logfd = open("/dev/kmsg", O_WRONLY);
	report("PID 1 entered");
	require_profile();
	if (mount("configfs", "/config", "configfs", flags, NULL) || mkdir(G, 0700) ||
	    mkdir(G "strings/0x409", 0700) || mkdir(G "configs/c.2", 0700) ||
	    mkdir(G "functions/acm.status", 0700))
		stop("cannot create ACM gadget");
	/* Same single ACM configuration and class as Linux g_serial. */
	put(G "idVendor", "0x0525");
	put(G "idProduct", "0xa4a7");
	put(G "bDeviceClass", "2");
	put(G "strings/0x409/manufacturer", "Linux");
	put(G "strings/0x409/product", "Pissarro Linux 7.4 RAM probe");
	if (symlink(G "functions/acm.status", G "configs/c.2/acm.status") ||
	    device_node("/sys/class/tty/ttyGS0/dev", TTY, S_IFCHR))
		stop("cannot link ACM status port");
	int fd = open_output();
	report("RAM only, waiting for USB controller");
	bind_udc(udc, sizeof(udc));
	snprintf(state, sizeof(state), "/sys/class/udc/%s/state", udc);
	report("ACM bound");
	for (;;) {
		if (!no_disks()) {
			put(G "UDC", "none");
			stop("refused: late block device");
		}
		if (attr_is(state, "configured\n", strlen("configured\n"))) {
			if (fd < 0)
				fd = open_output();
			int len = snprintf(line, sizeof(line), "Pissarro %s PID1 RAM-only tick=%lu\r\n",
					   kernel.release, tick++);
			ssize_t n = write(fd, line, len);
			if (n < 0 && errno == EIO) {
				/* A host disconnect hangs up the current tty. */
				close(fd);
				fd = -1;
			} else if (n < 0 && errno != EAGAIN) {
				stop("ACM output failed");
			}
		}
		sleep(1);
	}
}
