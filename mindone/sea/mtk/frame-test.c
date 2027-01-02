// SPDX-License-Identifier: GPL-2.0
/*
 * Init for a small machine in QEMU: loads sea_frame.c built with SEA_FRAME_TEST and plays an app
 * of three threads that draws 60 frames a second, pauses, gets heavier and goes away while it
 * draws. Shows what floors the scheduler has for them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define P "/sys/module/sea_frame_test/parameters/"
struct attr { unsigned size, policy; unsigned long long flags; int nice; unsigned prio; unsigned long long a, b, c; unsigned umin, umax; };

static unsigned long long now(int c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void burn(double ms) { unsigned long long e = now(CLOCK_THREAD_CPUTIME_ID) + ms * 1e6; while (now(CLOCK_THREAD_CPUTIME_ID) < e) for (volatile int i = 0; i < 200; i++) ; }
static int floor_of(int tid) { struct attr a = { 0 }; return syscall(SYS_sched_getattr, tid, &a, sizeof(a), 0) ? -errno : (int)a.umin; }
static void show(const char *what) { char b[2048]; int f = open(P "sea_frame_info", O_RDONLY), n = read(f, b, sizeof(b) - 1); close(f); b[n > 0 ? n : 0] = 0; printf("FT %s: %s", what, n > 0 ? b : "(vazio)\n"); }
static void put(const char *f, const char *v) { int d = open(f, O_WRONLY); if (d < 0 || write(d, v, strlen(v)) < 0) printf("FT %s: %s\n", f, strerror(errno)); close(d); }

static volatile int turn, stop, tids[3]; static double load[2] = { 2, 2 }; static volatile int frames;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t c = PTHREAD_COND_INITIALIZER;
static void *draw(void *u) { tids[1] = syscall(SYS_gettid); prctl(PR_SET_NAME, "RenderThread"); for (;;) { pthread_mutex_lock(&m); while (!turn && !stop) pthread_cond_wait(&c, &m); turn = 0; pthread_mutex_unlock(&m); if (stop) return 0; burn(load[1]); put(P "test", "d"); frames++; } }
static void *other(void *u) { tids[2] = syscall(SYS_gettid); prctl(PR_SET_NAME, "loader"); while (!stop) { burn(1); usleep(30000); } return 0; }
static void play(double s, unsigned long long gap) { unsigned long long next = now(CLOCK_MONOTONIC), end = next + s * 1e9; while (next < end) { burn(load[0]); pthread_mutex_lock(&m); turn = 1; pthread_cond_signal(&c); pthread_mutex_unlock(&m); next += gap; long long w = next - now(CLOCK_MONOTONIC); if (w > 0) usleep(w / 1000); } }
static void floors(const char *w) { printf("FT   pisos %s: main %d render %d loader %d, quadros %d\n", w, floor_of(tids[0]), floor_of(tids[1]), floor_of(tids[2]), frames); }

int main(void)
{
	if (getpid() != 1) return 0;
	mkdir("/dev", 0755); mkdir("/proc", 0755); mkdir("/sys", 0755); mount("d", "/dev", "devtmpfs", 0, 0); mount("p", "/proc", "proc", 0, 0); mount("s", "/sys", "sysfs", 0, 0);
	int k = open("/dev/console", O_RDWR); dup2(k, 1); dup2(k, 2); setbuf(stdout, 0);
	k = open("/sea_frame_test.ko", O_RDONLY); printf("FT insmod %ld\n", (long)syscall(SYS_finit_module, k, "", 0)); close(k); chmod(P "test", 0666);
	for (int app = 0; app < 3; app++) {
		int pid = fork();
		if (!pid) {
			pthread_t a, b; setgid(10001 + app); setuid(10001 + app); tids[0] = syscall(SYS_gettid); prctl(PR_SET_NAME, "game-main");
			pthread_create(&a, 0, draw, 0); pthread_create(&b, 0, other, 0); usleep(20000);
			play(4, 16666667); show("60 por segundo, leve"); floors("leve");
			sleep(1); floors("depois de 1 s parado");
			put(P "test", "b"); usleep(20000); floors("ao recomecar");
			load[0] = 5; load[1] = 6; play(4, 16666667); show("pesado"); floors("pesado");
			load[0] = 1; load[1] = 1; play(5, 33333333); show("30 de proposito"); floors("30");
			if (app == 1) { play(0.5, 16666667); _exit(0); }	/* in the middle of a frame */
			stop = 1; pthread_cond_broadcast(&c); pthread_join(a, 0); pthread_join(b, 0); _exit(0);
		}
		waitpid(pid, 0, 0); printf("FT app %d saiu\n", app);
	}
	for (int i = 0; i < 9; i++) if (!fork()) { pthread_t a, b; setuid(10100 + i); tids[0] = syscall(SYS_gettid); pthread_create(&a, 0, draw, 0); pthread_create(&b, 0, other, 0); load[0] = load[1] = 0.3; play(3, 11111111); _exit(0); }
	while (wait(0) > 0) ;
	show("nove ao mesmo tempo, mortos"); sleep(11); show("11 s depois");
	printf("FT rmmod %ld\n", (long)syscall(SYS_delete_module, "sea_frame_test", 0)); sleep(1); printf("FT fim\n"); sync(); reboot(RB_POWER_OFF);
}
