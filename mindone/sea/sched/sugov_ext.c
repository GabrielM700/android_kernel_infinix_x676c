// SPDX-License-Identifier: GPL-2.0
/*
 * "sugov_ext", the CPU frequency governor of MediaTek's 6.6 kernels, for 6.18.
 *
 * It is schedutil with a wait of its own for each direction, so that a clock can come up
 * at once and go down later, and with a margin that may differ below and above one clock of
 * each cluster. From drivers/misc/mediatek/sched/sugov of the 6.6 device modules,
 * Copyright (c) 2021 MediaTek Inc., which is from kernel/sched/cpufreq_schedutil.c,
 * Copyright (C) 2016, Intel Corporation, Rafael J. Wysocki.
 *
 * What the 6.6 one has for newer chips and leaves off on the MT6781 is not here: the DSU's
 * own votes, groups, gearless tables and the adaptive margin. Its table of capacities came
 * from the firmware; here capacity and clock are proportional, as everywhere in 6.18. The
 * margin is the 25 % of schedutil unless set otherwise.
 *
 * /sys/devices/system/cpu/cpufreq/policy0/sugov_ext/ and policy6:
 *   up_rate_limit_us, down_rate_limit_us	as in 6.6
 *   target_margin		percent of the clock kept free, 20
 *   target_margin_low		the same below turn_point_freq
 *   turn_point_freq		kHz, 0 for one margin everywhere
 *   ignore_idle		1: a core that has just gone idle no longer holds the clock up
 */
#include <linux/cpufreq.h>
#include <linux/cpuset.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched/cpufreq.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <trace/hooks/sched.h>
#include <uapi/linux/sched/types.h>
#include "kernel/sched/sched.h"

#define IOWAIT_BOOST_MIN	(SCHED_CAPACITY_SCALE / 8)
#define DEFAULT_MARGIN		20

struct sugov_tunables {
	struct gov_attr_set	attr_set;
	unsigned int		up_rate_limit_us;
	unsigned int		down_rate_limit_us;
	unsigned int		target_margin;
	unsigned int		target_margin_low;
	unsigned int		turn_point_freq;
	unsigned int		ignore_idle;
};

struct sugov_policy {
	struct cpufreq_policy	*policy;

	struct sugov_tunables	*tunables;
	struct list_head	tunables_hook;

	raw_spinlock_t		update_lock;
	u64			last_freq_update_time;
	s64			min_rate_limit_ns;
	s64			up_rate_delay_ns;
	s64			down_rate_delay_ns;
	unsigned int		next_freq;
	unsigned int		cached_raw_freq;

	/* The next fields are only needed if fast switch cannot be used: */
	struct irq_work		irq_work;
	struct kthread_work	work;
	struct mutex		work_lock;
	struct kthread_worker	worker;
	struct task_struct	*thread;
	bool			work_in_progress;

	bool			limits_changed;
	bool			need_freq_update;
};

struct sugov_cpu {
	struct update_util_data	update_util;
	struct sugov_policy	*sg_policy;
	unsigned int		cpu;

	bool			iowait_boost_pending;
	unsigned int		iowait_boost;
	u64			last_update;

	unsigned long		util;	/* without the margin */
	unsigned long		umin;
	unsigned long		umax;
	unsigned long		bw_dl;
};

static DEFINE_PER_CPU(struct sugov_cpu, sugov_cpu);

/************************ Governor internals ***********************/

static bool sugov_should_update_freq(struct sugov_policy *sg_policy, u64 time)
{
	/*
	 * Called with rq->lock of the target CPU. Nothing to find out if this CPU cannot
	 * act on it, and a CPU on its way out must not leave work behind.
	 */
	if (!cpufreq_this_cpu_can_update(sg_policy->policy))
		return false;

	if (unlikely(READ_ONCE(sg_policy->limits_changed))) {
		WRITE_ONCE(sg_policy->limits_changed, false);
		sg_policy->need_freq_update = true;
		/* before the limits are read; pairs with sugov_limits() */
		smp_mb();
		return true;
	} else if (sg_policy->need_freq_update) {
		return true;
	}

	/* the direction is not known yet, so the shorter of both waits */
	return (s64)(time - sg_policy->last_freq_update_time) >=
	       READ_ONCE(sg_policy->min_rate_limit_ns);
}

