/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SEA_FRAME_H
#define SEA_FRAME_H

#include <linux/types.h>

/* from the thread that drew it: a buffer went into this queue. MediaTek's libgui tells GED */
void sea_frame_queued(u64 queue);
/* from a process that uses the GPU: the jobs of a frame begin, and the fence for its buffer */
void sea_frame_begin(u64 context);
void sea_frame_drawn(u64 context);
int sea_frame_init(void);
void sea_frame_exit(void);

#endif
