// SPDX-License-Identifier: GPL-2.0
/*
 * Keep an app's frames on time with the processor.
 *
 * MediaTek's FPSGO does that in the stock kernels, but it learns of frames from MediaTek's own
 * libgui, which no AOSP based ROM has: there it gets nothing to work with. Every frame ends with
 * a fence for its buffer, though, and mali_kbase makes that one in the process that drew it, on
 * any ROM. Those frames come in through sea_frame_drawn(). Where libgui does tell GED, that is
 * used instead, see sea_frame_queued().
 *
 * What a frame asks of each thread of the app is counted while it runs (sched_stat_runtime, with
 * the core and the clock it had), sea_frame_core.h turns that into a floor for the next one, and
 * uclamp makes the scheduler give it: a clock, and a big core if the small ones are not enough.
 * Two looks at a frame that is not done yet, at 3/4 and at 9/8 of its time, are what FPSGO calls
 * rescue. Everything but the counting happens in one thread of its own.
 *
 * GED already picks the GPU's clock.
 */
#include <linux/cred.h>
#include <linux/hash.h>
#include <linux/hrtimer.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/tracepoint.h>
#include <trace/events/sched.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>

#include "sea_frame.h"
#include "sea_frame_core.h"
#ifndef SEA_FRAME_TEST
#include <ged_gpufreq_v2.h>
#include <ged_kpi.h>
#include <mtk_gpu_utility.h>
#endif

#define NR_QUEUES	6
#define NR_EVENTS	32
#define LOOK		32			/* frames between two looks at which threads work */
#define SMALLEST	16			/* of 1024: a thread that does less is not worth one */
#define PAUSE_NS	(200 * NSEC_PER_MSEC)	/* nothing moved on the screen */
#define IDLE_NS		(300 * NSEC_PER_MSEC)	/* no floor is left behind after this */
#define FORGET_NS	(30 * NSEC_PER_SEC)
#define CHANGE		24			/* of 1024: less is not worth a system call */
#define FIRST_APP	10000

enum sea_kind { SEA_QUEUED, SEA_BEGIN, SEA_DRAWN };

struct sea_event {
	u64 id, at;
	struct task_struct *task;		/* who told, with a reference */
	enum sea_kind kind;
};

/* counted in the middle of the scheduler, hence apart from the rest */
struct sea_count {
	struct task_struct *task;
	atomic64_t work, ran;			/* ns: on the fastest core and clock, and as it was */
};

struct sea_queue {
	u64 id, last;				/* the last frame */
	struct task_struct *leader;
	bool gui;				/* libgui tells of it */
	struct sf_frame f;
	struct sea_count count[SF_THREADS];
	u64 work[SF_THREADS], ran[SF_THREADS];	/* the counters when the frame began */
	unsigned int set[SF_THREADS];		/* the floor the scheduler knows of */
	unsigned int look, fps10;
	int check;
	struct hrtimer timer;
	struct kthread_work check_work;
};

static bool sea_frame = true;
module_param(sea_frame, bool, 0644);
MODULE_PARM_DESC(sea_frame, "give the threads that draw an app's frames the clock they need");
static unsigned int sea_frame_max = 1024;
module_param(sea_frame_max, uint, 0644);
MODULE_PARM_DESC(sea_frame_max, "the highest floor, of 1024");
static unsigned int sea_frame_hz;
module_param(sea_frame_hz, uint, 0644);
MODULE_PARM_DESC(sea_frame_hz, "pictures per second to aim for, 0: as many as the screen shows");
static unsigned long told[3];
module_param_array(told, ulong, NULL, 0444);
MODULE_PARM_DESC(told, "frames heard of through libgui, begun and drawn on the GPU");

static struct sea_queue queues[NR_QUEUES];
static DEFINE_MUTEX(queues_lock);
static u64 fastest = NSEC_PER_SEC / 60;		/* of a screen whose rate nobody tells */

static struct sea_event events[NR_EVENTS];
static unsigned int event_in, event_out;
static DEFINE_RAW_SPINLOCK(event_lock);

static struct kthread_worker *worker;
static void sea_events(struct kthread_work *work);
static DEFINE_KTHREAD_WORK(event_work, sea_events);
static void sea_idle(struct kthread_work *work);
static DEFINE_KTHREAD_DELAYED_WORK(idle_work, sea_idle);

