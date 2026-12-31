/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CPUFREQ_TIMES_H
#define _LINUX_CPUFREQ_TIMES_H

#include <linux/types.h>
#include <linux/uidgid_types.h>

#ifdef CONFIG_CPU_FREQ_TIMES
/* Two MT6877 CPU domains with 16 OPPs each. CCI isn't a CPU policy. */
#define CPUFREQ_TIME_STATES 32

struct cpufreq_policy;
struct cpufreq_times;
struct pid;
struct pid_namespace;
struct seq_file;
struct task_struct;
struct user_namespace;

void cpufreq_stats_attach_times(struct cpufreq_policy *policy);
struct cpufreq_times *cpufreq_times_register(struct cpufreq_policy *policy,
					    const unsigned int *rates, unsigned int count);
void cpufreq_times_set(struct cpufreq_times *domain, int index);
void cpufreq_times_account(struct task_struct *task, u64 delta);
void cpufreq_times_add_uid(kuid_t uid);
void cpufreq_times_remove_uids(struct user_namespace *ns, uid_t first, uid_t last);
int proc_time_in_state_show(struct seq_file *m, struct pid_namespace *ns,
			    struct pid *pid, struct task_struct *task);
#endif
#endif
