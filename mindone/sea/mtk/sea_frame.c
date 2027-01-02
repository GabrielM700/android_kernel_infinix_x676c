// SPDX-License-Identifier: GPL-2.0
/*
 * Keep an app's frames on time with the processor.
 *
 * MediaTek's FPSGO does that in the stock kernels, but it learns of frames from MediaTek's own
 * libgui, which no AOSP based ROM has: there it gets nothing to work with. The GPU's library
 * tells GED about every buffer an app queues, whatever the ROM, on the thread that drew it.
 *
 * GED already picks the GPU's clock by frame. Here it is the turn of the processor: when frames
 * come late and the threads behind them had work for most of that time, they get a higher floor
 * for the clock and the kind of core (uclamp), step by step, and lose it again once the frames
 * come in time. An app that waits for a GPU at its limit, or that draws fewer frames on purpose,
 * is left alone.
 */
#include <linux/cred.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>

#include "sea_frame.h"
#ifndef SEA_FRAME_TEST
#include <ged_gpufreq_v2.h>
#include <mtk_gpu_utility.h>
#endif

#define WINDOW		16		/* frames between two decisions */
#define QUIET		8		/* windows in time before the floor goes down ... */
#define STEP_UP		96		/* of 1024, per late frame */
#define STEP_DOWN	48
#define LONGEST_QUIET	128		/* the same after going down brought late frames back */
#define BUSY		60		/* percent of the time, all its threads together */
#define SMALLEST	16		/* of 1024: a thread that does less is not worth a look */
#define PAUSE_NS	(200 * NSEC_PER_MSEC)	/* nothing moved on the screen */
#define FASTEST_NS	(NSEC_PER_SEC / 120)
#define NR_QUEUES	6
#define NR_THREADS	4
#define FIRST_APP	10000

struct sea_thread {
	struct task_struct *task;
	u64 ran;
	unsigned int floor;
};

struct sea_floor {
	unsigned int level, quiet, hold;
	bool lowered;
};

struct sea_queue {
	u64 id, last, since;		/* the buffer queue, its last frame, this window */
	pid_t pid;
	u64 goal;			/* ns between two frames when all is well */
	u64 shortest, longest;
	unsigned int frames, late, windows, even;
	struct sea_floor floor;
	unsigned int fps10, busy;	/* of the last window */
	struct sea_thread thread[NR_THREADS];
};

static bool sea_frame = true;
module_param(sea_frame, bool, 0644);
MODULE_PARM_DESC(sea_frame, "raise the processor's clock for apps whose frames come late");
static unsigned int sea_frame_max = 800;
module_param(sea_frame_max, uint, 0644);
MODULE_PARM_DESC(sea_frame_max, "how far, of 1024");

static struct sea_queue queues[NR_QUEUES];
static DEFINE_MUTEX(queues_lock);
static void sea_frame_expire(struct work_struct *work);
static DECLARE_DELAYED_WORK(expire_work, sea_frame_expire);

static void sea_set_floor(struct sea_thread *t, unsigned int floor)
{
	struct task_struct *p = t->task;
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_flags = SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MIN,
		.sched_util_min = floor ?: -1,	/* back to what its group has */
	};

	if (!p || t->floor == floor)
		return;
	t->floor = floor;
	/* a thread that came to draw with a policy of its own keeps to it */
	if (p->flags & PF_EXITING || (p->policy != SCHED_NORMAL && p->policy != SCHED_BATCH))
		return;
	attr.sched_policy = p->policy;
	attr.sched_nice = task_nice(p);
	if (p->sched_reset_on_fork)
		attr.sched_flags |= SCHED_FLAG_RESET_ON_FORK;
	sched_setattr_nocheck(p, &attr);
}

static void sea_drop(struct sea_thread *t)
{
	if (!t->task)
		return;
	sea_set_floor(t, 0);
	put_task_struct(t->task);
	memset(t, 0, sizeof(*t));
}

static void sea_forget(struct sea_queue *q)
{
	int i;

	for (i = 0; i < NR_THREADS; i++)
		sea_drop(&q->thread[i]);
	memset(q, 0, sizeof(*q));
}

