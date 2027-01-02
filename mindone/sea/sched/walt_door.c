// SPDX-License-Identifier: GPL-2.0
/*
 * The governor "walt" before the scheduler WALT is there.
 *
 * It comes with sched-walt.ko, which takes over the scheduler for good and so is loaded only
 * when asked for. Tuning apps offer what the kernel lists, and there was nothing to choose. This
 * one is listed in its place, keeps the clock where it is, and tells whoever reads
 * /proc/sea_walt that it was chosen: that is turbo/oc-module, which puts the real one there.
 */
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/wait.h>

static DECLARE_WAIT_QUEUE_HEAD(door_wait);
static bool chosen;

static int door_start(struct cpufreq_policy *policy)
{
	WRITE_ONCE(chosen, true);
	wake_up_interruptible(&door_wait);
	return 0;
}

static void door_limits(struct cpufreq_policy *policy)
{
	cpufreq_policy_apply_limits(policy);
}

static struct cpufreq_governor door = {
	.name = "walt",
	.owner = THIS_MODULE,
	.start = door_start,
	.limits = door_limits,
};

/* waits until somebody chose it */
static ssize_t door_read(struct file *file, char __user *to, size_t n, loff_t *pos)
{
	int ret;

	if (!*pos) {
		ret = wait_event_interruptible(door_wait, READ_ONCE(chosen));
		if (ret)
			return ret;
	}
	return simple_read_from_buffer(to, n, pos, "walt\n", 5);
}

static const struct proc_ops door_ops = {
	.proc_read = door_read,
	.proc_lseek = default_llseek,
};

static int __init door_init(void)
{
	int ret = cpufreq_register_governor(&door);	/* -EBUSY with the real one there */

	if (ret)
		return ret;
	if (!proc_create("sea_walt", 0400, NULL, &door_ops)) {
		cpufreq_unregister_governor(&door);
		return -ENOMEM;
	}
	return 0;
}
module_init(door_init);

static void __exit door_exit(void)
{
	WRITE_ONCE(chosen, true);	/* nobody is left waiting */
	wake_up_interruptible(&door_wait);
	remove_proc_entry("sea_walt", NULL);
	cpufreq_unregister_governor(&door);
}
module_exit(door_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("The governor walt, until the scheduler WALT is loaded");
