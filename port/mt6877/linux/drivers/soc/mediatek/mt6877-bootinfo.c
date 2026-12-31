// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 LK tag and the userspace portion of MediaTek's bootprof ABI. */
#include <linux/device.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/pissarro-boot.h>
#include <linux/sys_soc.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

/* The tester must not rely on PID 1 to stop an already-running storage
 * driver. Either LK input selects isolation; neither can cancel the other.
 * Latch the DT property before uTOS detection and bus registration.
 */
static bool ram_only __ro_after_init;

static int __init ram_only_cmdline(char *arg)
{
	ram_only = true;
	return 0;
}
early_param("pissarro.ram_only", ram_only_cmdline);

static int __init ram_only_tree(void)
{
	if (of_root && of_property_present(of_root, "xiaomi,ram-probe"))
		ram_only = true;
	return 0;
}
early_initcall(ram_only_tree);

bool pissarro_ram_only(void)
{
	return ram_only;
}
EXPORT_SYMBOL_GPL(pissarro_ram_only);

/* Rely's mtk-socinfo used the SoC DTS model for soc_id. Our root model
 * names the handset instead; keep it in machine, not in chipinfo's fallback.
 * The vendor partition supplies the more specific ro.soc.model itself.
 */
static int __init pissarro_soc_init(void)
{
	static struct soc_device_attribute attrs = {
		.family = "Mediatek",
		.soc_id = "MT6877",
	};

	if (!of_machine_is_compatible("xiaomi,pissarro") ||
	    !of_machine_is_compatible("mediatek,mt6877"))
		return 0;
	return PTR_ERR_OR_ZERO(soc_device_register(&attrs));
}
subsys_initcall(pissarro_soc_init);

static u32 boot_mode __ro_after_init;
static u32 boot_type __ro_after_init;

static ssize_t boot_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", boot_mode);
}
static DEVICE_ATTR_RO(boot_mode);

static ssize_t boot_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", boot_type);
}
static DEVICE_ATTR_RO(boot_type);

static struct attribute *boot_attrs[] = {
	&dev_attr_boot_mode.attr, &dev_attr_boot_type.attr, NULL,
};
static const struct attribute_group boot_group = { .name = "boot", .attrs = boot_attrs };
static const struct attribute_group *boot_groups[] = { &boot_group, NULL };
static const struct class boot_class = { .name = "BOOT" };

static int mode_show(struct seq_file *m, void *unused)
{
	/* Preserve the labels used by mtk_boot_common.c, not Android bootreason. */
	static const char * const modes[] = {
		[0] = "NORMAL", [1] = "META", [5] = "Advanced META",
		[6] = "ATE_FACTORY", [7] = "ALARM",
	};
	const char *name = boot_mode < ARRAY_SIZE(modes) ? modes[boot_mode] : NULL;

	seq_printf(m, "\n\rMTK BOOT MODE : %s BOOT\n", name ?: "UNKNOWN");
	return 0;
}

static int __init lk_bootinfo_init(void)
{
	struct device *dev;
	const u8 *tag;
	int len, ret;

	/* Native LK words: size, tag, bootmode, boottype. Not FDT cells. */
	tag = of_get_property(of_chosen, "atag,boot", &len);
	if (!tag || len < 4 * sizeof(u32))
		return 0;
	boot_mode = get_unaligned_le32(tag + 8);
	boot_type = get_unaligned_le32(tag + 12);
	if (boot_type > 2)
		return -EINVAL;

	ret = class_register(&boot_class);
	if (ret)
		return ret;
	dev = device_create_with_groups(&boot_class, NULL, 0, NULL, boot_groups, "BOOT");
	if (IS_ERR(dev)) {
		class_unregister(&boot_class);
		return PTR_ERR(dev);
	}
	if (!proc_create_single("boot_mode", 0444, NULL, mode_show)) {
		device_unregister(dev);
		class_unregister(&boot_class);
		return -ENOMEM;
	}
	return 0;
}
device_initcall(lk_bootinfo_init);

/* Keep Rely's 12 * 80 record limit. Allocate text only for actual markers. */
struct milestone {
	u64 ns;
	pid_t pid;
	char comm[TASK_COMM_LEN];
	char text[];
};

static DEFINE_MUTEX(profile_lock);
static struct milestone *events[12 * 80];
static unsigned int event_count;
static bool enabled = true;
static u64 start_ns, stop_ns;
static u32 pl_ms, lk_ms, logo_ms;

static ssize_t profile_write(struct file *file, const char __user *src, size_t count, loff_t *pos)
{
	char text[256];
	size_t len = min(count, sizeof(text) - 1);
	struct milestone *event;

	if (!count)
		return 0;
	if (copy_from_user(text, src, len))
		return -EFAULT;
	text[len] = 0;

	guard(mutex)(&profile_lock);
	if (count == 1 && (text[0] == '0' || text[0] == '1')) {
		bool on = text[0] == '1';

		if (on != enabled) {
			enabled = on;
			if (on)
				start_ns = ktime_get_boottime_ns();
			else
				stop_ns = ktime_get_boottime_ns();
		}
		return count;
	}
	if (!enabled || event_count == ARRAY_SIZE(events))
		return count;
	len = strlen(text) + 1;
	event = kmalloc(struct_size(event, text, len), GFP_KERNEL);
	if (!event)
		return -ENOMEM;
	event->ns = ktime_get_boottime_ns();
	event->pid = task_pid_nr(current);
	get_task_comm(event->comm, current);
	memcpy(event->text, text, len);
	events[event_count++] = event;
	return count;
}

static void show_time(struct seq_file *m, u64 ns)
{
	u32 frac;
	u64 ms = div_u64_rem(ns, NSEC_PER_MSEC, &frac);

	seq_printf(m, "%10llu.%06u :", ms, frac);
}

static int profile_show(struct seq_file *m, void *unused)
{
	unsigned int i;

	guard(mutex)(&profile_lock);
	seq_puts(m, "----------------------------------------\n");
	seq_printf(m, "%u\t    BOOT PROF (unit:msec)\n", enabled);
	seq_puts(m, "----------------------------------------\n");
	if (pl_ms && lk_ms) {
		seq_printf(m, "%10u        : preloader\n%10u        : lk", pl_ms, lk_ms);
		if (logo_ms)
			seq_printf(m, " (Start->Show logo: %u)", logo_ms);
		seq_putc(m, '\n');
	}
	show_time(m, start_ns);
	seq_puts(m, " ON\n");
	for (i = 0; i < event_count; i++) {
		const struct milestone *event = events[i];

		show_time(m, event->ns);
		seq_printf(m, "%5d-%-16s: %s\n", event->pid, event->comm, event->text);
	}
	show_time(m, stop_ns);
	seq_puts(m, " OFF\n----------------------------------------\n");
	return 0;
}

static int profile_open(struct inode *inode, struct file *file)
{
	return single_open(file, profile_show, NULL);
}

static const struct proc_ops profile_ops = {
	.proc_open = profile_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_write = profile_write,
};

static int __init bootprof_init(void)
{
	struct device_node *node = of_find_node_by_name(NULL, "bootprof");

	if (node) {
		of_property_read_u32(node, "pl_t", &pl_ms);
		of_property_read_u32(node, "lk_t", &lk_ms);
		of_property_read_u32(node, "lk_logo_t", &logo_ms);
		of_node_put(node);
	}
	start_ns = ktime_get_boottime_ns();
	return proc_create("bootprof", 0664, NULL, &profile_ops) ? 0 : -ENOMEM;
}
device_initcall(bootprof_init);
