/*
 * libpowerhal.so for the Redmi Note 12S (MT6781)
 *
 * MediaTek's power service only passes requests on to this library. The vendor image
 * for the AOSP ROMs has the service but not the library, so neither a touch nor
 * starting an app ever raised a clock. This one does, with what every kernel for the
 * phone offers: cpufreq, cpuctl and the GPU driver's floor.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

extern int open(const char *, int, ...), close(int), usleep(unsigned), kill(int, int);
extern long read(int, void *, size_t), write(int, const void *, size_t), strtol(const char *, char **, int);
extern int snprintf(char *, size_t, const char *, ...), clock_gettime(int, void *);
extern int pthread_mutex_lock(void *), pthread_mutex_unlock(void *), pthread_cond_signal(void *);
extern int pthread_cond_wait(void *, void *), pthread_cond_timedwait_monotonic_np(void *, void *, const void *);
extern int pthread_create(void *, const void *, void *(*)(void *), void *), pthread_detach(long);
extern int __android_log_print(int, const char *, const char *, ...);
extern int *__errno(void);
#define LOG(p, ...) __android_log_print(p, "libPowerHal", __VA_ARGS__)
#define API __attribute__((visibility("default")))

#ifndef ROOT
#define ROOT ""
#endif
#define CPU ROOT "/sys/devices/system/cpu/cpufreq/policy"

enum { LITTLE, BIG, TOP_APP, GPU, NUM_KNOBS };

static struct knob {
	const char *path, *max_path;
	int max;	/* kHz for the CPUs */
	int now;	/* what this library asks for, 0 nothing */
	char idle[16];	/* what was there before */
	bool absent;
} knobs[NUM_KNOBS] = {
	[LITTLE]  = { CPU "0/scaling_min_freq", CPU "0/cpuinfo_max_freq", 0, 0, "", false },
	[BIG]     = { CPU "6/scaling_min_freq", CPU "6/cpuinfo_max_freq", 0, 0, "", false },
	[TOP_APP] = { ROOT "/dev/cpuctl/top-app/cpu.uclamp.min", NULL, 100, 0, "", false },
	/* the driver counts from the highest clock down; past the end is no floor */
	[GPU]     = { ROOT "/sys/kernel/ged/hal/custom_boost_gpu_freq", NULL, 100, 0, "999", false },
};

/* percent of the highest clock, percent of the CPU for TOP_APP; hold in ms */
static const struct hint {
	int id;
	uint8_t want[NUM_KNOBS];
	int least, most;
	const char *name;
} hints[] = {
	/* Android asks again every 100 ms while the finger moves; outlast a fling */
	{ 902, { 65, 60, 35, 25 }, 400, 1500, "touch" },
	{ 903, { 50, 0, 20, 10 }, 100, 300, "frame soon" },
	/* until the first frame of the app; the service would allow 30 s */
	{ 913, { 100, 100, 80, 50 }, 200, 5000, "app start" },
	{ 924, { 100, 100, 60, 60 }, 200, 5000, "game loading" },
};

#define MAX_LOCKS 64
static struct lock {
	int handle, pid;
	int64_t until;		/* ms, 0 until released */
	int want[NUM_KNOBS];
} locks[MAX_LOCKS];

static long mutex[5], cond[6];
static int next_handle = 1;
static bool ready, screen_off;

static int64_t now_ms(void)
{
	int64_t ts[2];

	clock_gettime(1 /* CLOCK_MONOTONIC */, ts);
	return ts[0] * 1000 + ts[1] / 1000000;
}

static int get(const char *path, char *buf, int len)
{
	int fd = open(path, 02000000 /* O_CLOEXEC */), n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	buf[n > 0 ? n : 0] = 0;
	return n > 0 ? 0 : -1;
}

static int put(const char *path, const char *val)
{
	int fd = open(path, 02000001 /* O_WRONLY | O_CLOEXEC */), n = 0;

	while (val[n])
		n++;
	if (fd < 0)
		return -*__errno();
	n = write(fd, val, n) == n ? 0 : -*__errno();
	close(fd);
	return n;
}

