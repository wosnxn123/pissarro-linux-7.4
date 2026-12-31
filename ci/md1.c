// SPDX-License-Identifier: GPL-2.0-only
/* PID 1 in the isolated LK metadata tests. No modem, storage or network. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <termios.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	char text[128], expected[128];
	const char *path = "/sys/kernel/ccci/lk_md";
	FILE *f;

	setbuf(stdout, NULL);
	if (argc != 2 || mount("sysfs", "/sys", "sysfs", 0, NULL))
		goto out;
	if (!strcmp(argv[1], "absent")) {
		if (!access(path, F_OK) || errno != ENOENT)
			goto out;
	} else {
		if (!strcmp(argv[1], "00000000"))
			strcpy(expected, "LK Load MD:[Disabled](0x00000000)\n");
		else
			snprintf(expected, sizeof(expected), "LK Load MD:[Enabled](0x%s)\n%s\n", argv[1],
				 !strcmp(argv[1], "00000001") ? "LK load MD success!" : "LK load MD has error:");
		f = fopen(path, "r");
		if (!f) {
			perror(path);
			goto out;
		}
		size_t n = fread(text, 1, sizeof(text) - 1, f);
		text[n] = 0;
		if (!feof(f) || n != strlen(expected) || memcmp(text, expected, n)) {
			fprintf(stderr, "Expected %sGot %s", expected, text);
			goto out;
		}
		fclose(f);
	}
	if (!access("/sys/kernel/ccci/boot", F_OK) || errno != ENOENT)
		goto out;
	printf("PASS: LK MD1 status %s\n", argv[1]);
out:
	/* reboot() does not drain the emulated PL011 transmit queue. */
	tcdrain(STDOUT_FILENO);
	reboot(RB_POWER_OFF);
	return 1;
}
