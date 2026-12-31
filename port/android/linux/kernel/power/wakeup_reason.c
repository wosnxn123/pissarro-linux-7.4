// SPDX-License-Identifier: GPL-2.0-only
/* Rely 4.14 的 BatteryStats 只读接口。这里只观察，不改变 PM 的决策。 */
#include <linux/android_wakeup.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>

struct android_wake_irq {
	unsigned int irq;
	bool claimed, resolved;
	char name[64];
};

struct wake_report {
	ktime_t active, asleep;
	char abort[192];
	unsigned int count;
	struct android_wake_irq irqs[32];
};

/* system_transition_mutex 串行化 begin/end。中断只操作尚未发布的记录，
 * sysfs 只读已完成的一轮，格式化及排序均不占用中断锁。
 */
static DEFINE_RAW_SPINLOCK(capture_lock);
static DEFINE_MUTEX(report_lock);
static struct wake_report pending, completed;
static bool capturing;
static unsigned int generation;

void android_wakeup_begin(void)
{
	/* 直接读取 BOOTTIME 相对于 MONOTONIC 的偏移，避免两次采样的误差。 */
	pending.active = ktime_get();
	pending.asleep = ktime_mono_to_any(0, TK_OFFS_BOOT);
	guard(raw_spinlock_irqsave)(&capture_lock);
	pending.count = 0;
	pending.abort[0] = '\0';
	if (!++generation)
		generation++;
	capturing = true;
}

/* 内层 pm_wakeup_pending() 可以只取消一次空闲尝试。只有真正再次
 * 进入 s2idle 才撤销临时原因；保留与本次进入并发到达的中断。
 */
void android_wakeup_idle_enter(void)
{
	guard(raw_spinlock_irqsave)(&capture_lock);
	if (capturing)
		pending.abort[0] = '\0';
}

static int compare_irq(const void *a, const void *b)
{
	const struct android_wake_irq *x = a, *y = b;

	return (x->irq > y->irq) - (x->irq < y->irq);
}

void android_wakeup_end(int error)
{
	scoped_guard(raw_spinlock_irqsave, &capture_lock)
		capturing = false;
	pending.active = ktime_sub(ktime_get(), pending.active);
	pending.asleep = ktime_sub(ktime_mono_to_any(0, TK_OFFS_BOOT), pending.asleep);
	if (error && !pending.count && !pending.abort[0])
		scnprintf(pending.abort, sizeof(pending.abort), "Suspend failed: %d", error);
	sort(pending.irqs, pending.count, sizeof(pending.irqs[0]), compare_irq, NULL);
	guard(mutex)(&report_lock);
	completed = pending;
}

void android_wakeup_abort(const char *cause, const char *name)
{
	guard(raw_spinlock_irqsave)(&capture_lock);
	if (capturing && !pending.count && !pending.abort[0])
		scnprintf(pending.abort, sizeof(pending.abort), "%s%s", cause, name);
}

static struct android_wake_irq *find_irq(unsigned int irq)
{
	for (unsigned int i = 0; i < pending.count; i++)
		if (pending.irqs[i].irq == irq)
			return &pending.irqs[i];
	return NULL;
}

/* 调用者依次持有 desc->lock 和 capture_lock。不在 IRQ 中分配内存，
 * 不把驱动卸载后可能失效的 action->name 指针留给 sysfs。
 */
static bool record_irq(struct irq_desc *desc)
{
	unsigned int irq = irq_desc_get_irq(desc);
	const char *name = desc->action ? desc->action->name : NULL;
	struct android_wake_irq *entry;

	if (find_irq(irq))
		return true;
	if (pending.count == ARRAY_SIZE(pending.irqs))
		return false;
	entry = &pending.irqs[pending.count++];
	entry->irq = irq;
	entry->claimed = entry->resolved = false;
	strscpy(entry->name, name ?: "(unnamed)", sizeof(entry->name));
	return true;
}

void android_wakeup_irq(struct irq_desc *desc)
{
	guard(raw_spinlock_irqsave)(&capture_lock);
	if (capturing)
		record_irq(desc);
}

/* MT6359P 只把首次唤醒后的第一批 PMIC 状态归给该父中断。
 * 读取失败或没有可分发的子中断时，保留实际唤醒系统的父中断。
 */
unsigned int android_wakeup_claim(unsigned int parent)
{
	struct android_wake_irq *entry;

	guard(raw_spinlock_irqsave)(&capture_lock);
	if (!capturing)
		return 0;
	entry = find_irq(parent);
	if (!entry || entry->claimed)
		return 0;
	entry->claimed = true;
	return generation;
}
EXPORT_SYMBOL_GPL(android_wakeup_claim);

void android_wakeup_child(unsigned int cycle, unsigned int parent, unsigned int irq)
{
	struct irq_data *data = irq_get_irq_data(irq);
	struct irq_desc *desc;
	struct android_wake_irq *entry;

	/* 与紧随其后的 handle_nested_irq 一样，映射由 PMIC 驱动持有。 */
	if (!data || irq == parent)
		return;
	desc = irq_data_to_desc(data);
	guard(raw_spinlock_irqsave)(&desc->lock);
	if (!desc->action || irqd_irq_disabled(data))
		return;
	guard(raw_spinlock)(&capture_lock);
	if (!capturing || cycle != generation)
		return;
	entry = find_irq(parent);
	if (entry && entry->claimed && record_irq(desc))
		entry->resolved = true;
}
EXPORT_SYMBOL_GPL(android_wakeup_child);

static ssize_t last_resume_reason_show(struct kobject *kobj, struct kobj_attribute *attr,
				       char *buf)
{
	int len = 0;

	guard(mutex)(&report_lock);
	if (completed.abort[0])
		return sysfs_emit(buf, "Abort: %s", completed.abort);
	for (unsigned int i = 0; i < completed.count; i++) {
		const struct android_wake_irq *entry = &completed.irqs[i];

		if (!entry->resolved)
			len += sysfs_emit_at(buf, len, "%u %s\n", entry->irq, entry->name);
	}
	return len;
}

static ssize_t last_suspend_time_show(struct kobject *kobj, struct kobj_attribute *attr,
				      char *buf)
{
	struct timespec64 active, asleep;

	guard(mutex)(&report_lock);
	active = ktime_to_timespec64(completed.active);
	asleep = ktime_to_timespec64(completed.asleep);
	return sysfs_emit(buf, "%lld.%09ld %lld.%09ld\n", active.tv_sec, active.tv_nsec,
			  asleep.tv_sec, asleep.tv_nsec);
}

static struct kobj_attribute reason_attr = __ATTR_RO(last_resume_reason);
static struct kobj_attribute time_attr = __ATTR_RO(last_suspend_time);
static struct attribute *wake_attrs[] = { &reason_attr.attr, &time_attr.attr, NULL };
static const struct attribute_group wake_group = {
	.name = "wakeup_reasons",
	.attrs = wake_attrs,
};

static int __init android_wakeup_init(void)
{
	return sysfs_create_group(kernel_kobj, &wake_group);
}
late_initcall(android_wakeup_init);