/* the busiest threads of the app that draws, besides the one that queues its frames */
static void sea_find_threads(struct sea_queue *q)
{
	struct task_struct *best[NR_THREADS] = { current }, *p;
	unsigned long util[NR_THREADS] = { ULONG_MAX }, u;
	int i, j;

	rcu_read_lock();
	for_each_thread(current, p) {
		u = READ_ONCE(p->se.avg.util_avg);
		if (p == current || u < SMALLEST || p->flags & PF_EXITING)
			continue;
		for (i = 1; i < NR_THREADS && u <= util[i]; i++)
			;
		if (i == NR_THREADS)
			continue;
		for (j = NR_THREADS - 1; j > i; j--) {
			util[j] = util[j - 1];
			best[j] = best[j - 1];
		}
		util[i] = u;
		best[i] = p;
	}
	for (i = 0; i < NR_THREADS; i++)
		if (best[i])
			get_task_struct(best[i]);
	rcu_read_unlock();

	/* those that stay keep their floor, the others lose it */
	for (i = 0; i < NR_THREADS; i++) {
		for (j = 0; j < NR_THREADS; j++)
			if (q->thread[i].task && q->thread[i].task == best[j])
				break;
		if (j == NR_THREADS) {
			sea_drop(&q->thread[i]);
			continue;
		}
		put_task_struct(best[j]);
		best[j] = NULL;
	}
	for (i = 0, j = 0; j < NR_THREADS; j++) {
		if (!best[j])
			continue;
		while (q->thread[i].task)
			i++;
		q->thread[i].task = best[j];
		q->thread[i].ran = READ_ONCE(best[j]->se.sum_exec_runtime);
	}
}

static struct sea_queue *sea_get_queue(u64 id, u64 now)
{
	struct sea_queue *oldest = &queues[0];
	int i;

	for (i = 0; i < NR_QUEUES; i++) {
		if (queues[i].id == id && queues[i].last)
			return &queues[i];
		if (queues[i].last < oldest->last)
			oldest = &queues[i];
	}
	sea_forget(oldest);
	oldest->id = id;
	oldest->pid = current->tgid;
	return oldest;
}

/* what the window that just ended asks for, in the units of uclamp */
static void sea_frame_decide(struct sea_floor *f, unsigned int max, unsigned int late,
			     unsigned int busy, bool gpu_late)
{
	if (late && busy >= BUSY && !gpu_late) {
		if (f->lowered)
			f->hold = min(f->hold * 2, LONGEST_QUIET);
		f->lowered = false;
		f->quiet = 0;
		f->level += STEP_UP * min(late, 4u);
	} else if (++f->quiet >= max(f->hold, QUIET)) {
		f->hold = max(f->hold, QUIET);
		f->quiet = f->hold / 2;
		f->lowered = f->level;
		f->level -= min(f->level, busy < BUSY / 2 ? STEP_DOWN * 2 : STEP_DOWN);
	}
	f->level = min(f->level, max);
}

/* the GPU is at the fastest it may go, and has no time left */
static bool sea_gpu_at_limit(void)
{
#ifdef SEA_FRAME_TEST
	return false;
#else
	unsigned int load = 0;

	return ged_get_cur_freq() >= ged_get_freq_by_idx(ged_get_cur_limit_idx_ceil()) &&
	       mtk_get_gpu_loading(&load) && load >= 95;
#endif
}

/* how far apart the frames ought to be, from what the window had */
static void sea_frame_goal(struct sea_queue *q, u64 average, unsigned int busy)
{
	average = max_t(u64, average, FASTEST_NS);
	if (!q->goal || average < q->goal) {
		q->goal = average;
		q->even = 0;
		return;
	}
	/* slower, but evenly and with time to spare, for a while: the app wants it that way */
	if (busy < BUSY && q->longest - q->shortest < average / 4) {
		if (++q->even >= 4)
			q->goal = average;
		return;
	}
	q->even = 0;
	q->goal += div_u64(average - q->goal, 64);
}