static bool sugov_up_down_rate_limit(struct sugov_policy *sg_policy, u64 time,
				     unsigned int next_freq)
{
	s64 delta_ns = time - sg_policy->last_freq_update_time;

	if (next_freq > sg_policy->next_freq)
		return delta_ns < READ_ONCE(sg_policy->up_rate_delay_ns);
	if (next_freq < sg_policy->next_freq)
		return delta_ns < READ_ONCE(sg_policy->down_rate_delay_ns);
	return false;
}

static bool sugov_update_next_freq(struct sugov_policy *sg_policy, u64 time,
				   unsigned int next_freq)
{
	if (sg_policy->need_freq_update) {
		sg_policy->need_freq_update = false;
		/* new limits or a deadline do not wait */
		if (sg_policy->next_freq == next_freq)
			return false;
	} else if (sg_policy->next_freq == next_freq) {
		return false;
	} else if (sugov_up_down_rate_limit(sg_policy, time, next_freq)) {
		/* else the next look would take the same answer for already given */
		sg_policy->cached_raw_freq = 0;
		return false;
	}

	sg_policy->next_freq = next_freq;
	sg_policy->last_freq_update_time = time;
	return true;
}

static void sugov_deferred_update(struct sugov_policy *sg_policy)
{
	if (!sg_policy->work_in_progress) {
		sg_policy->work_in_progress = true;
		irq_work_queue(&sg_policy->irq_work);
	}
}

static unsigned long sugov_ref_freq(struct cpufreq_policy *policy)
{
	return arch_scale_freq_ref(policy->cpu) ?: policy->cpuinfo.max_freq;
}

/* the margin: util * 100 / (100 - margin), and no jump where the two margins meet */
static unsigned long sugov_margin(struct sugov_policy *sg_policy, unsigned long util,
				  unsigned long max)
{
	struct sugov_tunables *t = sg_policy->tunables;
	unsigned int turn = READ_ONCE(t->turn_point_freq);
	unsigned long turn_util, high = util * 100 / (100 - READ_ONCE(t->target_margin));

	if (!turn)
		return high;
	turn_util = turn * max / sugov_ref_freq(sg_policy->policy);
	if (util >= turn_util)
		return max(turn_util, high);
	return min(turn_util, util * 100 / (100 - READ_ONCE(t->target_margin_low)));
}

static unsigned int get_next_freq(struct sugov_policy *sg_policy, unsigned long util,
				  unsigned long max)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int freq = sugov_ref_freq(policy) * min(util, max) / max;

	if (freq == sg_policy->cached_raw_freq && !sg_policy->need_freq_update)
		return sg_policy->next_freq;

	sg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

/* what CFS runs here, or what wants to run if more is waiting than running */
static unsigned long sugov_cfs_util(struct rq *rq)
{
	struct cfs_rq *cfs_rq = &rq->cfs;
	unsigned long util = max(READ_ONCE(cfs_rq->avg.util_avg),
				 READ_ONCE(cfs_rq->avg.runnable_avg));

	if (sched_feat(UTIL_EST))
		util = max_t(unsigned long, util, READ_ONCE(cfs_rq->avg.util_est));
	return min(util, arch_scale_cpu_capacity(cpu_of(rq)));
}