/*
 * One bit per thread that is counted, by a hash of its address: this runs for every thread in
 * the system, and nearly all of them end here.
 */
static DECLARE_BITMAP(counted, 256);

static void sea_ran(void *unused, struct task_struct *p, u64 runtime)
{
	unsigned int cpu;
	u64 work;
	int i, j;

	if (!test_bit(hash_ptr(p, 8), counted))
		return;
	for (i = 0; i < NR_QUEUES; i++) {
		for (j = 0; j < SF_THREADS; j++) {
			struct sea_count *c = &queues[i].count[j];

			if (READ_ONCE(c->task) != p)
				continue;
			cpu = task_cpu(p);
			work = runtime * arch_scale_cpu_capacity(cpu) >> SCHED_CAPACITY_SHIFT;
			work = work * arch_scale_freq_capacity(cpu) >> SCHED_CAPACITY_SHIFT;
			atomic64_add(work, &c->work);
			atomic64_add(runtime, &c->ran);
			return;
		}
	}
}

static bool counting;

static void sea_count_all(bool on)
{
	if (on == counting)
		return;
	if (on) {
		if (register_trace_sched_stat_runtime(sea_ran, NULL))
			return;
	} else {
		unregister_trace_sched_stat_runtime(sea_ran, NULL);
		tracepoint_synchronize_unregister();
	}
	counting = on;
}

static void sea_count_bits(void)
{
	DECLARE_BITMAP(now, 256) = { };
	int i, j;

	for (i = 0; i < NR_QUEUES; i++)
		for (j = 0; j < SF_THREADS; j++)
			if (queues[i].count[j].task)
				__set_bit(hash_ptr(queues[i].count[j].task, 8), now);
	bitmap_copy(counted, now, 256);
}

static void sea_set_floor(struct sea_queue *q, int i, unsigned int floor)
{
	struct task_struct *p = q->count[i].task;
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_flags = SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MIN,
		.sched_util_min = floor ?: -1,	/* back to what its group has */
	};

	if (!p || q->set[i] == floor)
		return;
	if (floor && q->set[i] && floor < sea_frame_max &&
	    abs((int)floor - (int)q->set[i]) < CHANGE)
		return;
	q->set[i] = floor;
	/* a thread that came to draw with a policy of its own keeps to it */
	if (p->flags & PF_EXITING || (p->policy != SCHED_NORMAL && p->policy != SCHED_BATCH))
		return;
	attr.sched_policy = p->policy;
	attr.sched_nice = task_nice(p);
	if (p->sched_reset_on_fork)
		attr.sched_flags |= SCHED_FLAG_RESET_ON_FORK;
	sched_setattr_nocheck(p, &attr);
}

static void sea_apply(struct sea_queue *q)
{
	int i;

	for (i = 0; i < SF_THREADS; i++)
		sea_set_floor(q, i, min(q->f.t[i].floor, sea_frame_max));
}

static void sea_release(struct sea_queue *q)
{
	int i;

	for (i = 0; i < SF_THREADS; i++)
		sea_set_floor(q, i, 0);
}

static void sea_drop(struct sea_queue *q, int i)
{
	struct task_struct *p = q->count[i].task;

	if (!p)
		return;
	sea_set_floor(q, i, 0);
	WRITE_ONCE(q->count[i].task, NULL);
	sf_thread_new(&q->f.t[i]);
	put_task_struct(p);
}

static void sea_forget(struct sea_queue *q)
{
	int i;

	hrtimer_cancel(&q->timer);
	for (i = 0; i < SF_THREADS; i++)
		sea_drop(q, i);
	if (q->leader)
		put_task_struct(q->leader);
	q->leader = NULL;
	q->id = q->last = 0;
	q->gui = false;
	q->look = q->fps10 = 0;
	memset(&q->f, 0, sizeof(q->f));
}