/* with the mutex held */
static void apply(void)
{
	int64_t t = now_ms();
	int i, k;

	for (i = 0; i < MAX_LOCKS; i++)
		if (locks[i].handle && locks[i].until && locks[i].until <= t)
			locks[i].handle = 0;
	for (k = 0; k < NUM_KNOBS; k++) {
		struct knob *n = &knobs[k];
		char val[16];
		int want = 0, ret;

		for (i = 0; i < MAX_LOCKS && !screen_off; i++)
			if (locks[i].handle && locks[i].want[k] > want)
				want = locks[i].want[k];
		if (want > n->max)
			want = n->max;
		if (n->absent || want == n->now)
			continue;
		if (k == GPU) {
			/* 49 steps, nearly even */
			snprintf(val, sizeof(val), "%d", want ? (100 - want) * 48 / 100 : 999);
		} else {
			/* someone else may have set it since; put that back later */
			if (!n->now && get(n->path, n->idle, sizeof(n->idle))) {
				LOG(5, "no %s", n->path);
				n->absent = true;
				continue;
			}
			snprintf(val, sizeof(val), "%d", want);
		}
		ret = put(n->path, want || k == GPU ? val : n->idle);
		if (ret) {
			LOG(5, "%s: error %d", n->path, -ret);
			/* missing for good, or a state that passes, as with a CPU offline */
			n->absent = ret == -2 || ret == -13 || ret == -30;
		}
		n->now = want;
	}
}

static void *worker(void *unused)
{
	(void)unused;
	pthread_mutex_lock(mutex);
	for (;;) {
		int64_t next = 0, ts[2], t;
		bool forever = false;
		int i;

		apply();
		t = now_ms();
		for (i = 0; i < MAX_LOCKS; i++) {
			struct lock *l = &locks[i];

			if (!l->handle)
				continue;
			/* a client that died never releases */
			if (!l->until && l->pid > 0 && kill(l->pid, 0) && *__errno() == 3 /* ESRCH */) {
				l->until = t;
				next = t;
				continue;
			}
			forever |= !l->until;
			if (l->until && (!next || l->until < next))
				next = l->until;
		}
		if (forever && (!next || next > t + 10000))
			next = t + 10000;
		if (!next) {
			pthread_cond_wait(cond, mutex);
			continue;
		}
		ts[0] = next / 1000;
		ts[1] = next % 1000 * 1000000;
		pthread_cond_timedwait_monotonic_np(cond, mutex, ts);
	}
	return NULL;
}

/* with the mutex held; returns the handle */
static int add(int handle, int pid, int ms, const int *want)
{
	struct lock *l = NULL;
	int i;

	for (i = 0; i < MAX_LOCKS; i++) {
		if (handle > 0 && locks[i].handle == handle) {
			l = &locks[i];
			break;
		}
		if (!locks[i].handle && !l)
			l = &locks[i];
	}
	if (!l)
		return -1;
	if (l->handle != handle || handle <= 0) {
		l->handle = next_handle++;
		if (next_handle <= 0)
			next_handle = 1;
	}
	l->pid = pid;
	l->until = ms > 0 ? now_ms() + ms : 0;
	for (i = 0; i < NUM_KNOBS; i++)
		l->want[i] = want[i];
	apply();
	pthread_cond_signal(cond);
	return l->handle;
}

API int libpowerhal_Init(int need_worker)
{
	char buf[16];
	long thread;
	int i;

	(void)need_worker;
	pthread_mutex_lock(mutex);
	if (!ready) {
		for (i = LITTLE; i <= BIG; i++)
			if (!get(knobs[i].max_path, buf, sizeof(buf)))
				knobs[i].max = strtol(buf, NULL, 10);
		if (!pthread_create(&thread, NULL, worker, NULL)) {
			pthread_detach(thread);
			ready = true;
		}
		LOG(4, "ready %d, CPUs up to %d and %d kHz", ready, knobs[LITTLE].max, knobs[BIG].max);
	}
	pthread_mutex_unlock(mutex);
	return 1;
}