/* all classes together, as effective_cpu_util() of the kernel has it */
static void sugov_get_util(struct sugov_cpu *sg_cpu)
{
	struct rq *rq = cpu_rq(sg_cpu->cpu);
	unsigned long max = arch_scale_cpu_capacity(sg_cpu->cpu), util, irq;

	sg_cpu->bw_dl = cpu_bw_dl(rq);
	sg_cpu->umin = 0;
	sg_cpu->umax = max;

	irq = cpu_util_irq(rq);
	if (unlikely(irq >= max)) {
		sg_cpu->util = max;
		return;
	}
	if (uclamp_is_used()) {
		sg_cpu->umin = uclamp_rq_get(rq, UCLAMP_MIN);
		sg_cpu->umax = uclamp_rq_get(rq, UCLAMP_MAX);
	} else if (rt_rq_is_runnable(&rq->rt)) {
		/* without the clamps a real-time task gets the fastest clock */
		sg_cpu->umin = max;
	}
	sg_cpu->umin = min(max, max(irq + sg_cpu->bw_dl, sg_cpu->umin));

	util = sugov_cfs_util(rq) + cpu_util_rt(rq) + cpu_util_dl(rq);
	if (util >= max) {
		sg_cpu->util = max;
		return;
	}
	/* interrupts take from the time that the others were measured in */
	sg_cpu->util = min(max, irq + scale_irq_capacity(util, irq, max));
}

static bool sugov_iowait_reset(struct sugov_cpu *sg_cpu, u64 time, bool set_iowait_boost)
{
	s64 delta_ns = time - sg_cpu->last_update;

	/* Reset boost only if a tick has elapsed since last request */
	if (delta_ns <= TICK_NSEC)
		return false;

	sg_cpu->iowait_boost = set_iowait_boost ? IOWAIT_BOOST_MIN : 0;
	sg_cpu->iowait_boost_pending = set_iowait_boost;
	return true;
}

static void sugov_iowait_boost(struct sugov_cpu *sg_cpu, u64 time, unsigned int flags)
{
	bool set_iowait_boost = flags & SCHED_CPUFREQ_IOWAIT;

	/* Reset boost if the CPU appears to have been idle enough */
	if (sg_cpu->iowait_boost && sugov_iowait_reset(sg_cpu, time, set_iowait_boost))
		return;

	/* Boost only tasks waking up after IO, and double only once at each request */
	if (!set_iowait_boost || sg_cpu->iowait_boost_pending)
		return;
	sg_cpu->iowait_boost_pending = true;

	if (sg_cpu->iowait_boost)
		sg_cpu->iowait_boost = min_t(unsigned int, sg_cpu->iowait_boost << 1,
					     SCHED_CAPACITY_SCALE);
	else
		sg_cpu->iowait_boost = IOWAIT_BOOST_MIN;
}

static unsigned long sugov_iowait_apply(struct sugov_cpu *sg_cpu, u64 time, unsigned long max)
{
	if (!sg_cpu->iowait_boost || sugov_iowait_reset(sg_cpu, time, false))
		return 0;

	if (!sg_cpu->iowait_boost_pending) {
		sg_cpu->iowait_boost >>= 1;
		if (sg_cpu->iowait_boost < IOWAIT_BOOST_MIN) {
			sg_cpu->iowait_boost = 0;
			return 0;
		}
	}
	sg_cpu->iowait_boost_pending = false;
	return (sg_cpu->iowait_boost * max) >> SCHED_CAPACITY_SHIFT;
}

/* how much one CPU asks for: with the margin, and within the clamps */
static unsigned long sugov_cpu_wants(struct sugov_cpu *sg_cpu, u64 time)
{
	unsigned long max = arch_scale_cpu_capacity(sg_cpu->cpu), util;

	sugov_get_util(sg_cpu);
	util = max(sg_cpu->util, sugov_iowait_apply(sg_cpu, time, max));
	util = min(sugov_margin(sg_cpu->sg_policy, util, max), sg_cpu->umax);
	return min(max(util, sg_cpu->umin), max);
}

