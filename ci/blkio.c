// SPDX-License-Identifier: GPL-2.0-only
/* CI init already mounted the v1 hierarchy; storage created /dev/vda. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "blkio %s:%d: %s (%m)\n", __FILE__, __LINE__, #expr); \
	exit(1); \
} } while (0)

#define ROOT "/dev/blkio/"
#define BG ROOT "background/"
#define DISK "/dev/vda"
#define BLOCK 4096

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

static unsigned int get(const char *path)
{
	unsigned int value;
	FILE *fp = fopen(path, "r");

	CHECK(fp && fscanf(fp, "%u", &value) == 1);
	fclose(fp);
	return value;
}

static unsigned long long read_bytes(dev_t dev)
{
	char line[128], device[32], id[32];
	unsigned long long bytes;
	FILE *fp = fopen(BG "blkio.bfq.io_service_bytes", "r");

	CHECK(fp);
	snprintf(id, sizeof(id), "%u:%u", major(dev), minor(dev));
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "%31s Read %llu", device, &bytes) == 2 &&
		    (!strcmp(device, id) || !strcmp(device, "vda"))) {
			fclose(fp);
			return bytes;
		}
	}
	CHECK(!ferror(fp));
	fclose(fp);
	return 0;
}

static void exercise(void)
{
	static char buf[BLOCK] __attribute__((aligned(BLOCK)));
	struct stat st;
	int status;

	CHECK(stat(DISK, &st) == 0 && S_ISBLK(st.st_mode));
	unsigned long long before = read_bytes(st.st_rdev);
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		int fd = open(DISK, O_RDONLY | O_DIRECT);

		/* Exercise both sides of the root leaf and a live queue move. */
		CHECK(fd >= 0 && pread(fd, buf, BLOCK, 0) == BLOCK);
		set(BG "cgroup.procs", "0", 0);
		CHECK(pread(fd, buf, BLOCK, BLOCK) == BLOCK);
		set(BG "blkio.group_idle", "250", 0);
		CHECK(pread(fd, buf, BLOCK, 2 * BLOCK) == BLOCK);
		set(ROOT "cgroup.procs", "0", 0);
		CHECK(pread(fd, buf, BLOCK, 3 * BLOCK) == BLOCK);
		close(fd);
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(read_bytes(st.st_rdev) >= before + 2 * BLOCK);
	CHECK(get(BG "blkio.group_idle") == 250);
	set(BG "blkio.group_idle", "0", 0);
}

int main(void)
{
	char line[256];
	FILE *fp = fopen("/sys/block/vda/queue/scheduler", "r");

	CHECK(fp && fgets(line, sizeof(line), fp) && strstr(line, "[bfq]"));
	fclose(fp);
	CHECK(mkdir(BG, 0755) == 0);
	CHECK(get(ROOT "blkio.weight") == 1000 && get(BG "blkio.weight") == 500);
	CHECK(get(BG "blkio.group_idle") == 8000);
	set(ROOT "blkio.weight", "700", 0);
	CHECK(get(ROOT "blkio.weight") == 700);

	/* Stock init.rc:263-267. Both child names program one BFQ entity. */
	set(ROOT "blkio.weight", "1000", 0);
	set(BG "blkio.weight", "200", 0);
	CHECK(get(BG "blkio.bfq.weight") == 200);
	set(BG "blkio.bfq.weight", "10", 0);
	set(ROOT "blkio.group_idle", "0", 0);
	set(BG "blkio.group_idle", "0", 0);
	set(ROOT "blkio.weight", "1001", ERANGE);
	set(BG "blkio.weight", "9", ERANGE);
	set(BG "blkio.bfq.weight", "0", ERANGE);
	set(BG "blkio.group_idle", "4294967296", ERANGE);
	CHECK(get(ROOT "blkio.weight") == 1000 && get(BG "blkio.weight") == 10);
	CHECK(get(BG "blkio.bfq.weight") == 10);
	CHECK(!get(ROOT "blkio.group_idle") && !get(BG "blkio.group_idle"));
	exercise();
	CHECK(rmdir(BG) == 0);
	puts("blkio: vda BFQ, Android weights and group idle, background direct reads accounted");
	return 0;
}
