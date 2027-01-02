// SPDX-License-Identifier: GPL-2.0
/*
 * The "HMP" and "hybrid" modes of MediaTek's older kernels, on top of EEVDF and EAS of 6.18.
 *
 * Which CPU a task of the fair class wakes up on is decided in one of three ways:
 *
 *   eas      the kernel's own: where it costs the least energy, as long as there is room
 *   hmp      by the size of the task alone, as ARM's big.LITTLE MP patches did up to 3.18: a
 *            task that needs more than "up" percent of a small core goes to the big ones and
 *            stays there until it needs less than "down". Energy does not count.
 *   hybrid   "hmp" for the tasks that are big in this sense, "eas" for all the others
 *
 * EEVDF goes on deciding who runs next on a CPU, so this is no scheduler of its own. It uses
 * Android's hooks, which cannot be let go of again; in "eas" mode they do nothing.
 *
 *   echo hybrid > /sys/module/sea_hmp/parameters/mode
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/sched/topology.h>
#include <trace/hooks/sched.h>
#include "kernel/sched/sched.h"

enum { MODE_EAS, MODE_HYBRID, MODE_HMP };
static const char * const mode_name[] = { "eas", "hybrid", "hmp" };

static int mode __read_mostly;
static unsigned int up_pct __read_mostly = 70, down_pct __read_mostly = 50;
static cpumask_t small_cpus, big_cpus;
static unsigned long small_cap;
static unsigned long count_up, count_down;	/* only to be looked at; races do not matter */

static unsigned long task_need(struct task_struct *p)
{
	unsigned long util = max(READ_ONCE(p->se.avg.util_avg),
				 READ_ONCE(p->se.avg.util_est) & ~UTIL_AVG_UNCHANGED);

	return clamp(util, uclamp_eff_value(p, UCLAMP_MIN), uclamp_eff_value(p, UCLAMP_MAX));
}

static bool is_big(struct task_struct *p, int cpu)
{
	unsigned int pct = cpumask_test_cpu(cpu, &big_cpus) ? READ_ONCE(down_pct) : READ_ONCE(up_pct);

	return task_need(p) * 100 > small_cap * pct;
}

static unsigned long spare(int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	unsigned long util = max(READ_ONCE(rq->cfs.avg.util_avg), READ_ONCE(rq->cfs.avg.util_est));
	unsigned long cap = READ_ONCE(rq->cpu_capacity);

	return cap > util ? cap - util : 0;
}

/* an idle CPU, the last one first, else the one with the most room */
static int pick(struct task_struct *p, int prev, const struct cpumask *cluster, bool *idle)
{
	unsigned long room, best = 0;
	int cpu, res = -1;

	*idle = true;
	if (cpumask_test_cpu(prev, cluster) && cpumask_test_cpu(prev, p->cpus_ptr) &&
	    cpu_active(prev) && available_idle_cpu(prev))
		return prev;
	for_each_cpu_and(cpu, cluster, p->cpus_ptr)
		if (cpu_active(cpu) && available_idle_cpu(cpu))
			return cpu;
	*idle = false;
	for_each_cpu_and(cpu, cluster, p->cpus_ptr) {
		if (!cpu_active(cpu))
			continue;
		room = spare(cpu);
		if (res < 0 || room > best) {
			best = room;
			res = cpu;
		}
	}
	return res;
}

static void hmp_select(void *unused, struct task_struct *p, int prev, int sd_flag, int wake_flags,
		       int *new_cpu)
{
	int m = READ_ONCE(mode), cpu, other;
	bool big, idle, other_idle;
	unsigned long need;

	/* a new task has shown nothing yet; the kernel looks for an idle CPU */
	if (m == MODE_EAS || *new_cpu >= 0 || (sd_flag & (SD_BALANCE_FORK | SD_BALANCE_EXEC)))
		return;
	big = is_big(p, prev);
	if (m == MODE_HYBRID && !big)
		return;

	need = task_need(p);
	cpu = pick(p, prev, big ? &big_cpus : &small_cpus, &idle);
	if (cpu < 0)
		return;
	if (!idle && spare(cpu) < need) {
		/* no room there, and the other kind has nothing to do */
		other = pick(p, prev, big ? &small_cpus : &big_cpus, &other_idle);
		if (other >= 0 && other_idle)
			cpu = other;
	}
	if (cpumask_test_cpu(cpu, &big_cpus) != cpumask_test_cpu(prev, &big_cpus))
		(*(cpumask_test_cpu(cpu, &big_cpus) ? &count_up : &count_down))++;
	*new_cpu = cpu;
}