static void sugov_update(struct update_util_data *hook, u64 time, unsigned int flags)
{
	struct sugov_cpu *sg_cpu = container_of(hook, struct sugov_cpu, update_util);
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, max = arch_scale_cpu_capacity(sg_cpu->cpu);
	bool ignore_idle;
	unsigned int next_f, j;

	raw_spin_lock(&sg_policy->update_lock);

	sugov_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	/* more for deadline tasks does not wait */
	if (cpu_bw_dl(cpu_rq(sg_cpu->cpu)) > sg_cpu->bw_dl)
		sg_policy->need_freq_update = true;

	if (!sugov_should_update_freq(sg_policy, time))
		goto unlock;

	ignore_idle = READ_ONCE(sg_policy->tunables->ignore_idle);
	for_each_cpu(j, policy->cpus) {
		if (ignore_idle && j != sg_cpu->cpu && available_idle_cpu(j))
			continue;
		util = max(util, sugov_cpu_wants(&per_cpu(sugov_cpu, j), time));
	}
	next_f = get_next_freq(sg_policy, util, max);
	if (!sugov_update_next_freq(sg_policy, time, next_f))
		goto unlock;

	if (policy->fast_switch_enabled)
		cpufreq_driver_fast_switch(policy, next_f);
	else
		sugov_deferred_update(sg_policy);
unlock:
	raw_spin_unlock(&sg_policy->update_lock);
}

static void sugov_work(struct kthread_work *work)
{
	struct sugov_policy *sg_policy = container_of(work, struct sugov_policy, work);
	unsigned int freq;
	unsigned long flags;

	/* an update that comes after the lock is released queues the work once more */
	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	freq = sg_policy->next_freq;
	sg_policy->work_in_progress = false;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	mutex_lock(&sg_policy->work_lock);
	__cpufreq_driver_target(sg_policy->policy, freq, CPUFREQ_RELATION_L);
	mutex_unlock(&sg_policy->work_lock);
}

static void sugov_irq_work(struct irq_work *irq_work)
{
	struct sugov_policy *sg_policy = container_of(irq_work, struct sugov_policy, irq_work);

	kthread_queue_work(&sg_policy->worker, &sg_policy->work);
}

/************************** sysfs interface ************************/

static struct cpufreq_governor sugov_ext_gov;
static DEFINE_MUTEX(global_tunables_lock);

static inline struct sugov_tunables *to_sugov_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sugov_tunables, attr_set);
}

/* under attr_set->update_lock, or before the governor starts */
static void sugov_set_delays(struct sugov_policy *sg_policy)
{
	struct sugov_tunables *t = sg_policy->tunables;
	s64 up = t->up_rate_limit_us * NSEC_PER_USEC, down = t->down_rate_limit_us * NSEC_PER_USEC;

	WRITE_ONCE(sg_policy->up_rate_delay_ns, up);
	WRITE_ONCE(sg_policy->down_rate_delay_ns, down);
	WRITE_ONCE(sg_policy->min_rate_limit_ns, min(up, down));
}

#define sugov_attr(name, lowest, highest)						\
static ssize_t name##_show(struct gov_attr_set *attr_set, char *buf)			\
{											\
	return sysfs_emit(buf, "%u\n", to_sugov_tunables(attr_set)->name);		\
}											\
static ssize_t name##_store(struct gov_attr_set *attr_set, const char *buf, size_t count) \
{											\
	struct sugov_policy *sg_policy;							\
	unsigned int val;								\
											\
	if (kstrtouint(buf, 10, &val) || val < (lowest) || val > (highest))		\
		return -EINVAL;								\
	WRITE_ONCE(to_sugov_tunables(attr_set)->name, val);				\
	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook)		\
		sugov_set_delays(sg_policy);						\
	return count;									\
}											\
static struct governor_attr name = __ATTR_RW(name)

