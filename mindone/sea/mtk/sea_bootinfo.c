// SPDX-License-Identifier: GPL-2.0
/*
 * What the boot loader of MediaTek phones knows of the last run of the kernel is in a bit of
 * SRAM that it names in /chosen. If that says the kernel crashed, the next restart is not
 * simply one: the boot loader writes a dump, switches the phone off and on by its PMIC, and
 * with that forgets where it was told to start, be it itself or the recovery. With a dump left
 * in its partition it even puts the old note back at every start.
 *
 * The kernels of the phone clear their part of it when they start (mboot_params.c in
 * MediaTek's "mrdump"), and that is all this does. A crash is not noted: the restart after it
 * keeps the memory, so the next kernel finds the messages in pstore.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/align.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>

#define RR_SIG		0x43474244
#define RR_OFF_PL	0x04
#define RR_OFF_LK	0x10
#define RR_OFF_LLK	0x14
#define RR_SZ_LK	0x18
#define RR_SZ_BUFFER	0x28
#define RR_OFF_LINUX	0x2c
#define RR_HEADER	0x40

struct rr_desc {	/* as the boot loader writes it, not in the order of a device tree */
	u32 start, size, type, offset;
};

static void __init sea_bootinfo_clear(void __iomem *rr, u32 size)
{
	u32 pl = readl(rr + RR_OFF_PL), lk = readl(rr + RR_OFF_LK);
	u32 llk = readl(rr + RR_OFF_LLK), sz = readl(rr + RR_SZ_LK);
	u32 off = 512, i;

	if (readl(rr) != RR_SIG) {
		pr_info("nothing there\n");
		return;
	}
	if (sz && sz < size && llk < size && lk + ALIGN(sz, 64) == llk)
		off = llk + ALIGN(sz, 64);
	if (off < RR_HEADER || off + 8 > size || pl + 4 > size) {
		pr_info("unknown layout: %#x %#x %#x %#x\n", pl, lk, llk, sz);
		return;
	}
	pr_info("last start: watchdog status %#x, step %#x, exception %#x\n",
		readl(rr + pl), readl(rr + off), readl(rr + off + 4));
	writel(off, rr + RR_OFF_LINUX);
	writel(size, rr + RR_SZ_BUFFER);
	for (i = off; i + 4 <= size; i += 4)
		writel(0, rr + i);
}

static int __init sea_bootinfo_init(void)
{
	const struct rr_desc *d;
	void __iomem *rr;
	int len;

	/* never fail: the phone would not start without this module */
	d = of_get_property(of_chosen, "ram_console", &len);
	if (!d || len < sizeof(*d)) {
		pr_info("not told where\n");
		return 0;
	}
	if (d->type != 1 || d->size < 2 * RR_HEADER || d->size > SZ_64K ||
	    !IS_ALIGNED(d->start | d->size, 4)) {
		pr_info("unknown place: %#x %#x type %u\n", d->start, d->size, d->type);
		return 0;
	}
	rr = ioremap(d->start, d->size);
	if (!rr)
		return 0;
	sea_bootinfo_clear(rr, d->size);
	iounmap(rr);
	return 0;
}
module_init(sea_bootinfo_init);

/* nothing to undo, but it can be unloaded and loaded again */
static void __exit sea_bootinfo_exit(void)
{
}
module_exit(sea_bootinfo_exit);

MODULE_DESCRIPTION("Redmi Note 12S: clear the boot loader's note of an old crash");
MODULE_LICENSE("GPL");
