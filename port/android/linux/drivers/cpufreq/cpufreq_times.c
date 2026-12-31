// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android CPU time-in-state ABI, adapted from Rely's cpufreq_times.c.
 * Copyright (C) 2018 Google, Inc.
 */
#include <linux/cpufreq.h>
#include <linux/cpufreq_times.h>
#include <linux/cred.h>
#include <linux/hashtable.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/user.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

/* Never recycle a column: an old task or UID can outlive the policy.
 * Policy order in procfs is by first CPU, not probe order. The tick path
 * does not dereference the driver, policy or cpufreq_stats after teardown.
 */
struct cpufreq_times {
	cpumask_t cpus;
	unsigned int offset, count, policy_base;
	int index;
};

static DEFINE_MUTEX(domains_lock);
static struct cpufreq_times domains[NR_CPUS];
static struct cpufreq_times *cpu_domain[NR_CPUS];
static unsigned int frequencies[CPUFREQ_TIME_STATES];
static unsigned int used, policy_columns;

struct cpufreq_times *cpufreq_times_register(struct cpufreq_policy *policy,
					    const unsigned int *rates, unsigned int count)
{
	const struct cpumask *mask = policy->related_cpus;
	struct cpufreq_times *domain = &domains[cpumask_first(mask)];
	unsigned int cpu;

	guard(mutex)(&domains_lock);
	if (domain->count) {
		if (cpumask_equal(&domain->cpus, mask) && count == domain->count &&
		    !memcmp(frequencies + domain->offset, rates, count * sizeof(*rates)))
			return domain;
		goto incompatible;
	}
	if (!count || count > ARRAY_SIZE(frequencies) - used)
		goto incompatible;
	for_each_cpu(cpu, mask)
		if (cpu_domain[cpu])
			goto incompatible;

	/* Disjoint masks are permanent. Reserve a dense range for the
	 * concurrency counts, even for a sparse or late-probed policy.
	 */
	domain->policy_base = policy_columns;
	policy_columns += cpumask_weight(mask);
	domain->offset = used;
	domain->count = count;
	domain->index = -1;
	cpumask_copy(&domain->cpus, mask);
	memcpy(frequencies + used, rates, count * sizeof(*rates));
	used += count;
	for_each_cpu(cpu, mask)
		smp_store_release(&cpu_domain[cpu], domain);
	return domain;

incompatible:
	pr_err("cpufreq_times: incompatible policy for CPU%u, not accounting it\n", policy->cpu);
	return NULL;
}

void cpufreq_times_set(struct cpufreq_times *domain, int index)
{
	if (domain)
		WRITE_ONCE(domain->index, index);
}

struct uid_times {
	struct hlist_node node;
	struct rcu_head rcu;
	struct proc_dir_entry *dir;
	kuid_t uid;
	raw_spinlock_t lock;
	bool charged;
	u64 freq[CPUFREQ_TIME_STATES];
	u64 active[NR_CPUS];
	u64 policy[NR_CPUS];
};

static DEFINE_HASHTABLE(uid_table, 10);
static DEFINE_MUTEX(uids_lock);
static struct proc_dir_entry *uid_root;

static struct uid_times *lookup_uid(kuid_t uid)
{
	struct uid_times *u;

	hash_for_each_possible_rcu(uid_table, u, node, __kuid_val(uid),
				   lockdep_is_held(&uids_lock))
		if (uid_eq(u->uid, uid))
			return u;
	return NULL;
}

/* The scheduler already serializes a running task's CPU-time updates.
 * Count the charged CPU itself even if the idle sample races a switch.
 */
void cpufreq_times_account(struct task_struct *task, u64 delta)
{
	unsigned int running = task_cpu(task), cpu, active = 0, local = 0, slot;
	struct cpufreq_times *domain = smp_load_acquire(&cpu_domain[running]);
	struct uid_times *u;
	u64 *times;
	int index;

	if (!domain || !delta || is_idle_task(task) || (task->flags & PF_EXITING))
		return;
	index = READ_ONCE(domain->index);
	if (index < 0 || index >= domain->count)
		return;
	slot = domain->offset + index;
	times = task->uid_stats.time_in_state;
	WRITE_ONCE(times[slot], times[slot] + delta);

	guard(rcu)();
	u = lookup_uid(__task_cred(task)->uid);
	if (!u)
		return;
	for_each_online_cpu(cpu) {
		if (cpu == running || idle_cpu(cpu))
			continue;
		active++;
		if (cpumask_test_cpu(cpu, &domain->cpus))
			local++;
	}
	local += domain->policy_base;
	guard(raw_spinlock_irqsave)(&u->lock);
	u->freq[slot] += delta;
	u->active[active] += delta;
	u->policy[local] += delta;
	u->charged = true;
}

int proc_time_in_state_show(struct seq_file *m, struct pid_namespace *ns,
			    struct pid *pid, struct task_struct *task)
{
	unsigned int cpu, i;

	guard(mutex)(&domains_lock);
	for_each_possible_cpu(cpu) {
		struct cpufreq_times *d = &domains[cpu];

		if (!d->count)
			continue;
		seq_printf(m, "cpu%u\n", cpu);
		for (i = d->offset; i < d->offset + d->count; i++)
			seq_printf(m, "%u %llu\n", frequencies[i],
				   nsec_to_clock_t(READ_ONCE(task->uid_stats.time_in_state[i])));
	}
	return 0;
}