/* the busiest threads of the app, and the one that draws if it is known */
static void sea_find_threads(struct sea_queue *q, struct task_struct *drew)
{
	struct task_struct *best[SF_THREADS] = { drew }, *p;
	unsigned long util[SF_THREADS] = { drew ? ULONG_MAX : 0 }, u;
	int i, j;

	rcu_read_lock();
	for_each_thread(q->leader, p) {
		u = READ_ONCE(p->se.avg.util_avg);
		if (p == drew || u < SMALLEST || p->flags & PF_EXITING)
			continue;
		for (i = 0; i < SF_THREADS && u <= util[i]; i++)
			;
		if (i == SF_THREADS)
			continue;
		for (j = SF_THREADS - 1; j > i; j--) {
			util[j] = util[j - 1];
			best[j] = best[j - 1];
		}
		util[i] = u;
		best[i] = p;
	}
	for (i = 0; i < SF_THREADS; i++)
		if (best[i])
			get_task_struct(best[i]);
	rcu_read_unlock();

	/* those that stay keep what is known of them */
	for (i = 0; i < SF_THREADS; i++) {
		if (!q->count[i].task)
			continue;
		for (j = 0; j < SF_THREADS; j++)
			if (q->count[i].task == best[j])
				break;
		if (j == SF_THREADS) {
			sea_drop(q, i);
			continue;
		}
		put_task_struct(best[j]);
		best[j] = NULL;
	}
	for (i = 0, j = 0; j < SF_THREADS; j++) {
		if (!best[j])
			continue;
		while (q->count[i].task)
			i++;
		sf_thread_new(&q->f.t[i]);
		q->work[i] = atomic64_read(&q->count[i].work);
		q->ran[i] = atomic64_read(&q->count[i].ran);
		WRITE_ONCE(q->count[i].task, best[j]);
	}
	sea_count_bits();
}

/* some frames without a gap: what rate of a screen was that? */
static void sea_learn_screen(u64 average, u64 longest)
{
	static const int rates[] = { 144, 120, 90, 75, 72 };
	int i;

	if (longest > average + average / 2)
		return;
	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		u64 period = NSEC_PER_SEC / rates[i];

		if (period < fastest && average < period + period / 32) {
			fastest = period;
			return;
		}
	}
}

