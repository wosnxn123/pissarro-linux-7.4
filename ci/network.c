// SPDX-License-Identifier: GPL-2.0-only
/* QEMU initramfs, no external network. Exercise the netd wire ABI on lo. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <linux/netfilter_ipv6/ip6_tables.h>
#include <linux/netfilter/xt_IDLETIMER.h>
#include "../port/android/linux/include/uapi/linux/netfilter/xt_quota2.h"
#include <linux/netlink.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "network:%d: %s (%s)\n", __LINE__, #expr, strerror(errno)); \
	exit(1); } } while (0)
#define BUDGET "/proc/net/xt_quota/shared"
#define IDLE "/sys/class/xt_idletimer/timers/1"

/* The control structures are identical. The variable-size IPv4 and IPv6
 * entries differ, so populate the protocol and offsets in their own types.
 */
_Static_assert(sizeof(struct ipt_replace) == sizeof(struct ip6t_replace), "replace ABI");
_Static_assert(sizeof(struct ipt_getinfo) == sizeof(struct ip6t_getinfo), "table ABI");
_Static_assert(sizeof(struct ipt_get_entries) == sizeof(struct ip6t_get_entries), "entries ABI");

static void entry(void *buf, bool v6, size_t target, size_t next)
{
	if (v6) {
		struct ip6t_entry *e = buf;
		e->ipv6.proto = IPPROTO_UDP;
		e->ipv6.flags = IP6T_F_PROTO;
		e->target_offset = target;
		e->next_offset = next;
	} else {
		struct ipt_entry *e = buf;
		e->ip.proto = IPPROTO_UDP;
		e->target_offset = target;
		e->next_offset = next;
	}
}

static struct ipt_replace *install(bool v6)
{
	int fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_RAW, IPPROTO_RAW);
	int level = v6 ? IPPROTO_IPV6 : IPPROTO_IP;
	struct ipt_getinfo info = { .name = "filter" };
	socklen_t len = sizeof(info);
	CHECK(fd >= 0 && !getsockopt(fd, level, IPT_SO_GET_INFO, &info, &len));
	len = sizeof(struct ipt_get_entries) + info.size;
	struct ipt_get_entries *old = calloc(1, len);
	CHECK(old);
	strcpy(old->name, info.name);
	old->size = info.size;
	CHECK(!getsockopt(fd, level, IPT_SO_GET_ENTRIES, old, &len));

	size_t head = v6 ? sizeof(struct ip6t_entry) : sizeof(struct ipt_entry);
	size_t idle = sizeof(struct xt_entry_target) + XT_ALIGN(sizeof(struct idletimer_tg_info_v1));
	size_t match = sizeof(struct xt_entry_match) + XT_ALIGN(sizeof(struct xt_quota_mtinfo2));
	size_t verdict = XT_ALIGN(sizeof(struct xt_standard_target));
	size_t add = head + idle + head + match + verdict;
	struct ipt_replace *rules = calloc(1, sizeof(*rules) + info.size + add);
	struct ipt_replace *restore = calloc(1, sizeof(*restore) + info.size);
	CHECK(rules && restore);
	strcpy(restore->name, info.name);
	restore->valid_hooks = info.valid_hooks;
	restore->size = info.size;
	restore->num_entries = info.num_entries;
	memcpy(restore->hook_entry, info.hook_entry, sizeof(info.hook_entry));
	memcpy(restore->underflow, info.underflow, sizeof(info.underflow));
	memcpy(restore->entries, old->entrytable, info.size);
	free(old);
	memcpy(rules, restore, sizeof(*rules));
	rules->size += add;
	rules->num_entries += 2;
	rules->num_counters = info.num_entries;
	restore->num_counters = rules->num_entries;
	rules->counters = restore->counters = calloc(rules->num_entries, sizeof(struct xt_counters));
	CHECK(rules->counters);
	size_t pos = info.hook_entry[NF_INET_LOCAL_OUT];
	for (int h = 0; h < NF_INET_NUMHOOKS; h++) {
		if (!(info.valid_hooks & (1U << h)))
			continue;
		if (rules->hook_entry[h] > pos)
			rules->hook_entry[h] += add;
		if (rules->underflow[h] >= pos)
			rules->underflow[h] += add;
	}
	unsigned char *p = (void *)rules->entries;
	memcpy(p, restore->entries, pos);
	p += pos;
	memcpy(p + add, (unsigned char *)restore->entries + pos, info.size - pos);
	entry(p, v6, head, head + idle);
	struct xt_entry_target *t = (void *)(p + head);
	t->u.user.target_size = idle;
	t->u.user.revision = 1;
	strcpy(t->u.user.name, "IDLETIMER");
	struct idletimer_tg_info_v1 *timer = (void *)t->data;
	timer->timeout = 2;
	timer->send_nl_msg = 1;
	strcpy(timer->label, "1");
	p += head + idle;
	entry(p, v6, head + match, head + match + verdict);
	struct xt_entry_match *m = (void *)(p + head);
	m->u.user.match_size = match;
	m->u.user.revision = 3;
	strcpy(m->u.user.name, "quota2");
	struct xt_quota_mtinfo2 *q = (void *)m->data;
	strcpy(q->name, "shared");
	q->flags = XT_QUOTA_INVERT;
	q->quota = v6 ? 8000 : 84;
	struct xt_standard_target *drop = (void *)(p + head + match);
	drop->target.u.user.target_size = verdict;
	drop->verdict = -NF_DROP - 1;
	CHECK(!setsockopt(fd, level, IPT_SO_SET_REPLACE, rules, sizeof(*rules) + rules->size));
	free(rules);
	close(fd);
	return restore;
}

