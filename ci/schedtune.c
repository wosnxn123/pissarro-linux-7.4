// SPDX-License-Identifier: GPL-2.0-only
/* CI namespace only. Test the vendor controller independently of CPU cgroups. */
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <linux/sched/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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

static void check_thread_cap(void)
{
	struct sched_attr attr = {
		.size = sizeof(attr), .sched_flags = SCHED_FLAG_UTIL_CLAMP_MAX,
		.sched_util_max = 512,
	};
	int status;
	pid_t child = fork();

	CHECK(child >= 0);
	if (!child) {
		/* Same boosted group as the parent, but an independent task cap. */
		CHECK(syscall(SYS_sched_setattr, 0, &attr, 0) == 0);
		effective(512, 512);
		set("/dev/stune/tasks", "0", 0);
		effective(0, 512);
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	effective(768, 768);
	puts("SchedTune: capped worker and background move isolated from boosted parent");
}

#define FREEZER "/sys/fs/cgroup"
#define FROZEN_GROUP FREEZER "/app"
#define STATE FROZEN_GROUP "/freezer.state"

static void check_freezer(void)
{
	const unsigned long flags = MS_NOSUID | MS_NOEXEC | MS_NODEV;
	struct stat st;
	int ready[2], resume[2], status;
	char state[16], byte;
	pid_t child;

	/* Xiaomi's cgroups_v1.json still mounts cgroup2 for BPF. Its init
	 * calls lchown on the existing sysfs directory before mounting v1.
	 */
	CHECK(mkdir("/dev/cg2_bpf", 0755) == 0);
	CHECK(mount("none", "/dev/cg2_bpf", "cgroup2", flags, "memory_recursiveprot") == 0);
	CHECK(lchown(FREEZER "/.", 1000, 1000) == 0 && chmod(FREEZER, 0755) == 0);
	CHECK(stat(FREEZER, &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000);
	CHECK(mount("none", FREEZER, "cgroup", flags, "freezer") == 0);
	CHECK(mkdir(FROZEN_GROUP, 0755) == 0);
	CHECK(pipe(ready) == 0 && pipe(resume) == 0);
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(ready[0]);
		close(resume[1]);
		set(FROZEN_GROUP "/tasks", "0", 0);
		CHECK(write(ready[1], "R", 1) == 1);
		CHECK(read(resume[0], &byte, 1) == 1 && byte == 'T');
		_exit(0);
	}
	close(ready[1]);
	close(resume[0]);
	CHECK(read(ready[0], &byte, 1) == 1 && byte == 'R');
	close(ready[0]);
	set(STATE, "FROZEN", 0);
	for (int i = 0; ; i++) {
		FILE *fp = fopen(STATE, "r");

		CHECK(fp && fscanf(fp, "%15s", state) == 1);
		fclose(fp);
		if (!strcmp(state, "FROZEN"))
			break;
		CHECK(!strcmp(state, "FREEZING") && i < 500);
		usleep(10000);
	}
	CHECK(write(resume[1], "T", 1) == 1);
	close(resume[1]);
	CHECK(waitpid(child, &status, WNOHANG) == 0);
	set(STATE, "THAWED", 0);
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(rmdir(FROZEN_GROUP) == 0);
	puts("Android freezer: cgroup2 coexistence, ownership, v1 freeze and thaw passed");
}

int main(void)
{
	check_freezer();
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
	check_thread_cap();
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
