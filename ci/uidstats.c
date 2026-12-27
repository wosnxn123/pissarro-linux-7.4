// SPDX-License-Identifier: GPL-2.0-only
/* Android UID accounting ABI, CI initramfs only. */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define APP_UID 10123
#define SET "/proc/uid_procstat/set"
#define REMOVE "/proc/uid_cputime/remove_uid_range"
#define CPU "/proc/uid_cputime/show_uid_stat"
#define IO "/proc/uid_io/stats"

typedef unsigned long long counter;

struct stats {
	counter user, system;
	counter fr, fw, frb, fwb, br, bw, brb, bwb, fsync, bsync;
};

static pid_t child;

static void cleanup(void)
{
	if (child > 0) {
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
	}
}

static void control(const char *path, const char *input, int invalid)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		err(1, "%s", path);
	n = write(fd, input, strlen(input));
	if (invalid) {
		if (n != -1 || errno != EINVAL)
			errx(1, "%s failed to reject '%s' with EINVAL", path, input);
	} else if (n != (ssize_t)strlen(input)) {
		err(1, "%s: %s", path, input);
	}
	close(fd);
}

static void read_row(const char *path, unsigned int id, struct stats *s, int present)
{
	FILE *f = fopen(path, "r");
	char line[512], tail;
	unsigned int uid;
	int found = 0;

	if (!f)
		err(1, "%s", path);
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%u", &uid) != 1)
			errx(1, "%s: bad UID: %s", path, line);
		if (id != uid)
			continue;
		found++;
		if (!strcmp(path, CPU)) {
			if (sscanf(line, "%u: %llu %llu %c", &uid, &s->user, &s->system,
				   &tail) != 3)
				errx(1, "bad CPU row: %s", line);
		} else if (sscanf(line, "%u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %c",
				  &uid, &s->fr, &s->fw, &s->frb, &s->fwb,
				  &s->br, &s->bw, &s->brb, &s->bwb,
				  &s->fsync, &s->bsync, &tail) != 11) {
			errx(1, "bad I/O row: %s", line);
		}
	}
	if (ferror(f))
		err(1, "%s", path);
	fclose(f);
	if (found != present)
		errx(1, "%s: UID %u appeared %d times, expected %d", path, id, found, present);
}

static struct stats snapshot(unsigned int id, int present)
{
	struct stats s = { 0 };

	read_row(CPU, id, &s, present);
	read_row(IO, id, &s, present);
	return s;
}

static counter expect_work(counter previous, unsigned int fg, unsigned int bg,
			   unsigned int fsyncs, unsigned int bsyncs)
{
	struct stats s = snapshot(APP_UID, 1);
	counter cpu = s.user + s.system;

	if (cpu < previous + 5000 || s.fr != fg || s.fw != fg || s.br != bg ||
	    s.bw != bg || s.fsync != fsyncs || s.bsync != bsyncs)
		errx(1, "UID stats: CPU %llu -> %llu us, fg %llu/%llu/%llu bg %llu/%llu/%llu",
		     previous, cpu, s.fr, s.fw, s.fsync, s.br, s.bw, s.bsync);
	return cpu;
}

static counter process_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t))
		err(1, "process CPU clock");
	return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

static void work(int fd, size_t size, int data_only)
{
	char buf[8192] = { 42 };
	counter start = process_ns();

	if (pwrite(fd, buf, size, 0) != (ssize_t)size ||
	    (data_only ? fdatasync(fd) : fsync(fd)) ||
	    pread(fd, buf, size, 0) != (ssize_t)size)
		err(1, "tmpfs workload");
	while (process_ns() - start < 25000000)
		;
}

static void worker(int fd)
{
	if (setuid(APP_UID))
		err(1, "setuid");
	if (open(SET, O_WRONLY) != -1 || errno != EACCES ||
	    open(REMOVE, O_WRONLY) != -1 || errno != EACCES)
		errx(1, "app UID has access to global controls");
	work(fd, 512, 0);
	raise(SIGSTOP);
	work(fd, 4096, 0);
	raise(SIGSTOP);
	work(fd, 8192, 1);
	raise(SIGSTOP);
	work(fd, 2048, 0);
	_exit(0);
}

static void wait_stopped(void)
{
	int status;

	if (waitpid(child, &status, WUNTRACED) != child)
		err(1, "wait for worker");
	if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP)
		errx(1, "worker did not stop: %#x", status);
}

int main(void)
{
	int fd, status;
	siginfo_t info;
	counter cpu;
	struct stats s;

	fd = open("/dev/uidstats.tmp", O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0 || unlink("/dev/uidstats.tmp"))
		err(1, "create private tmpfs file");
	if (atexit(cleanup))
		errx(1, "atexit");
	child = fork();
	if (child < 0)
		err(1, "fork");
	if (!child)
		worker(fd);
	close(fd);

	wait_stopped();
	expect_work(0, 512, 0, 1, 0);
	control(SET, "10123 1", 0);
	control(REMOVE, "10123-10123\n", 0);
	s = snapshot(APP_UID, 1);
	if (s.user || s.system || s.fr || s.fw || s.br || s.bw || s.fsync || s.bsync)
		errx(1, "live UID reset retained activity");

	kill(child, SIGCONT);
	wait_stopped();
	/* State change, not a stats read, must close out the foreground I/O. */
	control(SET, "10123 1\n", 0);
	cpu = expect_work(0, 4096, 0, 1, 0);
	control(SET, "10123 2", 1);
	control(SET, "10123 0junk", 1);
	kill(child, SIGCONT);
	wait_stopped();
	cpu = expect_work(cpu, 4096, 8192, 1, 1);

	control(SET, "10123 0", 0);
	kill(child, SIGCONT);
	if (waitid(P_PID, child, &info, WEXITED | WNOWAIT) ||
	    info.si_code != CLD_EXITED || info.si_status)
		errx(1, "worker did not exit cleanly");
	cpu = expect_work(cpu, 6144, 8192, 2, 1);
	if (waitpid(child, &status, 0) != child)
		err(1, "reap worker");
	child = 0;

	control(REMOVE, "10123", 1);
	control(REMOVE, "10124-10123", 1);
	control(REMOVE, "10123--1", 1);
	control(REMOVE, "10123-4294967296", 1);
	s = snapshot(APP_UID, 1);
	if (s.user + s.system != cpu || s.fr != 6144 || s.fw != 6144 ||
	    s.br != 8192 || s.bw != 8192 || s.fsync != 2 || s.bsync != 1)
		errx(1, "UID accounting changed after reaping worker");

	control(SET, "10124 1", 0);
	control(SET, "10125 1", 0);
	control(REMOVE, "10123-10124", 0);
	snapshot(APP_UID, 0);
	snapshot(APP_UID + 1, 0);
	snapshot(APP_UID + 2, 1);
	control(REMOVE, "10125-10125", 0);
	printf("Android UID foreground/background I/O and CPU (%llu us), exit and removal passed\n", cpu);
	return 0;
}
