/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SEA_FRAME_H
#define SEA_FRAME_H

#include <linux/types.h>

void sea_frame_queued(u64 id);
void sea_frame_exit(void);

#endif
