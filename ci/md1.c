// SPDX-License-Identifier: GPL-2.0-only
/* PID 1 in the isolated LK metadata tests. No modem, storage or network. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <termios.h>
#include <unistd.h>

#define CCCI "/sys/kernel/ccci/"

static int readback(const char *path, const char *expected)
{
	char text[160];
	struct stat st;
	FILE *f = fopen(path, "r");

	if (!f || fstat(fileno(f), &st) || (st.st_mode & 0222)) {
		perror(path);
		return 0;
	}
	size_t n = fread(text, 1, sizeof(text) - 1, f);
	int ok = expected ? feof(f) && n == strlen(expected) && !memcmp(text, expected, n) :
			    !n && ferror(f) && errno == ENODATA;
	text[n] = 0;
	if (!ok)
		fprintf(stderr, "%s: expected %s; got %s\n", path, expected ?: "ENODATA", text);
	fclose(f);
	return ok;
}

int main(int argc, char **argv)
{
	char expected[160];

	setbuf(stdout, NULL);
	if (argc != 3 || mount("sysfs", "/sys", "sysfs", 0, NULL))
		goto out;
	if (!strcmp(argv[1], "absent")) {
		if (!access("/sys/kernel/ccci", F_OK) || errno != ENOENT)
			goto out;
	} else {
		if (!strcmp(argv[1], "00000000"))
			strcpy(expected, "LK Load MD:[Disabled](0x00000000)\n");
		else
			snprintf(expected, sizeof(expected), "LK Load MD:[Enabled](0x%s)\n%s\n", argv[1],
				 !strcmp(argv[1], "00000001") ? "LK load MD success!" : "LK load MD has error:");
		int enabled = !strcmp(argv[1], "00000001"), cap = atoi(argv[2]);
		if (!readback(CCCI "lk_md", expected) || !readback(CCCI "version", "6\n") ||
		    !readback(CCCI "md_en", enabled ? "E-D-D-D-D (1->5)\n" : "D-D-D-D-D (1->5)\n") ||
		    !readback(CCCI "md1_postfix", cap == 14 ? "1_unlwctg_n" : cap == 13 ? "1_unlwtg_n" : NULL))
			goto out;
		int n = snprintf(expected, sizeof(expected),
			"[modem num]:%d\n[modem en]:%d-0-0-0-0\n[MTK_ECCCI_C2K]:%d\n"
			"[ccci_drv_ver]:V2\n[MTK_MD_CAP]:%d\n", enabled, enabled, cap == 14, cap);
		snprintf(expected + n, sizeof(expected) - n, "total:%d\n", n);
		if (!readback(CCCI "kcfg_setting", expected))
			goto out;
	}
	if (!access(CCCI "boot", F_OK) || errno != ENOENT)
		goto out;
	printf("PASS: LK MD1 status %s\n", argv[1]);
out:
	/* reboot() does not drain the emulated PL011 transmit queue. */
	tcdrain(STDOUT_FILENO);
	reboot(RB_POWER_OFF);
	return 1;
}