static void cleanup(struct ipt_replace *rules, bool v6)
{
	int fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_RAW, IPPROTO_RAW);
	CHECK(fd >= 0 && !setsockopt(fd, v6 ? IPPROTO_IPV6 : IPPROTO_IP,
		IPT_SO_SET_REPLACE, rules, sizeof(*rules) + rules->size));
	free(rules->counters);
	free(rules);
	close(fd);
}

static int listen_group(int protocol)
{
	struct sockaddr_nl nl = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int fd = socket(AF_NETLINK, SOCK_RAW, protocol);
	CHECK(fd >= 0 && !bind(fd, (void *)&nl, sizeof(nl)));
	return fd;
}

static void transition(int fd, bool active)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	char buf[4096];
	for (;;) {
		CHECK(poll(&p, 1, 6000) == 1);
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		CHECK(n > 0 && !buf[n - 1]);
		if (strcmp(buf, "change@/devices/virtual/xt_idletimer/timers"))
			continue;
		CHECK(memmem(buf, n, "INTERFACE=1", sizeof("INTERFACE=1")));
		CHECK(memmem(buf, n, "TIME_NS=", 8));
		CHECK(active ? memmem(buf, n, "STATE=active", sizeof("STATE=active")) :
			       memmem(buf, n, "STATE=inactive", sizeof("STATE=inactive")));
		CHECK(active ? memmem(buf, n, "UID=0", sizeof("UID=0")) :
			       memmem(buf, n, "UID=", sizeof("UID=")));
		return;
	}
}

static void budget(unsigned int expected)
{
	unsigned long long value;
	FILE *fp = fopen(BUDGET, "r");
	CHECK(fp && fscanf(fp, "%llu", &value) == 1 && value == expected);
	fclose(fp);
}

static void packet(bool v6, bool allowed)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct sockaddr_in6 b = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	struct sockaddr *dst = v6 ? (void *)&b : (void *)&a;
	socklen_t len = v6 ? sizeof(b) : sizeof(a);
	int fd = socket(dst->sa_family, SOCK_DGRAM, IPPROTO_UDP);
	CHECK(fd >= 0 && !bind(fd, dst, len) && !getsockname(fd, dst, &len));
	ssize_t n = sendto(fd, "test", 4, 0, dst, len);
	if (allowed) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		char data[4];
		CHECK(n == 4 && poll(&p, 1, 2000) == 1);
		CHECK(recv(fd, data, sizeof(data), 0) == 4 && !memcmp(data, "test", 4));
	} else {
		CHECK(n == -1 && errno == EPERM);
	}
	close(fd);
}

int main(void)
{
	struct ifreq lo = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(fd >= 0 && !ioctl(fd, SIOCSIFFLAGS, &lo));
	close(fd);
	int events = listen_group(NETLINK_KOBJECT_UEVENT);
	struct pollfd alerts = { .fd = listen_group(NETLINK_NFLOG), .events = POLLIN };
	struct ipt_replace *v4 = install(false), *v6 = install(true);
	budget(84);
	transition(events, false);
	unsigned int idle, elapsed;
	FILE *fp = fopen(IDLE, "r");
	CHECK(fp && fscanf(fp, "%u %u", &idle, &elapsed) == 2 && idle == 0);
	fclose(fp);
	packet(false, true);
	transition(events, true);
	budget(52);
	packet(true, false);
	budget(0);
	CHECK(poll(&alerts, 1, 2000) == 1);
	unsigned char msg[512] __attribute__((aligned(8)));
	ssize_t len = recv(alerts.fd, msg, sizeof(msg), 0);
	struct nlmsghdr *hdr = (void *)msg;
	CHECK(len > 0 && NLMSG_OK(hdr, len) && hdr->nlmsg_type == 112);
	CHECK(memmem(msg, len, "shared", sizeof("shared")));
	packet(false, false);
	CHECK(!poll(&alerts, 1, 50));
	cleanup(v4, false);
	budget(0);
	fd = open(BUDGET, O_WRONLY);
	CHECK(fd >= 0 && write(fd, "1500\n", 5) == 5);
	close(fd);
	packet(true, true);
	budget(1448);
	cleanup(v6, true);
	CHECK(access(BUDGET, F_OK) && errno == ENOENT);
	CHECK(access(IDLE, F_OK) && errno == ENOENT);
	puts("netd: dual-stack UDP, shared byte quota, cutoff, one alert, reset and idle/active uevents passed");
	return 0;
}
