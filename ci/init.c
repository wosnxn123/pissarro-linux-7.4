// SPDX-License-Identifier: GPL-2.0-only
/* CI initramfs only. No phone partitions or firmware are attached. */
#include <fcntl.h>
#include <linux/android/binder.h>
#include <linux/dm-ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/utsname.h>
#include <unistd.h>

static void fail(const char *message)
{
	perror(message);
	reboot(RB_POWER_OFF);
	_exit(1);
}

static void check_binder(const char *path)
{
	struct binder_version version = {};
	int fd = open(path, O_RDWR | O_CLOEXEC);

	if (fd < 0 || ioctl(fd, BINDER_VERSION, &version) < 0)
		fail(path);
	printf("%s protocol %d\n", path, version.protocol_version);
	if (version.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION)
		fail("unexpected Binder ABI");
	close(fd);
}

static void check_mapper(void)
{
	static union {
		struct dm_ioctl io;
		char buf[16384];
	} list;
	struct dm_ioctl *io = &list.io;
	int fd = open("/dev/mapper/control", O_RDWR);
	unsigned int seen = 0;
	const char *required[] = { "verity", "default-key", "user", "crypt", "snapshot" };

	io->version[0] = DM_VERSION_MAJOR;
	io->data_size = sizeof(list);
	io->data_start = sizeof(*io);
	if (fd < 0 || ioctl(fd, DM_LIST_VERSIONS, io) < 0 || (io->flags & DM_BUFFER_FULL_FLAG))
		fail("DM_LIST_VERSIONS");
	for (unsigned int pos = io->data_start; pos < io->data_size;) {
		struct dm_target_versions *t = (void *)(list.buf + pos);

		for (size_t i = 0; i < sizeof(required) / sizeof(*required); i++) {
			if (!strcmp(required[i], t->name)) {
				printf("dm-%s %u.%u.%u\n", t->name, t->version[0], t->version[1], t->version[2]);
				seen |= 1U << i;
			}
		}
		if (!t->next)
			break;
		pos += t->next;
	}
	if (seen != (1U << (sizeof(required) / sizeof(*required))) - 1)
		fail("missing Android device-mapper target");
	close(fd);
}

int main(void)
{
	struct utsname uts;

	setbuf(stdout, NULL);
	if (uname(&uts) < 0 || strncmp(uts.release, "7.4", 3) || sysconf(_SC_PAGESIZE) != 4096)
		fail("kernel identification");
	printf("%s %s; 4 KiB pages\n", uts.release, uts.machine);
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0 ||
	    mount("binder", "/binderfs", "binder", 0, NULL) < 0 ||
	    mount("selinuxfs", "/selinux", "selinuxfs", 0, NULL) < 0 ||
	    mount("configfs", "/config", "configfs", 0, NULL) < 0)
		fail("Android filesystems");
	check_binder("/binderfs/binder");
	check_binder("/binderfs/hwbinder");
	check_binder("/binderfs/vndbinder");
	check_mapper();
	if (access("/selinux/enforce", F_OK) || access("/config/usb_gadget", F_OK))
		fail("SELinux or gadget configfs missing");
	puts("PASS: Pissarro kernel VM smoke");
	reboot(RB_POWER_OFF);
	return 1;
}