/* ns between two pictures on the screen */
static u64 sea_screen(void)
{
	u64 period = fastest;
#ifndef SEA_FRAME_TEST
	int hz = ged_kpi_get_panel_refresh_rate();

	if (hz >= 30 && hz <= 144)
		period = min_t(u64, period, NSEC_PER_SEC / hz);
#endif
	if (sea_frame_hz >= 10 && sea_frame_hz <= 144)
		period = NSEC_PER_SEC / sea_frame_hz;
	return period;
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

/* what each thread did since the frame began */
static u64 sea_progress(struct sea_queue *q, bool end)
{
	u64 work, ran, sum = 0;
	int i;

	for (i = 0; i < SF_THREADS; i++) {
		if (!q->count[i].task)
			continue;
		work = atomic64_read(&q->count[i].work);
		ran = atomic64_read(&q->count[i].ran);
		q->f.t[i].done = work - q->work[i];
		sum += ran - q->ran[i];
		if (end) {
			q->work[i] = work;
			q->ran[i] = ran;
		}
	}
	return sum;
}

static void sea_arm(struct sea_queue *q, u64 now)
{
	u64 at = sf_next_check(&q->f, q->check);

	if (at)
		hrtimer_start(&q->timer, ns_to_ktime(max(q->last + at, now + NSEC_PER_USEC * 50)),
			      HRTIMER_MODE_ABS);
}

static enum hrtimer_restart sea_timer(struct hrtimer *timer)
{
	struct sea_queue *q = container_of(timer, struct sea_queue, timer);

	kthread_queue_work(worker, &q->check_work);
	return HRTIMER_NORESTART;
}

static void sea_check(struct kthread_work *work)
{
	struct sea_queue *q = container_of(work, struct sea_queue, check_work);
	u64 now = ktime_get_ns(), at;

	guard(mutex)(&queues_lock);
	at = sf_next_check(&q->f, q->check);
	/* the frame ended while this was on its way */
	if (!sea_frame || !q->id || !at || now < q->last + at)
		return;
	sea_progress(q, false);
	if (sf_frame_check(&q->f, q->check, sea_frame_max))
		sea_apply(q);
	q->check++;
	sea_arm(q, now);
}

static struct sea_queue *sea_get_queue(struct sea_event *e, bool make)
{
	struct sea_queue *oldest = &queues[0];
	int i;

	for (i = 0; i < NR_QUEUES; i++) {
		/* the same frames come twice where libgui tells of them too */
		if (e->kind != SEA_QUEUED && queues[i].gui && queues[i].leader == e->task->group_leader)
			return NULL;
		if (queues[i].id == e->id && queues[i].leader == e->task->group_leader)
			return &queues[i];
	}
	if (!make)
		return NULL;
	for (i = 0; i < NR_QUEUES; i++) {
		if (e->kind == SEA_QUEUED && !queues[i].gui && queues[i].leader &&
		    queues[i].leader == e->task->group_leader)
			sea_forget(&queues[i]);
		if (queues[i].last < oldest->last)
			oldest = &queues[i];
	}
	sea_forget(oldest);
	oldest->id = e->id;
	oldest->gui = e->kind == SEA_QUEUED;
	oldest->leader = get_task_struct(e->task->group_leader);
	return oldest;
}

static void sea_frame_end(struct sea_event *e)
{
	struct sea_queue *q = sea_get_queue(e, true);
	u64 took, ran;

	if (!q)
		return;
	took = e->at - q->last;
	hrtimer_cancel(&q->timer);
	q->check = 0;
	sea_count_all(true);
	kthread_mod_delayed_work(worker, &idle_work, nsecs_to_jiffies(IDLE_NS));

	/* the first one, or the first after a pause: nothing to learn from how long it took */
	if (!q->last || took > PAUSE_NS) {
		if (!q->look)
			sea_find_threads(q, q->gui ? e->task : NULL);
		sea_progress(q, true);
		q->last = e->at;
		sf_pause(&q->f);
		sea_apply(q);
		return;
	}
	ran = sea_progress(q, true);
	q->last = e->at;
	sf_frame_end(&q->f, took, sea_screen(), min_t(u64, div64_u64(ran * 100, took), 800),
		     sea_gpu_at_limit(), sea_frame_max);
	q->fps10 = q->fps10 ? (q->fps10 * 15 + div64_u64(10 * NSEC_PER_SEC, took)) / 16 :
			      div64_u64(10 * NSEC_PER_SEC, took);
	if (q->f.frames == SF_WINDOW / 2)
		sea_learn_screen(div64_u64(q->f.window, q->f.frames), q->f.longest);
	/* which threads do the work changes: a look now and then, and when an app begins */
	if (!(++q->look % LOOK) || q->look == 4)
		sea_find_threads(q, q->gui ? e->task : NULL);
	sea_apply(q);
	sea_arm(q, ktime_get_ns());
}

/* an app draws again after a pause: its first frame gets what the last ones needed */
static void sea_frame_first(struct sea_event *e)
{
	struct sea_queue *q = sea_get_queue(e, false);

	if (q && q->last && e->at - q->last > PAUSE_NS) {
		sea_count_all(true);
		sf_pause(&q->f);
		sea_apply(q);
		kthread_mod_delayed_work(worker, &idle_work, nsecs_to_jiffies(IDLE_NS));
	}
}

static void sea_events(struct kthread_work *work)
{
	struct sea_event e;

	for (;;) {
		raw_spin_lock_irq(&event_lock);
		if (event_out == event_in) {
			raw_spin_unlock_irq(&event_lock);
			return;
		}
		e = events[event_out++ % NR_EVENTS];
		raw_spin_unlock_irq(&event_lock);

		mutex_lock(&queues_lock);
		if (!sea_frame)
			;
		else if (e.kind == SEA_BEGIN)
			sea_frame_first(&e);
		else
			sea_frame_end(&e);
		mutex_unlock(&queues_lock);
		put_task_struct(e.task);
	}
}

static void sea_tell(enum sea_kind kind, u64 id)
{
	unsigned long flags;
	bool full;

	if (!sea_frame || !worker || !id || __kuid_val(current_uid()) < FIRST_APP)
		return;
	told[kind]++;
	raw_spin_lock_irqsave(&event_lock, flags);
	full = event_in - event_out == NR_EVENTS;
	if (!full)
		events[event_in++ % NR_EVENTS] = (struct sea_event) {
			.id = id, .at = ktime_get_ns(), .kind = kind,
			.task = get_task_struct(current),
		};
	raw_spin_unlock_irqrestore(&event_lock, flags);
	kthread_queue_work(worker, &event_work);
}

void sea_frame_queued(u64 queue)
{
	sea_tell(SEA_QUEUED, queue);
}

void sea_frame_begin(u64 context)
{
	sea_tell(SEA_BEGIN, context);
}
EXPORT_SYMBOL_GPL(sea_frame_begin);

void sea_frame_drawn(u64 context)
{
	sea_tell(SEA_DRAWN, context);
}
EXPORT_SYMBOL_GPL(sea_frame_drawn);

/* nothing was drawn for a while: no floor is left behind, but what is known stays a while */
static void sea_idle(struct kthread_work *work)
{
	u64 now = ktime_get_ns();
	bool drawing = false, known = false;
	int i;

	guard(mutex)(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++) {
		struct sea_queue *q = &queues[i];

		if (!q->id)
			continue;
		if (!sea_frame || now - q->last > FORGET_NS || q->leader->flags & PF_EXITING) {
			sea_forget(q);
			continue;
		}
		known = true;
		if (now - q->last < IDLE_NS - NSEC_PER_MSEC * 10) {
			drawing = true;
			continue;
		}
		sea_release(q);
		sf_pause(&q->f);
	}
	sea_count_bits();
	if (!drawing)
		sea_count_all(false);
	if (drawing || known)
		kthread_queue_delayed_work(worker, &idle_work,
					   drawing ? nsecs_to_jiffies(IDLE_NS) : 10 * HZ);
}

static int sea_frame_info(char *buf, const struct kernel_param *kp)
{
	int i, j, n = 0;

	guard(mutex)(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++) {
		struct sea_queue *q = &queues[i];
		unsigned int floor = 0;

		if (!q->id || !q->f.seen)
			continue;
		for (j = 0; j < SF_THREADS; j++)
			floor = max(floor, q->set[j]);
		n += sysfs_emit_at(buf, n,
				   "pid=%d fps=%u.%u goal=%llu busy=%u floor=%u gain=%u late=%u rescued=%u frames=%u from=%s:",
				   q->leader->tgid, q->fps10 / 10, q->fps10 % 10,
				   q->f.goal ? div64_u64(NSEC_PER_SEC + q->f.goal / 2, q->f.goal) : 0,
				   q->f.busy, floor, q->f.gain * 100 / SF_ONE, q->f.late_all,
				   q->f.rescued, q->f.seen, q->gui ? "libgui" : "mali");
		for (j = 0; j < SF_THREADS; j++)
			if (q->count[j].task)
				n += sysfs_emit_at(buf, n, " %.15s/%llu/%u", q->count[j].task->comm,
						   div64_u64(q->f.t[j].mean, 1000), q->set[j]);
		n += sysfs_emit_at(buf, n, "\n");
	}
	return n;
}

static const struct kernel_param_ops sea_frame_info_ops = { .get = sea_frame_info };
module_param_cb(sea_frame_info, &sea_frame_info_ops, NULL, 0444);

int sea_frame_init(void)
{
	struct kthread_worker *w;
	int i;

	for (i = 0; i < NR_QUEUES; i++) {
		hrtimer_setup(&queues[i].timer, sea_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
		kthread_init_work(&queues[i].check_work, sea_check);
	}
	w = kthread_run_worker(0, "sea_frame");
	if (IS_ERR(w))
		return PTR_ERR(w);
	sched_set_fifo_low(w->task);
	worker = w;
	return 0;
}

void sea_frame_exit(void)
{
	struct kthread_worker *w = worker;
	int i;

	if (!w)
		return;
	sea_frame = false;
	worker = NULL;
	kthread_cancel_delayed_work_sync(&idle_work);
	mutex_lock(&queues_lock);
	for (i = 0; i < NR_QUEUES; i++)
		sea_forget(&queues[i]);
	sea_count_all(false);
	mutex_unlock(&queues_lock);
	kthread_destroy_worker(w);
}

#ifdef SEA_FRAME_TEST
/* the program that draws writes here, see frame-test.c */
static int sea_test_set(const char *val, const struct kernel_param *kp)
{
	sea_tell(val[0] == 'b' ? SEA_BEGIN : val[0] == 'q' ? SEA_QUEUED : SEA_DRAWN, 1 + current->tgid);
	return 0;
}
static const struct kernel_param_ops sea_test_ops = { .set = sea_test_set };
module_param_cb(test, &sea_test_ops, NULL, 0644);
module_init(sea_frame_init);
module_exit(sea_frame_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sea_frame on its own, for tests");
#endif
