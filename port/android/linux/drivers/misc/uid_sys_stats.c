// SPDX-License-Identifier: GPL-2.0-only
/*
 * Android per-UID CPU and I/O accounting, adapted from uid_sys_stats.c.
 * Copyright (C) 2014 - 2015 Google, Inc.
 */

#include <linux/cpufreq_times.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/cputime.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define AID_SYSTEM 1000

enum uid_state {
	FOREGROUND,
	BACKGROUND,
};

struct uid_entry {
	struct hlist_node node;
	kuid_t uid;
	u64 utime, stime;
	enum uid_state state;
	struct uid_io_stats io[2];
};

/* Protects both UID totals and the baselines in each live task. */
static DEFINE_MUTEX(uid_lock);
static DEFINE_HASHTABLE(uid_table, 10);
static bool enabled;

static struct uid_entry *get_entry(kuid_t uid, gfp_t gfp)
{
	struct uid_entry *entry;

	hash_for_each_possible(uid_table, entry, node, __kuid_val(uid))
		if (uid_eq(entry->uid, uid))
			return entry;

	entry = kzalloc(sizeof(*entry), gfp);
	if (entry) {
		entry->uid = uid;
		hash_add(uid_table, &entry->node, __kuid_val(uid));
	}
	return entry;
}

/* A NULL destination advances the baseline without keeping the charges. */
static void sample_cpu(struct task_struct *task, struct uid_entry *entry)
{
	struct uid_task_stats *last = &task->uid_stats;
	u64 utime, stime;

	task_cputime_adjusted(task, &utime, &stime);
	if (entry) {
		entry->utime += utime - last->utime;
		entry->stime += stime - last->stime;
	}
	last->utime = utime;
	last->stime = stime;
}

static void sample_io(struct task_struct *task, struct uid_entry *entry)
{
	struct uid_io_stats *last = &task->uid_stats.io;
	u64 written = READ_ONCE(task->ioac.write_bytes);
	u64 cancelled = READ_ONCE(task->ioac.cancelled_write_bytes);
	struct uid_io_stats sample = {
		.rchar = READ_ONCE(task->ioac.rchar),
		.wchar = READ_ONCE(task->ioac.wchar),
		.read_bytes = READ_ONCE(task->ioac.read_bytes),
		.write_bytes = written > cancelled ? written - cancelled : 0,
		.fsync = READ_ONCE(task->uid_stats.syscfs),
	};

	if (entry) {
		struct uid_io_stats *io = &entry->io[entry->state];

		io->rchar += sample.rchar - last->rchar;
		io->wchar += sample.wchar - last->wchar;
		io->read_bytes += sample.read_bytes - last->read_bytes;
		/* Truncation can decrease a task's net write count. */
		if (sample.write_bytes > last->write_bytes)
			io->write_bytes += sample.write_bytes - last->write_bytes;
		io->fsync += sample.fsync - last->fsync;
	}
	*last = sample;
}

/*
 * Called before replacing a task's real UID and at taskstats exit. Unlike
 * PF_EXITING, the final-sample marker changes under the same lock as the
 * proc readers, so an exiting task never disappears between two snapshots.
 */
void uid_sys_stats_account(bool exiting)
{
	struct uid_entry *entry;

	if (!READ_ONCE(enabled))
		return;

	mutex_lock(&uid_lock);
	if (!current->uid_stats.exited) {
		entry = get_entry(current_real_cred()->uid, GFP_KERNEL);
		if (!entry)
			pr_warn_ratelimited("uid_sys_stats: cannot allocate UID entry\n");
		sample_cpu(current, entry);
		sample_io(current, entry);
		current->uid_stats.exited = exiting;
	}
	mutex_unlock(&uid_lock);
}

static int uid_stats_show(struct seq_file *m, void *data)
{
	struct user_namespace *ns = seq_user_ns(m);
	struct task_struct *group, *task;
	struct uid_entry *entry;
	unsigned int bucket;
	bool io = m->private != NULL;

	mutex_lock(&uid_lock);
	rcu_read_lock();
	for_each_process_thread(group, task) {
		if (task->uid_stats.exited)
			continue;
		entry = get_entry(task_uid(task), GFP_NOWAIT);
		if (!entry) {
			rcu_read_unlock();
			mutex_unlock(&uid_lock);
			return -ENOMEM;
		}
		if (io)
			sample_io(task, entry);
		else
			sample_cpu(task, entry);
	}
	rcu_read_unlock();

	hash_for_each(uid_table, bucket, entry, node) {
		uid_t uid = from_kuid(ns, entry->uid);
		struct uid_io_stats *fg = &entry->io[FOREGROUND];
		struct uid_io_stats *bg = &entry->io[BACKGROUND];

		if (uid == (uid_t)-1)
			continue;
		if (io)
			seq_printf(m, "%u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
				   uid, fg->rchar, fg->wchar, fg->read_bytes,
				   fg->write_bytes, bg->rchar, bg->wchar,
				   bg->read_bytes, bg->write_bytes,
				   fg->fsync, bg->fsync);
		else
			seq_printf(m, "%u: %llu %llu\n", uid,
				   div_u64(entry->utime, NSEC_PER_USEC),
				   div_u64(entry->stime, NSEC_PER_USEC));
		if (seq_has_overflowed(m))
			break;
	}
	mutex_unlock(&uid_lock);
	return 0;
}