void sea_frame_queued(u64 id)
{
	struct sea_queue *q;
	u64 now, took, ran, span;
	unsigned int busy = 0;
	int i;

	if (!sea_frame || !id || __kuid_val(current_uid()) < FIRST_APP)
		return;
	/* two apps at once are rare; a frame that is not counted does no harm */
	if (!mutex_trylock(&queues_lock))
		return;
	now = ktime_get_ns();
	q = sea_get_queue(id, now);
	took = now - q->last;
	for (i = 0; i < NR_THREADS && q->thread[i].task != current; i++)
		;
	/* the first frame, the first after a pause, or another thread draws now */
	if (!q->last || took > PAUSE_NS || i == NR_THREADS) {
		if (i == NR_THREADS)
			sea_find_threads(q);
		for (i = 0; i < NR_THREADS; i++)
			if (q->thread[i].task)
				q->thread[i].ran = READ_ONCE(q->thread[i].task->se.sum_exec_runtime);
		q->last = q->since = now;
		q->frames = q->late = q->longest = 0;
		q->shortest = U64_MAX;
		mod_delayed_work(system_wq, &expire_work, HZ);
		goto out;
	}
	q->last = now;
	q->frames++;
	q->shortest = min(q->shortest, took);
	q->longest = max(q->longest, took);
	if (q->goal && took > q->goal + q->goal / 2)
		q->late++;
	if (q->frames < WINDOW)
		goto out;

	span = now - q->since;
	for (i = 0; i < NR_THREADS; i++) {
		if (!q->thread[i].task)
			continue;
		ran = READ_ONCE(q->thread[i].task->se.sum_exec_runtime);
		busy += div64_u64((ran - q->thread[i].ran) * 100, span);
		q->thread[i].ran = ran;
	}
	sea_frame_goal(q, div_u64(span, q->frames), busy);
	sea_frame_decide(&q->floor, min(sea_frame_max, 1024u), q->late, busy,
			 sea_gpu_at_limit());
	q->busy = busy;
	q->fps10 = div64_u64(q->frames * 10ULL * NSEC_PER_SEC, span);
	/* which threads do the work changes: a look every four windows, or when it begins */
	if (!(q->windows++ & 3))
		sea_find_threads(q);
	for (i = 0; i < NR_THREADS; i++)
		if (q->thread[i].task)
			sea_set_floor(&q->thread[i], q->floor.level);
	q->since = now;
	q->frames = q->late = q->longest = 0;
	q->shortest = U64_MAX;
out:
	mutex_unlock(&queues_lock);
}

/* nothing was drawn for half a second: no floor is left behind */
static void sea_frame_expire(struct work_struct *work)
{
	u64 now = ktime_get_ns();
	bool more = false;
	int i;

	mutex_lock(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++) {
		if (!queues[i].last)
			continue;
		if (!sea_frame || now - queues[i].last > NSEC_PER_SEC / 2)
			sea_forget(&queues[i]);
		else
			more = true;
	}
	mutex_unlock(&queues_lock);
	if (more)
		schedule_delayed_work(&expire_work, HZ);
}

static int sea_frame_info(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	mutex_lock(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++) {
		struct sea_queue *q = &queues[i];

		if (q->last)
			n += sysfs_emit_at(buf, n, "pid=%d fps=%u.%u goal=%llu busy=%u floor=%u\n",
					   q->pid, q->fps10 / 10, q->fps10 % 10,
					   q->goal ? div64_u64(NSEC_PER_SEC + q->goal / 2, q->goal) : 0,
					   q->busy, q->floor.level);
	}
	mutex_unlock(&queues_lock);
	return n;
}

static const struct kernel_param_ops sea_frame_info_ops = { .get = sea_frame_info };
module_param_cb(sea_frame_info, &sea_frame_info_ops, NULL, 0444);

void sea_frame_exit(void)
{
	int i;

	cancel_delayed_work_sync(&expire_work);
	mutex_lock(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++)
		sea_forget(&queues[i]);
	mutex_unlock(&queues_lock);
}
