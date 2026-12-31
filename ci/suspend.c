// SPDX-License-Identifier: GPL-2.0-only
/* 仅供无盘 virt 来宾使用。用真实的 PM 握手和 PL031 中断检查 Android 接口。 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define REASON "/sys/kernel/wakeup_reasons/last_resume_reason"
#define TIMING "/sys/kernel/wakeup_reasons/last_suspend_time"
#define COUNT "/sys/power/wakeup_count"
#define STATE "/sys/power/state"
#define RTC "/sys/class/rtc/rtc0/"
#define BILLION 1000000000LL

static _Noreturn void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s (errno=%d)\n", what, errno);
	reboot(RB_POWER_OFF);
	_exit(1);
}

static void get(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		fail(path);
	ssize_t n = read(fd, buf, size - 1);
	if (n < 0 || (size_t)n == size - 1 || close(fd))
		fail(path);
	buf[n] = '\0';
}

static void put(const char *path, const char *value, int expected_errno)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		fail(path);
	ssize_t n = write(fd, value, strlen(value));
	if (expected_errno ? (n != -1 || errno != expected_errno) : n != (ssize_t)strlen(value))
		fail(path);
	if (close(fd))
		fail(path);
}

static long long now(clockid_t id)
{
	struct timespec t;
	if (clock_gettime(id, &t))
		fail("clock_gettime");
	return t.tv_sec * BILLION + t.tv_nsec;
}

static long long duration(const char **p, char separator)
{
	const char *start = *p;
	size_t digits = strspn(start, "0123456789");
	if (!digits || digits > 9 || start[digits] != '.')
		fail("seconds format");
	const char *ns = start + digits + 1;
	if (strspn(ns, "0123456789") != 9 || ns[9] != separator)
		fail("nanoseconds format");
	*p = ns + 10;
	return atoll(start) * BILLION + atoll(ns);
}

static void attempt(int blocked)
{
	char buf[4096], path[96];
	const char *p = buf;
	unsigned int irq;
	int end = 0;

	if (!blocked) {
		put(RTC "wakealarm", "0", 0);
		put(RTC "wakealarm", "+4", 0);
	}
	get(COUNT, buf, sizeof(buf));
	put(COUNT, buf, 0);
	if (blocked)
		put("/sys/power/wake_lock", "pissarro_ci", 0);
	long long boot = now(CLOCK_BOOTTIME), mono = now(CLOCK_MONOTONIC);
	put(STATE, "freeze", blocked ? EBUSY : 0);
	long long awake = now(CLOCK_MONOTONIC) - mono, elapsed = now(CLOCK_BOOTTIME) - boot;
	if (blocked)
		put("/sys/power/wake_unlock", "pissarro_ci", 0);
	get(REASON, buf, sizeof(buf));
	printf("resume: %s\n", buf);
	if (blocked) {
		if (strcmp(buf, "Abort: Pending Wakeup Sources: pissarro_ci"))
			fail("suspend abort attribution");
	} else {
		if (sscanf(buf, "%u rtc-pl031%n", &irq, &end) != 1 || !irq || !end || strcmp(buf + end, "\n"))
			fail("PL031 wake IRQ");
		snprintf(path, sizeof(path), "/sys/kernel/irq/%u/actions", irq);
		get(path, buf, sizeof(buf));
		if (strcmp(buf, "rtc-pl031\n"))
			fail("IRQ number does not match the RTC");
	}
	get(TIMING, buf, sizeof(buf));
	printf("active, asleep: %s", buf);
	long long active = duration(&p, ' ');
	long long asleep = duration(&p, '\n');
	/* virt 未必有能停止单调时钟的深 idle 状态，不把 WFI 时间冒充深睡。 */
	if (*p || active <= 0 || active > awake || asleep > elapsed - awake ||
	    (!blocked && active + asleep < BILLION) || (blocked && asleep))
		fail("suspend timing bounds");
}

int main(void)
{
	char buf[256];
	setbuf(stdout, NULL);
	if (getpid() != 1 || mount("sysfs", "/sys", "sysfs", 0, NULL))
		fail("VM sysfs");
	/* 无盘来宾没有 ueventd。向固件加载器明确报告缺失，避免它持有
	 * usermodehelper 读锁直到超时，导致 freeze_processes 无法继续。
	 */
	const char *loading = "/sys/class/firmware/regulatory.db/loading";
	for (int i = 0; i < 500 && access(loading, F_OK); i++)
		usleep(10000);
	put(loading, "-1", 0);
	get(RTC "name", buf, sizeof(buf));
	if (strncmp(buf, "rtc-pl031 ", strlen("rtc-pl031 ")))
		fail("not the virtual RTC");
	get(REASON, buf, sizeof(buf));
	if (buf[0])
		fail("stale IRQ on cold boot");
	get(TIMING, buf, sizeof(buf));
	if (strcmp(buf, "0.000000000 0.000000000\n"))
		fail("nonzero duration on cold boot");
	attempt(1);
	attempt(0);
	attempt(1);
	get("/sys/power/suspend_stats/success", buf, sizeof(buf));
	if (strcmp(buf, "1\n"))
		fail("suspend success count");
	get("/sys/power/suspend_stats/fail", buf, sizeof(buf));
	if (strcmp(buf, "2\n"))
		fail("suspend abort count");
	puts("PASS: wakelock abort, PL031 wake IRQ, Android suspend times and reason reset");
	reboot(RB_POWER_OFF);
	return 1;
}
