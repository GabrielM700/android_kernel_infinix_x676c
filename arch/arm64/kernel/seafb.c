// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up only: kernel log on the framebuffer the Redmi Note 12S bootloader
 * leaves enabled (video mode panel, so memory writes show up on screen).
 *
 * Progress markers, from the top of the screen:
 *   white bar  kernel entered (head.S, MMU off)
 *   green bar  setup_arch() reached with the kernel page tables
 *   text       console registered
 */
#include <linux/console.h>
#include <linux/font.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/string.h>

#include <asm/cacheflush.h>
#include <asm/early_ioremap.h>
#include <asm/seafb.h>

#define SCALE		2
#define FONT_W		8
#define FONT_H		16
#define LINE_H		(FONT_H * SCALE)
#define COLS		(SEAFB_WIDTH / (FONT_W * SCALE))
#define TOP		(SEAFB_BAR_Y + 3 * SEAFB_BAR_H)
/* two copies of the log, one per candidate line pitch */
#define HALF_H		((SEAFB_HEIGHT - TOP - 64) / 2)
#define ROWS		(HALF_H / LINE_H - 2)

static const unsigned int strides[] = { 1080 * 4, SEAFB_STRIDE };

static bool linear_map_ready;
static unsigned int cur_row, cur_col;

/* Fill scanlines [y, y + h) of each buffer; @text NULL means solid @color. */
static __ref void seafb_draw(unsigned int stride, unsigned int y, unsigned int h,
			     const char *text, unsigned int col,
			     unsigned int len, u32 color)
{
	size_t size = h * stride;
	unsigned int page, row, i, bit, s;

	for (page = 0; page < SEAFB_PAGES; page++) {
		phys_addr_t pa = SEAFB_BASE + page * stride * SEAFB_HEIGHT +
				 y * stride;
		void *map;

		if (linear_map_ready)
			map = phys_to_virt(pa);
		else
			map = early_memremap_prot(pa, size,
				pgprot_val(pgprot_writecombine(PAGE_KERNEL)));
		if (!map)
			return;

		if (!text) {
			memset32(map, color, size / 4);
		} else {
			for (row = 0; row < h; row++) {
				u32 *p = map + row * stride +
					 col * FONT_W * SCALE * 4;

				for (i = 0; i < len; i++) {
					const u8 *glyph = font_vga_8x16.data;
					u8 bits = glyph[(u8)text[i] * FONT_H +
							row / SCALE];

					for (bit = 0; bit < FONT_W; bit++)
						for (s = 0; s < SCALE; s++)
							*p++ = bits & (0x80 >> bit) ?
								color : 0xff000000;
				}
			}
		}

		if (linear_map_ready)
			dcache_clean_poc((unsigned long)map,
					 (unsigned long)map + size);
		else
			early_memunmap(map, size);
	}
}

/* Draw one text row in both halves; @text NULL clears it. */
static void seafb_row(unsigned int row, const char *text, unsigned int col,
		      unsigned int len)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(strides); i++)
		seafb_draw(strides[i], TOP + i * HALF_H + row * LINE_H, LINE_H,
			   text, col, len, text ? 0xffffffff : 0xff000000);
}

static void seafb_newline(void)
{
	cur_col = 0;
	cur_row = (cur_row + 1) % ROWS;
	/* the blank line marks where the newest text ends */
	seafb_row(cur_row, NULL, 0, 0);
	seafb_row((cur_row + 1) % ROWS, NULL, 0, 0);
}

static void seafb_write(struct console *con, const char *s, unsigned int n)
{
	while (n) {
		unsigned int len = 0;

		while (len < n && s[len] != '\n' && cur_col + len < COLS)
			len++;
		if (len)
			seafb_row(cur_row, s, cur_col, len);
		cur_col += len;
		s += len;
		n -= len;
		if (!n)
			break;
		if (*s == '\n') {
			s++;
			n--;
		}
		seafb_newline();
	}
}

static struct console seafb_console = {
	.name	= "seafb",
	.write	= seafb_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME,
	.index	= 0,
};

void __init seafb_early_bar(void)
{
	seafb_draw(SEAFB_STRIDE, SEAFB_BAR_Y + SEAFB_BAR_H, SEAFB_BAR_H / 2, NULL, 0, 0,
		   0xff00ff00);
	seafb_draw(SEAFB_STRIDE, SEAFB_BAR_Y + SEAFB_BAR_H + SEAFB_BAR_H / 2,
		   SEAFB_BAR_H / 2, NULL, 0, 0, 0xff00ff00);
}

void __init seafb_register(void)
{
	unsigned int y;

	for (y = TOP; y + LINE_H <= SEAFB_HEIGHT; y += LINE_H)
		seafb_draw(SEAFB_STRIDE, y, LINE_H, NULL, 0, 0, 0xff000000);
	console_loglevel = CONSOLE_LOGLEVEL_MOTORMOUTH;
	register_console(&seafb_console);
}

static int __init seafb_use_linear_map(void)
{
	console_lock();
	linear_map_ready = true;
	console_unlock();
	return 0;
}
early_initcall(seafb_use_linear_map);
