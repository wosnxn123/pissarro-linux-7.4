// SPDX-License-Identifier: GPL-2.0-only
/* CI-only PID 1. The VM has no drives. Its PSCI warm reset must retain pstore. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

#include "device_node.h"

#define CHECK(expr) do { if (!(expr)) { perror(#expr); reboot(RB_POWER_OFF); _exit(1); } } while (0)
#define PSTORE "/sys/fs/pstore/"

static void check_cma(void)
{
	FILE *meminfo = fopen("/proc/meminfo", "r");
	char line[128];
	unsigned long total = 0;

	CHECK(meminfo);
	while (fgets(line, sizeof(line), meminfo))
		if (sscanf(line, "CmaTotal: %lu kB", &total) == 1)
			break;
	fclose(meminfo);
	/* 848 MiB from the phone's table plus the VM's explicit 16 MiB.
	 * The additional fixed and no-map regions must not become CMA.
	 */
	printf("CmaTotal: %lu KiB\n", total);
	CHECK(total == (848 + 16) * 1024);
	CHECK(access("/sys/class/dma_heap/default_cma_region/dev", F_OK) == 0);
	CHECK(access("/sys/class/dma_heap/zmc-default", F_OK) < 0 && errno == ENOENT);
}

static void write_record(const char *dev, const char *text)
{
	int fd = open(dev, O_WRONLY);

	CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	CHECK(close(fd) == 0);
}

int main(void)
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
	CHECK(mount("pstore", PSTORE, "pstore", 0, NULL) == 0);
	check_cma();
	previous = fopen(message, "r");
	if (!previous) {
		CHECK(errno == ENOENT && access(console, F_OK) < 0 && errno == ENOENT);
		CHECK(device_node("/sys/class/pmsg/pmsg0/dev", "/dev/pmsg0", S_IFCHR) == 0);
		CHECK(device_node("/sys/class/mem/kmsg/dev", "/dev/kmsg", S_IFCHR) == 0);
		write_record("/dev/pmsg0", marker);
		write_record("/dev/kmsg", "<5>Pissarro console before warm reset\n");
		puts("Requesting PSCI warm reset");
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
	reboot(RB_POWER_OFF);
	return 1;
}
