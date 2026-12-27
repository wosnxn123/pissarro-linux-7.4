// SPDX-License-Identifier: GPL-2.0-only
/* CI namespace only. Test the vendor controller independently of CPU cgroups. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "SchedTune %s:%d: %s (%m)\n", __FILE__, __LINE__, #expr); \
	exit(1); \
} } while (0)

#define PROFILE "/dev/stune/top-app/"
#define TUNE PROFILE "schedtune."
#define CPU "/dev/cpuctl/top-app/"

static void set(const char *path, const char *value, int error)
{
	int fd = open(path, O_WRONLY);

	CHECK(fd >= 0);
	ssize_t n = write(fd, value, strlen(value));
	if (error)
		CHECK(n == -1 && errno == error);
	else
		CHECK(n == (ssize_t)strlen(value));
	close(fd);
}

static int hint(const char *path)
{
	int value;
	FILE *fp = fopen(path, "r");

	CHECK(fp && fscanf(fp, "%d", &value) == 1);
	fclose(fp);
	return value;
}

static void effective(int min, int max)
{
	char line[200];
	int lo = -1, hi = -1;
	FILE *sched = fopen("/proc/self/sched", "r");

	CHECK(sched);
	while (fgets(line, sizeof(line), sched)) {
		if (sscanf(line, "effective uclamp.min : %d", &lo) == 1)
			continue;
		if (sscanf(line, "effective uclamp.max : %d", &hi) == 1)
			break;
	}
	fclose(sched);
	if (lo != min || hi != max)
		fprintf(stderr, "Expected %d..%d, effective %d..%d\n", min, max, lo, hi);
	CHECK(lo == min && hi == max);
}

int main(void)
{
	CHECK(mkdir(PROFILE, 0755) == 0);
	set(TUNE "util.min.pct", "25", 0);
	set(TUNE "util.max", "768", 0);
	set(TUNE "util.min", "769", EINVAL);
	set(TUNE "util.max.pct", "101", ERANGE);
	set(TUNE "boost", "101", EINVAL);
	set(TUNE "prefer_idle", "1", 0);
	CHECK(hint(CPU "cpu.uclamp.latency_sensitive") == 0);
	set(CPU "cpu.uclamp.latency_sensitive", "1", 0);
	set(CPU "cpu.uclamp.latency_sensitive", "2", EINVAL);
	set(TUNE "prefer_idle", "0", 0);
	CHECK(hint(CPU "cpu.uclamp.latency_sensitive") == 1);
	CHECK(hint(TUNE "prefer_idle") == 0);
	set(PROFILE "tasks", "0", 0);
	effective(256, 768);
	set(TUNE "util.min", "400", 0);
	effective(400, 768);
	set(TUNE "boost", "100", 0);
	effective(768, 768);
	set(CPU "cpu.uclamp.max", "50", 0);
	set(CPU "tasks", "0", 0);
	effective(512, 512);
	set("/dev/stune/tasks", "0", 0);
	effective(0, 512);
	set(CPU "cpu.uclamp.latency_sensitive", "0", 0);
	set("/dev/cpuctl/tasks", "0", 0);
	effective(0, 1024);
	CHECK(rmdir(PROFILE) == 0);
	puts("SchedTune: group moves, live clamps, boost and independent CPU limits passed");
	return 0;
}