API int libpowerhal_CusLockHint(int id, int ms, int pid)
{
	static int last[sizeof(hints) / sizeof(hints[0])];
	int want[NUM_KNOBS], i, k, ret = 0;

	(void)pid;
	for (i = 0; i < (int)(sizeof(hints) / sizeof(hints[0])); i++) {
		const struct hint *h = &hints[i];

		if (h->id != id)
			continue;
		if (ms < h->least)
			ms = h->least;
		if (ms > h->most)
			ms = h->most;
		pthread_mutex_lock(mutex);
		for (k = 0; k < NUM_KNOBS; k++)
			want[k] = k <= BIG ? knobs[k].max / 100 * h->want[k] : h->want[k];
		/*
		 * The same touch again only lasts longer. The others are released by
		 * handle, the old one after the new one was asked for.
		 */
		if (ready)
			last[i] = ret = add(id < 910 ? last[i] : 0, 0, ms, want);
		pthread_mutex_unlock(mutex);
		return ret;
	}
	return 0;
}

API int libpowerhal_CusLockHint_data(int id, int ms, int pid, int *data, int len)
{
	(void)data; (void)len;
	return libpowerhal_CusLockHint(id, ms, pid);
}

/* pairs of resource and value; the resources that exist here */
API int libpowerhal_LockAcq(int *list, int handle, int size, int pid, int tid, int ms)
{
	int want[NUM_KNOBS] = { 0 }, i, ret = 0;
	bool any = false;

	(void)tid;
	if (!list || size <= 0 || size > 256)
		return 0;
	for (i = 0; i + 1 < size; i += 2) {
		int k = list[i] == 0x00400000 ? LITTLE : list[i] == 0x00400100 ? BIG :
			list[i] == 0x01408300 ? TOP_APP : -1;

		if (k >= 0 && list[i + 1] > want[k]) {
			want[k] = list[i + 1];
			any = true;
		}
	}
	if (!any)
		return handle > 0 ? handle : 0;
	pthread_mutex_lock(mutex);
	if (ready)
		ret = add(handle, pid, ms, want);
	pthread_mutex_unlock(mutex);
	return ret;
}

API int libpowerhal_LockRel(int handle)
{
	int i;

	pthread_mutex_lock(mutex);
	for (i = 0; i < MAX_LOCKS && handle > 0; i++)
		if (locks[i].handle == handle)
			locks[i].handle = 0;
	apply();
	pthread_mutex_unlock(mutex);
	return 0;
}

static int screen(bool off)
{
	pthread_mutex_lock(mutex);
	screen_off = off;
	apply();
	pthread_mutex_unlock(mutex);
	return 0;
}

API int libpowerhal_UserScnDisableAll(void) { return screen(true); }
API int libpowerhal_UserScnRestoreAll(void) { return screen(false); }

/* number of clusters, CPUs in one, its lowest and highest clock */
API int libpowerhal_UserGetCapability(int cmd, int id)
{
	switch (cmd) {
	case 1:
		return 2;
	case 2:
		return id == 0 ? 6 : id == 1 ? 2 : 0;
	case 4:
		return id == 0 || id == 1 ? knobs[id].max : 0;
	}
	return 0;
}

API int libpowerhal_SetSysInfo(int type, const char *data) { (void)type; (void)data; return 0; }
API int libpowerhal_NotifyAppState(const char *pack, const char *act, int state, int pid, int uid)
{
	(void)pack; (void)act; (void)state; (void)pid; (void)uid;
	return 0;
}
API int libpowerhal_SetScnCallback(int scn, const void *cb) { (void)scn; (void)cb; return 0; }
API int libpowerhal_wrap_SetScnUpdateCallback(int scn, const void *cb) { (void)scn; (void)cb; return 0; }