static int parse_pair(const char __user *buf, size_t count, const char *sep,
		      unsigned int *first, unsigned int *second)
{
	char input[64], *left, *right;

	if (!count || count >= sizeof(input))
		return -EINVAL;
	if (copy_from_user(input, buf, count))
		return -EFAULT;
	if (memchr(input, '\0', count))
		return -EINVAL;
	input[count] = '\0';
	right = strim(input);
	left = strsep(&right, sep);
	if (!right || kstrtouint(left, 10, first) || *first >= INT_MAX ||
	    kstrtouint(skip_spaces(right), 10, second) || *second >= INT_MAX)
		return -EINVAL;
	return 0;
}

static ssize_t set_state(struct file *file, const char __user *buf,
			 size_t count, loff_t *pos)
{
	struct task_struct *group, *task;
	struct uid_entry *entry;
	unsigned int id, state;
	kuid_t uid;
	int ret;

	ret = parse_pair(buf, count, " \t", &id, &state);
	if (ret)
		return ret;
	uid = make_kuid(file->f_cred->user_ns, id);
	if (!uid_valid(uid) || state > BACKGROUND)
		return -EINVAL;

	mutex_lock(&uid_lock);
	entry = get_entry(uid, GFP_KERNEL);
	if (!entry) {
		mutex_unlock(&uid_lock);
		return -ENOMEM;
	}
	if (entry->state != state) {
		/* Unobserved activity still belongs to the old state. */
		rcu_read_lock();
		for_each_process_thread(group, task) {
			if (!task->uid_stats.exited && uid_eq(task_uid(task), uid))
				sample_io(task, entry);
		}
		rcu_read_unlock();
		entry->state = state;
	}
	mutex_unlock(&uid_lock);
	return count;
}

static ssize_t remove_range(struct file *file, const char __user *buf,
			    size_t count, loff_t *pos)
{
	struct user_namespace *ns = file->f_cred->user_ns;
	struct task_struct *group, *task;
	struct uid_entry *entry;
	struct hlist_node *tmp;
	unsigned int first, last, bucket;
	uid_t uid;
	int ret;

	ret = parse_pair(buf, count, "-", &first, &last);
	if (ret)
		return ret;
	if (first > last || !uid_valid(make_kuid(ns, first)) ||
	    !uid_valid(make_kuid(ns, last)))
		return -EINVAL;

	mutex_lock(&uid_lock);
	/* A subsequent read or exit must not restore pre-reset activity. */
	rcu_read_lock();
	for_each_process_thread(group, task) {
		if (task->uid_stats.exited)
			continue;
		uid = from_kuid(ns, task_uid(task));
		if (uid >= first && uid <= last) {
			sample_cpu(task, NULL);
			sample_io(task, NULL);
		}
	}
	rcu_read_unlock();
#ifdef CONFIG_CPU_FREQ_TIMES
	cpufreq_times_remove_uids(ns, first, last);
#endif
	/* User namespace mappings need not be contiguous or ordered. */
	hash_for_each_safe(uid_table, bucket, tmp, entry, node) {
		uid = from_kuid(ns, entry->uid);
		if (uid >= first && uid <= last) {
			hash_del(&entry->node);
			kfree(entry);
		}
	}
	mutex_unlock(&uid_lock);
	return count;
}

static const struct proc_ops set_ops = {
	.proc_open = nonseekable_open,
	.proc_write = set_state,
};

static const struct proc_ops remove_ops = {
	.proc_open = nonseekable_open,
	.proc_write = remove_range,
};

static int __init uid_sys_stats_init(void)
{
	kgid_t system = make_kgid(&init_user_ns, AID_SYSTEM);
	struct proc_dir_entry *cpu, *io, *state, *p;

	cpu = proc_mkdir("uid_cputime", NULL);
	io = proc_mkdir("uid_io", NULL);
	state = proc_mkdir("uid_procstat", NULL);
	if (!cpu || !io || !state)
		goto fail;

	p = proc_create_single("show_uid_stat", 0440, cpu, uid_stats_show);
	if (!p)
		goto fail;
	proc_set_user(p, GLOBAL_ROOT_UID, system);
	p = proc_create_single_data("stats", 0440, io, uid_stats_show, io);
	if (!p)
		goto fail;
	proc_set_user(p, GLOBAL_ROOT_UID, system);
	p = proc_create("remove_uid_range", 0220, cpu, &remove_ops);
	if (!p)
		goto fail;
	proc_set_user(p, GLOBAL_ROOT_UID, system);
	p = proc_create("set", 0220, state, &set_ops);
	if (!p)
		goto fail;
	proc_set_user(p, GLOBAL_ROOT_UID, system);
	WRITE_ONCE(enabled, true);
	return 0;
fail:
	proc_remove(state);
	proc_remove(io);
	proc_remove(cpu);
	return -ENOMEM;
}
fs_initcall(uid_sys_stats_init);
