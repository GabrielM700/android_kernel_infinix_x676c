/* SPDX-License-Identifier: GPL-2.0 */
/* 4.19 interfaces used by the Microtrust driver, on top of current ones. */
#ifndef _TEEI_COMPAT_H
#define _TEEI_COMPAT_H

#include <linux/device/class.h>
#include <linux/ktime.h>
#include <linux/panic_notifier.h>
#include <linux/timekeeping.h>
#include <linux/types.h>
#include <uapi/linux/sched/types.h>
#include <asm/barrier.h>
#include <asm/cache.h>

/* build switches of the original Kconfig (sea_defconfig values) */
#define CONFIG_MICROTRUST_TEE_SUPPORT 1
#define CONFIG_MICROTRUST_FP_DRIVER 1
#define CONFIG_MICROTRUST_VFS_DRIVER 1
#define CONFIG_MICROTRUST_KEYMASTER_DRIVER 1
#define CONFIG_MICROTRUST_TZ_LOG 1

/*
 * The secure OS takes 32-bit physical addresses. The driver asked for
 * GFP_DMA, which meant "below 4 GiB" on 4.19; without ZONE_DMA that would
 * now silently return any page.
 */
#define TEEI_GFP_LOW	GFP_DMA32

struct teei_timeval {
	long tv_sec;
	long tv_usec;
};

static inline void teei_gettimeofday(struct teei_timeval *tv)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / 1000;
}

/* clean and invalidate to PoC; the arch helper is not exported */
static inline void teei_flush_dcache(void *addr, size_t len)
{
	unsigned long line = cache_line_size();
	unsigned long p = (unsigned long)addr & ~(line - 1);
	unsigned long end = (unsigned long)addr + len;

	dsb(sy);
	for (; p < end; p += line)
		asm volatile("dc civac, %0" : : "r" (p) : "memory");
	dsb(sy);
}

int teei_vfs_init(void);
void teei_vfs_exit(void);
int teei_tee_init(void);
void teei_tee_exit(void);
int soter_driver_init(void);
void soter_driver_exit(void);
int teei_keymaster_init(void);
void teei_keymaster_exit(void);
int teei_fp_init(void);
void teei_fp_exit(void);

#endif