static bool any_idle(const struct cpumask *cluster)
{
	int cpu;

	for_each_cpu_and(cpu, cluster, cpu_active_mask)
		if (available_idle_cpu(cpu))
			return true;
	return false;
}

/* the load balancer must not undo it */
static void hmp_can_migrate(void *unused, struct task_struct *p, int dst_cpu, int *can_migrate)
{
	int m = READ_ONCE(mode), src = task_cpu(p);
	bool to_big = cpumask_test_cpu(dst_cpu, &big_cpus);

	if (m == MODE_EAS || to_big == cpumask_test_cpu(src, &big_cpus))
		return;
	if (is_big(p, src)) {
		/* alone on its big core it is where it belongs */
		if (!to_big && cpu_rq(src)->cfs.h_nr_runnable <= 1)
			*can_migrate = 0;
	} else if (m == MODE_HMP && to_big && any_idle(&small_cpus)) {
		*can_migrate = 0;
	}
}

static int mode_set(const char *val, const struct kernel_param *kp)
{
	int m = sysfs_match_string(mode_name, val);

	if (m < 0)
		return m;
	if (m != MODE_EAS && (cpumask_empty(&small_cpus) || cpumask_empty(&big_cpus)))
		return -ENODEV;
	WRITE_ONCE(mode, m);
	return 0;
}

static int mode_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", mode_name[READ_ONCE(mode)]);
}

static const struct kernel_param_ops mode_ops = { .set = mode_set, .get = mode_get };
module_param_cb(mode, &mode_ops, NULL, 0644);
MODULE_PARM_DESC(mode, "eas, hybrid or hmp");

static int pct_set(const char *val, const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, 1, 100);
}

static const struct kernel_param_ops pct_ops = { .set = pct_set, .get = param_get_uint };
module_param_cb(up, &pct_ops, &up_pct, 0644);
MODULE_PARM_DESC(up, "percent of a small core above which a task moves to a big one");
module_param_cb(down, &pct_ops, &down_pct, 0644);
MODULE_PARM_DESC(down, "percent of a small core below which it moves back");
module_param(count_up, ulong, 0444);
module_param(count_down, ulong, 0444);

static int eas_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", static_branch_unlikely(&sched_energy_present) ? 1 : 0);
}

static const struct kernel_param_ops eas_ops = { .get = eas_get };
module_param_cb(eas_active, &eas_ops, NULL, 0444);
MODULE_PARM_DESC(eas_active, "whether the kernel looks at energy at all");

static int __init hmp_init(void)
{
	unsigned long cap;
	int cpu, ret;

	small_cap = SCHED_CAPACITY_SCALE;
	for_each_possible_cpu(cpu)
		small_cap = min(small_cap, arch_scale_cpu_capacity(cpu));
	for_each_possible_cpu(cpu) {
		cap = arch_scale_cpu_capacity(cpu);
		cpumask_set_cpu(cpu, cap > small_cap ? &big_cpus : &small_cpus);
	}
	ret = register_trace_android_rvh_select_task_rq_fair(hmp_select, NULL);
	if (!ret)
		ret = register_trace_android_rvh_can_migrate_task(hmp_can_migrate, NULL);
	pr_info("sea-hmp: small %*pbl (%lu), big %*pbl: %d\n", cpumask_pr_args(&small_cpus),
		small_cap, cpumask_pr_args(&big_cpus), ret);
	/* the first hook may be in place, so never go away */
	return 0;
}
module_init(hmp_init);

MODULE_DESCRIPTION("HMP and hybrid task placement for the MT6781 on 6.18");
MODULE_LICENSE("GPL");