/* A single UID is an array of native u64 clock ticks, without a header. */
static int single_uid_show(struct seq_file *m, void *unused)
{
	struct uid_times *u = m->private;
	unsigned int cpu, i;

	if (!kuid_has_mapping(seq_user_ns(m), u->uid))
		return -ENOENT;
	guard(mutex)(&domains_lock);
	if (!READ_ONCE(u->charged))
		return 0;
	for_each_possible_cpu(cpu) {
		struct cpufreq_times *d = &domains[cpu];

		for (i = d->offset; i < d->offset + d->count; i++) {
			u64 ticks = nsec_to_clock_t(READ_ONCE(u->freq[i]));

			seq_write(m, &ticks, sizeof(ticks));
		}
	}
	return 0;
}

/* alloc_uid() calls this after dropping uidhash_lock, before the new
 * credentials are published. Never allocate or take a mutex on a tick.
 */
void cpufreq_times_add_uid(kuid_t uid)
{
	struct uid_times *u;
	char name[16];

	guard(mutex)(&uids_lock);
	if (!uid_root || lookup_uid(uid))
		return;
	u = kzalloc_obj(*u);
	if (!u)
		return;
	u->uid = uid;
	raw_spin_lock_init(&u->lock);
	snprintf(name, sizeof(name), "%u", __kuid_val(uid));
	u->dir = proc_mkdir(name, uid_root);
	if (!u->dir)
		goto fail;
	proc_set_user(u->dir, uid, GLOBAL_ROOT_GID);
	if (!proc_create_single_data("time_in_state", 0444, u->dir, single_uid_show, u)) {
		proc_remove(u->dir);
		goto fail;
	}
	hash_add_rcu(uid_table, &u->node, __kuid_val(uid));
	return;
fail:
	kfree(u);
}

void cpufreq_times_remove_uids(struct user_namespace *ns, uid_t first, uid_t last)
{
	struct uid_times *u;
	struct hlist_node *tmp;
	unsigned int bucket;

	guard(mutex)(&uids_lock);
	hash_for_each_safe(uid_table, bucket, tmp, u, node) {
		uid_t id = from_kuid(ns, u->uid);
		struct user_struct *user;

		if (id < first || id > last)
			continue;
		user = find_user(u->uid);
		if (user) {
			/* A live task can run again without another alloc_uid(). */
			free_uid(user);
			guard(raw_spinlock_irqsave)(&u->lock);
			u->charged = false;
			memset(u->freq, 0, sizeof(u->freq));
			memset(u->active, 0, sizeof(u->active));
			memset(u->policy, 0, sizeof(u->policy));
		} else {
			hash_del_rcu(&u->node);
			proc_remove(u->dir);
			kfree_rcu(u, rcu);
		}
	}
}

enum report { FREQUENCY, ACTIVE, POLICY };

static void show_row(struct seq_file *m, enum report report, struct uid_times *u)
{
	unsigned int cpu, i;
	bool first = true;

	if (report == ACTIVE) {
		if (!u)
			seq_printf(m, "cpus: %u", num_possible_cpus());
		else
			for (i = 0; i < num_possible_cpus(); i++)
				seq_put_decimal_ull(m, " ", nsec_to_clock_t(READ_ONCE(u->active[i])));
	} else {
		if (!u && report == FREQUENCY)
			seq_puts(m, "uid:");
		for_each_possible_cpu(cpu) {
			struct cpufreq_times *d = &domains[cpu];

			if (!d->count)
				continue;
			if (report == FREQUENCY) {
				for (i = d->offset; i < d->offset + d->count; i++)
					seq_put_decimal_ull(m, " ", u ? nsec_to_clock_t(READ_ONCE(u->freq[i])) : frequencies[i]);
			} else if (!u) {
				seq_printf(m, "%spolicy%u: %u", first ? "" : " ", cpu,
					   cpumask_weight(&d->cpus));
				first = false;
			} else {
				unsigned int end = d->policy_base + cpumask_weight(&d->cpus);

				for (i = d->policy_base; i < end; i++)
					seq_put_decimal_ull(m, " ", nsec_to_clock_t(READ_ONCE(u->policy[i])));
			}
		}
	}
	seq_putc(m, '\n');
}

static int report_show(struct seq_file *m, void *unused)
{
	enum report report = (unsigned long)m->private;
	struct uid_times *u;
	unsigned int bucket;

	guard(mutex)(&uids_lock);
	guard(mutex)(&domains_lock);
	show_row(m, report, NULL);
	hash_for_each(uid_table, bucket, u, node) {
		uid_t uid = from_kuid(seq_user_ns(m), u->uid);

		if (uid == (uid_t)-1 || !READ_ONCE(u->charged))
			continue;
		seq_printf(m, "%u:", uid);
		show_row(m, report, u);
		if (seq_has_overflowed(m))
			break;
	}
	return 0;
}

static int __init cpufreq_times_init(void)
{
	static const char * const names[] = {
		[FREQUENCY] = "uid_time_in_state",
		[ACTIVE] = "uid_concurrent_active_time",
		[POLICY] = "uid_concurrent_policy_time",
	};
	struct proc_dir_entry *files[ARRAY_SIZE(names)];
	unsigned long i;

	uid_root = proc_mkdir("uid", NULL);
	if (!uid_root)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		files[i] = proc_create_single_data(names[i], 0444, NULL, report_show, (void *)i);
		if (!files[i]) {
			while (i)
				proc_remove(files[--i]);
			proc_remove(uid_root);
			uid_root = NULL;
			return -ENOMEM;
		}
	}
	cpufreq_times_add_uid(GLOBAL_ROOT_UID);
	return 0;
}
fs_initcall(cpufreq_times_init);