sugov_attr(up_rate_limit_us, 0, 1000000);
sugov_attr(down_rate_limit_us, 0, 1000000);
sugov_attr(target_margin, 0, 90);
sugov_attr(target_margin_low, 0, 90);
sugov_attr(turn_point_freq, 0, 10000000);
sugov_attr(ignore_idle, 0, 1);

static struct attribute *sugov_attrs[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&target_margin.attr,
	&target_margin_low.attr,
	&turn_point_freq.attr,
	&ignore_idle.attr,
	NULL
};
ATTRIBUTE_GROUPS(sugov);

static void sugov_tunables_free(struct kobject *kobj)
{
	kfree(to_sugov_tunables(to_gov_attr_set(kobj)));
}

static const struct kobj_type sugov_tunables_ktype = {
	.default_groups = sugov_groups,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &sugov_tunables_free,
};

/*************************** energy awareness **************************/

/*
 * The kernel places tasks by their energy only under schedutil, for it has to know which
 * clock a placement leads to. This governor comes to the same clocks. So do WALT's.
 */
static void sugov_eas_check(void *unused, bool *eas_check)
{
	static const char * const fit[] = { "sugov_ext", "schedutil", "walt" };
	unsigned long cap = arch_scale_cpu_capacity(0);
	bool ours = false, asym = false;
	struct cpufreq_policy *policy;
	int cpu, i;

	for_each_online_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			return;
		i = policy->governor ?
			match_string(fit, ARRAY_SIZE(fit), policy->governor->name) : -EINVAL;
		cpufreq_cpu_put(policy);
		if (i < 0)
			return;
		ours |= i == 0;
		asym |= arch_scale_cpu_capacity(cpu) != cap;
	}
	/* with schedutil alone the kernel's own checks do */
	if (ours && asym)
		*eas_check = true;
}

/* schedutil leaving has had them taken down, or will in a moment */
static void sugov_rebuild(struct work_struct *work)
{
	rebuild_sched_domains();
}
static DECLARE_DELAYED_WORK(sugov_rebuild_work, sugov_rebuild);

/********************** cpufreq governor interface *********************/

