// SPDX-License-Identifier: GPL-2.0-only
/*
 * The proximity sensor of the Redmi Note 12S is ultrasound, played and recorded by the
 * audio chip, and MediaTek's sound HAL keeps the whole phone awake for as long as it is
 * on ("legacy chip": on this one the processor cannot sleep meanwhile). Anything that left
 * the sensor on with the screen off, outside of a call, so cost the phone its sleep.
 *
 * This goes into the sound HAL, between the two places where it takes its orders and what
 * they used to call (see patch_prox.py). Android tells the HAL when the screen goes on and
 * off. Ten seconds after it went off, and with no call of any kind, the sensor is switched
 * off the way Android itself does it; when the screen comes on, it is back. Who asked for it
 * does not notice. In a call nothing changes.
 *
 * Freestanding code: the functions of the HAL and of the C library are its own PLT entries.
 */
#define WAIT_US		10000000
#define MODE_NORMAL	0
#define LOG_INFO	4

struct info {			/* android::UltrasoundUsecaseInfo */
	unsigned char enable;
	int usecase;
};

extern int pthread_mutex_lock(void *m);
extern int pthread_mutex_unlock(void *m);
extern int pthread_create(unsigned long *t, const void *attr, void *(*f)(void *), void *arg);
extern int pthread_detach(unsigned long t);
extern int usleep(unsigned int us);
extern int __android_log_print(int prio, const char *tag, const char *fmt, ...);
/* android::UltrasoundOutOfCallManager::HandleUsecaseRequest(UltrasoundUsecaseInfo &) */
extern int handle_request(void *mgr, struct info *info);
/* android::AudioALSAStreamManager: getInstance(), getMode(), setScreenState(bool) */
extern void *stream_manager(void);
extern int get_mode(void *sm);
extern int set_screen_state(void *sm, int on);

/* all zero at the start, which is an unlocked mutex for bionic */
static struct {
	unsigned long mutex[8];
	void *mgr;
	int usecase;
	unsigned int turn;	/* of the watcher that counts */
	unsigned char screen_off, wanted, paused;
} s __attribute__((section(".bss")));

static int ask(int on)
{
	struct info info = { .enable = on, .usecase = s.usecase };

	return handle_request(s.mgr, &info);
}

static void *watch(void *turn)
{
	int done = 0;

	while (!done) {
		usleep(WAIT_US);
		pthread_mutex_lock(s.mutex);
		if (s.turn != (unsigned int)(unsigned long)turn || !s.screen_off ||
		    !s.wanted || s.paused) {
			done = 1;
		} else if (get_mode(stream_manager()) == MODE_NORMAL) {
			s.paused = !ask(0);
			__android_log_print(LOG_INFO, "sea-prox", "screen off: sensor paused %d",
					    s.paused);
			done = 1;
		}
		pthread_mutex_unlock(s.mutex);
	}
	return 0;
}

static void start_watch(void)
{
	unsigned long t;

	if (!pthread_create(&t, 0, watch, (void *)(unsigned long)++s.turn))
		pthread_detach(t);
}

/* in place of handle_request(): an app, through Android, wants the sensor on or off */
int prox_request(void *mgr, struct info *info)
{
	int ret = 0;

	pthread_mutex_lock(s.mutex);
	s.mgr = mgr;
	if (!s.paused)
		ret = handle_request(mgr, info);
	else if (!info->enable)
		s.paused = 0;		/* is off already */
	if (!ret) {
		s.usecase = info->usecase;
		s.wanted = info->enable;
		if (s.wanted && s.screen_off && !s.paused)
			start_watch();
	}
	pthread_mutex_unlock(s.mutex);
	return ret;
}

/* in place of set_screen_state() */
int prox_screen(void *sm, int on)
{
	pthread_mutex_lock(s.mutex);
	if (on) {
		s.screen_off = 0;
		s.turn++;
		if (s.paused) {
			s.paused = 0;
			__android_log_print(LOG_INFO, "sea-prox", "screen on: sensor back, %d",
					    ask(1));
		}
	} else if (!s.screen_off) {
		s.screen_off = 1;
		if (s.wanted && !s.paused)
			start_watch();
	}
	pthread_mutex_unlock(s.mutex);
	return set_screen_state(sm, on);
}
