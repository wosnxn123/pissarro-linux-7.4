// SPDX-License-Identifier: GPL-2.0-only
/* QEMU virt CPUFreq policies only. Never change settings on a phone. */
#define _GNU_SOURCE
#include <err.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REMOVE "/proc/uid_cputime/remove_uid_range"
#define POLICIES "/sys/devices/system/cpu/cpufreq/policy"
#define EAS "/proc/sys/kernel/sched_energy_aware"
#define FIRST 10201U
#define SECOND 10202U

typedef unsigned long long ticks;
static const unsigned int rates[] = { 400000, 800000, 600000, 1200000 };
static pid_t child;

static void cleanup(void)
{
	if (child > 0) {
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
	}
}

static void put(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);

	if (fd < 0 || write(fd, value, strlen(value)) != (ssize_t)strlen(value) || close(fd))
		err(1, "%s <- %s", path, value);
}

static unsigned int get(const char *path)
{
	unsigned int value;
	FILE *f = fopen(path, "r");

	if (!f || fscanf(f, "%u", &value) != 1)
		errx(1, "cannot read %s", path);
	fclose(f);
	return value;
}

static void select_rate(unsigned int slot)
{
	char path[128], value[32];
	unsigned int cpu = slot / 2, current;
	FILE *f;

	snprintf(path, sizeof(path), POLICIES "%u/scaling_governor", cpu);
	put(path, "userspace");
	snprintf(path, sizeof(path), POLICIES "%u/scaling_setspeed", cpu);
	snprintf(value, sizeof(value), "%u", rates[slot]);
	put(path, value);
	snprintf(path, sizeof(path), POLICIES "%u/cpuinfo_cur_freq", cpu);
	f = fopen(path, "r");
	if (!f || fscanf(f, "%u", &current) != 1 || current != rates[slot])
		errx(1, "%s did not reach %s kHz", path, value);
	fclose(f);
}

static void pin(pid_t pid, unsigned int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	if (sched_setaffinity(pid, sizeof(mask), &mask))
		err(1, "affinity %u", cpu);
}

static ticks cpu_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
		err(1, "thread clock");
	return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

static void work(ticks duration)
{
	ticks start = cpu_ns();

	while (cpu_ns() - start < duration)
		;
}

static void check_energy(void)
{
	/* Let the topology update run, then require actual energy estimates
	 * for this task, not merely the sysctl or the registration messages.
	 */
	unsigned int seen = 0;

	for (int i = 0; i < 100 && seen != 3; i++) {
		work(1000000);
		usleep(15000);
		seen = get("/sys/module/sched_energy/parameters/candidates");
	}
	if (seen != 3 || get(EAS) != 1)
		errx(1, "EAS did not evaluate both CPU policies: %#x", seen);
	puts("EAS: schedutil evaluated both unequal-capacity CPUs for the waking worker");
}

static void worker(void)
{
	/* Only change the real UID: using effective or saved UID must fail. */
	if (setresuid(FIRST, 0, 0))
		err(1, "first UID");
	work(100000000);
	raise(SIGSTOP);
	work(100000000);
	raise(SIGSTOP);
	if (setresuid(SECOND, 0, 0))
		err(1, "second UID");
	work(100000000);
	raise(SIGSTOP);
	work(100000000);
	_exit(0);
}

static void stopped(void)
{
	int status;

	if (waitpid(child, &status, WUNTRACED) != child || !WIFSTOPPED(status) ||
	    WSTOPSIG(status) != SIGSTOP)
		errx(1, "accounting worker did not stop");
}

static void task_times(ticks *values)
{
	char path[128], header[32];
	unsigned int i, rate;
	ticks time;

	for (unsigned int thread = 0; thread < 2; thread++) {
		if (thread)
			snprintf(path, sizeof(path), "/proc/%d/task/%d/time_in_state", child, child);
		else
			snprintf(path, sizeof(path), "/proc/%d/time_in_state", child);
		FILE *f = fopen(path, "r");

		if (!f)
			err(1, "%s", path);
		for (i = 0; i < 4; i++) {
			if (!(i % 2) && (!fgets(header, sizeof(header), f) ||
			    strcmp(header, i ? "cpu1\n" : "cpu0\n")))
				errx(1, "%s: policy order", path);
			if (fscanf(f, "%u %llu", &rate, &time) != 2 || fgetc(f) != '\n' ||
			    rate != rates[i] || (thread && time != values[i]))
				errx(1, "%s: inconsistent slot %u", path, i);
			values[i] = time;
		}
		if (fgetc(f) != EOF || ferror(f))
			errx(1, "%s: unexpected tail", path);
		fclose(f);
	}
}

