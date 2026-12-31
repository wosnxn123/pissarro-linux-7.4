// SPDX-License-Identifier: GPL-2.0-only
/* CI-only PID 1. The VM has no drives. Its PSCI warm reset must retain pstore. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <termios.h>
#include <unistd.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { perror(#expr); reboot(RB_POWER_OFF); _exit(1); } } while (0)
#define PSTORE "/sys/fs/pstore/"

static void check_soc_attr(const char *path, const char *expected)
{
	FILE *f = fopen(path, "r");
	char value[80];

	CHECK(f && fgets(value, sizeof(value), f) && !strcmp(value, expected));
	CHECK(fgetc(f) == EOF && feof(f));
	fclose(f);
}

static void check_cma(unsigned int expected_mib, int default_pool)
{
	FILE *meminfo = fopen("/proc/meminfo", "r");
	char line[128];
	unsigned long total = ~0UL;

	CHECK(meminfo);
	while (fgets(line, sizeof(line), meminfo))
		if (sscanf(line, "CmaTotal: %lu kB", &total) == 1)
			break;
	fclose(meminfo);
	printf("CmaTotal: %lu KiB\n", total);
	CHECK(total == expected_mib * 1024);
	if (default_pool)
		CHECK(access("/sys/class/dma_heap/default_cma_region/dev", F_OK) == 0);
	else
		CHECK(access("/sys/class/dma_heap/default_cma_region/dev", F_OK) < 0 && errno == ENOENT);
	CHECK(access("/sys/class/dma_heap/zmc-default", F_OK) < 0 && errno == ENOENT);
}

static void write_record(const char *dev, const char *text)
{
	int fd = open(dev, O_WRONLY);

	CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	CHECK(close(fd) == 0);
}

int main(int argc, char **argv)
{
	static const char marker[] = "Pissarro pmsg before warm reset\n";
	const char *console = PSTORE "console-ramoops-0";
	const char *message = PSTORE "pmsg-ramoops-0";
	char line[512];
	FILE *previous;
	int found = 0;

	setbuf(stdout, NULL);
	CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
	CHECK(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0);
	if (argc == 2) {
		CHECK(access("/sys/devices/soc0", F_OK) < 0 && errno == ENOENT);
		if (!strcmp(argv[1], "face")) {
			/* 513 + 128 rounded up to 16 MiB, plus explicit cma=16M. */
			check_cma(656 + 16, 1);
		} else {
			CHECK(!strcmp(argv[1], "invalid"));
			check_cma(0, 0);
		}
		puts("PASS: alternate SSMR layout");
		tcdrain(STDOUT_FILENO);
		reboot(RB_POWER_OFF);
		return 1;
	}
	CHECK(argc == 1);
	check_soc_attr("/sys/devices/soc0/family", "Mediatek\n");
	check_soc_attr("/sys/devices/soc0/soc_id", "MT6877\n");
	check_soc_attr("/sys/devices/soc0/machine", "Xiaomi Redmi Note 11 Pro (pissarro)\n");
	CHECK(access("/sys/devices/soc1", F_OK) < 0 && errno == ENOENT);
	puts("Pissarro soc0: Mediatek MT6877, separate handset model");
	/* The stock 848 MiB window yields only 416 + 64 + 128 MiB. */
	check_cma(608, 0);
	CHECK(mount("pstore", PSTORE, "pstore", 0, NULL) == 0);
	previous = fopen(message, "r");
	if (!previous) {
		CHECK(errno == ENOENT && access(console, F_OK) < 0 && errno == ENOENT);
		CHECK(device_node("/sys/class/pmsg/pmsg0/dev", "/dev/pmsg0", S_IFCHR) == 0);
		CHECK(device_node("/sys/class/mem/kmsg/dev", "/dev/kmsg", S_IFCHR) == 0);
		write_record("/dev/pmsg0", marker);
		write_record("/dev/kmsg", "<5>Pissarro console before warm reset\n");
		puts("Requesting PSCI warm reset");
		tcdrain(STDOUT_FILENO);
		CHECK(reboot(RB_AUTOBOOT) == 0);
		return 1;
	}
	CHECK(fgets(line, sizeof(line), previous) && !strcmp(line, marker));
	CHECK(fgetc(previous) == EOF && feof(previous));
	fclose(previous);
	previous = fopen(console, "r");
	CHECK(previous);
	while (fgets(line, sizeof(line), previous))
		if (strstr(line, "Pissarro console before warm reset"))
			found = 1;
	fclose(previous);
	CHECK(found);
	puts("PASS: private CMA and warm-reset pmsg + console");
	tcdrain(STDOUT_FILENO);
	reboot(RB_POWER_OFF);
	return 1;
}
