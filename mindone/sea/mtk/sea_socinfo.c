// SPDX-License-Identifier: GPL-2.0
/*
 * The name of the chip in the Redmi Note 12S where apps look for it: the last
 * line of /proc/cpuinfo, as vendor kernels have it, and /sys/devices/soc0.
 */
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <linux/sys_soc.h>
#include <trace/hooks/cpuinfo.h>

#define PART	"MT6781V/CDZAMB-H"	/* ro.vendor.soc.model.part_name */

static struct soc_device_attribute sea_soc = {
	.machine = PART,
	.family = "MediaTek",
	.soc_id = "MT6781",
};

static void sea_cpuinfo(void *unused, struct seq_file *m)
{
	if (m->index == cpumask_last(cpu_online_mask))
		seq_puts(m, "Hardware\t: " PART "\n");
}

static int __init sea_socinfo_init(void)
{
	if (!of_machine_is_compatible("mediatek,MT6781"))
		return -ENODEV;
	/* this kind of hook stays, so there is no module exit */
	register_trace_android_rvh_cpuinfo_c_show(sea_cpuinfo, NULL);
	return PTR_ERR_OR_ZERO(soc_device_register(&sea_soc));
}
module_init(sea_socinfo_init);

MODULE_DESCRIPTION("Chip name of the Redmi Note 12S");
MODULE_LICENSE("GPL");
