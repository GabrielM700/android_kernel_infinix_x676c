/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_SEAFB_H
#define __ASM_SEAFB_H

/* From /chosen atag,videolfb and mblock-18-framebuffer on the device */
#define SEAFB_BASE		0x7bc10000
#define SEAFB_WIDTH		1080
#define SEAFB_HEIGHT		2400
#define SEAFB_STRIDE		(1080 * 4)	/* confirmed on the device */
#define SEAFB_PAGE_SIZE		(SEAFB_STRIDE * SEAFB_HEIGHT)
#define SEAFB_PAGES		3
#define SEAFB_BAR_Y		160
#define SEAFB_BAR_H		48

#ifndef __ASSEMBLY__
#ifdef CONFIG_ARM64_SEA_FB_LOG
void seafb_early_bar(void);
void seafb_register(void);
#else
static inline void seafb_early_bar(void) { }
static inline void seafb_register(void) { }
#endif
#endif
#endif