static void row(const char *path, const char *header, unsigned int id,
		unsigned int columns, ticks *values)
{
	char line[256], tail;
	unsigned int uid, matches = 0;
	FILE *f = fopen(path, "r");

	if (!f || !fgets(line, sizeof(line), f) || strcmp(line, header))
		errx(1, "%s: invalid header", path);
	while (fgets(line, sizeof(line), f)) {
		ticks v[4];
		int n = columns == 2 ? sscanf(line, "%u: %llu %llu %c", &uid, v, v + 1, &tail) :
			sscanf(line, "%u: %llu %llu %llu %llu %c", &uid, v, v + 1, v + 2, v + 3, &tail);

		if (n != (int)columns + 1)
			errx(1, "%s: malformed row %s", path, line);
		if (uid == id) {
			matches++;
			if (values)
				memcpy(values, v, columns * sizeof(*v));
		}
	}
	if (ferror(f) || matches != (values != NULL))
		errx(1, "%s: UID %u appeared %u times", path, id, matches);
	fclose(f);
}

static void uid_times(unsigned int uid, ticks *v)
{
	ticks policy[2], active[2], binary[4];
	char path[128];
	FILE *f;

	row("/proc/uid_time_in_state", "uid: 400000 800000 600000 1200000\n", uid, 4, v);
	row("/proc/uid_concurrent_active_time", "cpus: 2\n", uid, 2, v ? active : NULL);
	row("/proc/uid_concurrent_policy_time", "policy0: 1 policy1: 1\n", uid, 2, v ? policy : NULL);
	if (!v)
		return;
	snprintf(path, sizeof(path), "/proc/uid/%u/time_in_state", uid);
	f = fopen(path, "rb");
	if (!f || fread(binary, 1, sizeof(binary), f) != sizeof(binary) ||
	    memcmp(v, binary, sizeof(binary)) || fgetc(f) != EOF || ferror(f))
		errx(1, "%s: expected four matching native u64 counters", path);
	fclose(f);
	/* Each bucket is truncated only once when exporting USER_HZ ticks. */
	for (int i = 0; i < 2; i++) {
		ticks sum = v[2*i] + v[2*i+1];

		if (policy[i] < sum || policy[i] > sum + 1)
			errx(1, "UID %u: wrong policy%d total", uid, i);
	}
	if (active[0] + active[1] + 1 < policy[0] + policy[1] ||
	    policy[0] + policy[1] + 1 < active[0] + active[1])
		errx(1, "UID %u: inconsistent active CPU totals", uid);
}

int main(void)
{
	ticks first[4], second[4], task[4], before[4];
	int status;

	if (atexit(cleanup))
		errx(1, "atexit");
	check_energy();
	select_rate(0);
	select_rate(2);
	/* A userspace policy must not appear eligible for EAS. */
	FILE *eas = fopen(EAS, "r");
	if (!eas || fgetc(eas) != EOF || ferror(eas))
		errx(1, "EAS still eligible without schedutil");
	fclose(eas);
	pin(0, 0);
	/* A fork must not inherit its parent's charged columns. */
	work(100000000);
	child = fork();
	if (child < 0)
		err(1, "fork");
	if (!child)
		worker();
	stopped();
	uid_times(FIRST, first);
	task_times(task);
	if (first[0] < 3 || first[1] || first[2] || first[3] || task[0] < first[0] ||
	    task[0] > first[0] + 2 || task[1] || task[2] || task[3])
		errx(1, "incorrect initial rate or inherited CPU time");
	select_rate(1);
	kill(child, SIGCONT);
	stopped();
	uid_times(FIRST, first);
	task_times(task);
	if (first[1] < 3 || task[1] != first[1] || first[2] || first[3])
		errx(1, "first policy transition not accounted");
	pin(child, 1);
	kill(child, SIGCONT);
	stopped();
	uid_times(FIRST, before);
	uid_times(SECOND, second);
	task_times(task);
	if (before[0] != first[0] || before[1] != first[1] || second[0] || second[1] ||
	    second[2] < 3 || second[3] || task[1] != first[1] || task[2] < second[2])
		errx(1, "real UID change moved past CPU time");
	put(REMOVE, "10202-10202");
	uid_times(SECOND, NULL);
	select_rate(3);
	kill(child, SIGCONT);
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
		errx(1, "accounting worker exit");
	child = 0;
	uid_times(SECOND, second);
	uid_times(FIRST, first);
	if (memcmp(first, before, sizeof(first)) || second[0] || second[1] || second[2] || second[3] < 3)
		errx(1, "stale counters after UID reset or task exit");
	/* Apply the policy ceiling while the big policy is at its top rate. */
	put(POLICIES "1/scaling_max_freq", "600000");
	/* freq_qos schedules the policy refresh on a workqueue. */
	for (int i = 0; get(POLICIES "1/cpuinfo_cur_freq") != 600000; i++) {
		if (i == 100)
			errx(1, "upper policy limit did not clamp the current frequency");
		usleep(10000);
	}
	puts("EAS: userspace governor fallback and big-policy ceiling passed");
	put(REMOVE, "10201-10202");
	uid_times(FIRST, NULL);
	uid_times(SECOND, NULL);
	puts("CPU time: two policies, transitions, thread, real UID change, reset and exit passed");
	return 0;
}