static int sugov_kthread_create(struct sugov_policy *sg_policy)
{
	struct task_struct *thread;
	struct sched_attr attr = {
		.size		= sizeof(struct sched_attr),
		.sched_policy	= SCHED_DEADLINE,
		.sched_flags	= SCHED_FLAG_SUGOV,
		/* not used; the kernel only wants to see something */
		.sched_runtime	= NSEC_PER_MSEC,
		.sched_deadline = 10 * NSEC_PER_MSEC,
		.sched_period	= 10 * NSEC_PER_MSEC,
	};
	struct cpufreq_policy *policy = sg_policy->policy;
	int ret;

	/* only for the slow path */
	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&sg_policy->work, sugov_work);
	kthread_init_worker(&sg_policy->worker);
	thread = kthread_create(kthread_worker_fn, &sg_policy->worker, "sugov_ext:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setattr_nocheck(thread, &attr);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	sg_policy->thread = thread;
	if (policy->dvfs_possible_from_any_cpu)
		set_cpus_allowed_ptr(thread, policy->related_cpus);
	else
		kthread_bind_mask(thread, policy->related_cpus);
	init_irq_work(&sg_policy->irq_work, sugov_irq_work);
	mutex_init(&sg_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void sugov_kthread_stop(struct sugov_policy *sg_policy)
{
	if (sg_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&sg_policy->worker);
	kthread_stop(sg_policy->thread);
	mutex_destroy(&sg_policy->work_lock);
}

static int sugov_init(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy;
	struct sugov_tunables *tunables;
	int ret;

	/* State should be equivalent to EXIT */
	if (policy->governor_data)
		return -EBUSY;
	/* one set of settings for both clusters is not what 6.6 offers */
	if (!have_governor_per_policy())
		return -EINVAL;

	cpufreq_enable_fast_switch(policy);

	ret = -ENOMEM;
	sg_policy = kzalloc(sizeof(*sg_policy), GFP_KERNEL);
	if (!sg_policy)
		goto disable_fast_switch;
	sg_policy->policy = policy;
	raw_spin_lock_init(&sg_policy->update_lock);

	ret = sugov_kthread_create(sg_policy);
	if (ret)
		goto free_sg_policy;

	mutex_lock(&global_tunables_lock);
	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}
	gov_attr_set_init(&tunables->attr_set, &sg_policy->tunables_hook);
	tunables->up_rate_limit_us = cpufreq_policy_transition_delay_us(policy);
	tunables->down_rate_limit_us = tunables->up_rate_limit_us;
	tunables->target_margin = DEFAULT_MARGIN;
	tunables->target_margin_low = DEFAULT_MARGIN;

	policy->governor_data = sg_policy;
	sg_policy->tunables = tunables;

	ret = kobject_init_and_add(&tunables->attr_set.kobj, &sugov_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s", sugov_ext_gov.name);
	if (ret)
		goto fail;
	mutex_unlock(&global_tunables_lock);
	mod_delayed_work(system_wq, &sugov_rebuild_work, HZ);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
stop_kthread:
	mutex_unlock(&global_tunables_lock);
	sugov_kthread_stop(sg_policy);
free_sg_policy:
	kfree(sg_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("sugov_ext: initialization failed (error %d)\n", ret);
	return ret;
}

static void sugov_exit(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;

	mutex_lock(&global_tunables_lock);
	gov_attr_set_put(&sg_policy->tunables->attr_set, &sg_policy->tunables_hook);
	policy->governor_data = NULL;
	mutex_unlock(&global_tunables_lock);

	sugov_kthread_stop(sg_policy);
	kfree(sg_policy);
	cpufreq_disable_fast_switch(policy);
}

static int sugov_start(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	sugov_set_delays(sg_policy);
	sg_policy->last_freq_update_time	= 0;
	sg_policy->next_freq			= 0;
	sg_policy->work_in_progress		= false;
	sg_policy->limits_changed		= false;
	sg_policy->cached_raw_freq		= 0;
	sg_policy->need_freq_update		= false;

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);

		memset(sg_cpu, 0, sizeof(*sg_cpu));
		sg_cpu->cpu = cpu;
		sg_cpu->sg_policy = sg_policy;
	}
	for_each_cpu(cpu, policy->cpus)
		cpufreq_add_update_util_hook(cpu, &per_cpu(sugov_cpu, cpu).update_util,
					     sugov_update);
	return 0;
}

static void sugov_stop(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_rcu();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&sg_policy->irq_work);
		kthread_cancel_work_sync(&sg_policy->work);
	}
}

static void sugov_limits(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&sg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&sg_policy->work_lock);
	}

	/* the new limits first; pairs with sugov_should_update_freq() */
	smp_wmb();
	WRITE_ONCE(sg_policy->limits_changed, true);
}

static struct cpufreq_governor sugov_ext_gov = {
	.name			= "sugov_ext",
	.owner			= THIS_MODULE,
	.flags			= CPUFREQ_GOV_DYNAMIC_SWITCHING,
	.init			= sugov_init,
	.exit			= sugov_exit,
	.start			= sugov_start,
	.stop			= sugov_stop,
	.limits			= sugov_limits,
};

/* the hook cannot be let go of again, so the module stays */
static int __init sugov_ext_init(void)
{
	int ret = register_trace_android_rvh_build_perf_domains(sugov_eas_check, NULL);

	if (ret)
		pr_warn("sugov_ext: no placement by energy with this governor: %d\n", ret);
	return cpufreq_register_governor(&sugov_ext_gov);
}
module_init(sugov_ext_init);

MODULE_DESCRIPTION("MediaTek's sugov_ext governor for the MT6781 on 6.18");
MODULE_LICENSE("GPL");
