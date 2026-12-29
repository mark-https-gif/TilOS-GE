// SPDX-License-Identifier: GPL-2.0
/*
 * TilOS Gaming Edition - синий экран при kernel panic с QR-кодом.
 *
 * Рисует BSOD прямо в фреймбуфер (registered_fb[0], efifb/simplefb),
 * минуя fbcon: синий фон, заголовок TilOS, текст паники и QR-код на
 * страницу решения проблем (tilos_panic_assets.h, генерируется
 * tools/make_kernel_assets.py).
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/types.h>

#include "tilos_panic_assets.h"

extern struct fb_info *registered_fb[FB_MAX];

void tilos_panic_repaint(void);

static char __iomem *tilos_fb;
static u32 tilos_w, tilos_h, tilos_stride;
static const char *tilos_msg;

/* Цвета в формате 0x00RRGGBB (little-endian framebuffer B,G,R,X) */
#define TILOS_C_BLUE   0x00103A8C
#define TILOS_C_BLUE2  0x000C2E70
#define TILOS_C_WHITE  0x00FFFFFF
#define TILOS_C_GREEN  0x00A8FF50
#define TILOS_C_GRAY   0x00C8D4E8

static inline void tilos_px(int x, int y, u32 color)
{
	if (x < 0 || y < 0 || (u32)x >= tilos_w || (u32)y >= tilos_h)
		return;
	writel(color, tilos_fb + (u32)y * tilos_stride + (u32)x * 4);
}

static void tilos_fill_rect(int x, int y, int w, int h, u32 color)
{
	int i, j;

	for (j = 0; j < h; j++)
		for (i = 0; i < w; i++)
			tilos_px(x + i, y + j, color);
}

static void tilos_char(int x, int y, char ch, u32 color, int scale)
{
	const unsigned char *g;
	int gx, gy;

	if ((unsigned char)ch < 32 || (unsigned char)ch > 127)
		ch = '?';
	g = tilos_font8x16[(unsigned char)ch - 32];
	for (gy = 0; gy < TILOS_FONT_H; gy++) {
		unsigned char row = g[gy];
		for (gx = 0; gx < TILOS_FONT_W; gx++) {
			if (row & (1 << (7 - gx)))
				tilos_fill_rect(x + gx * scale, y + gy * scale,
						scale, scale, color);
		}
	}
}

static void tilos_text(int x, int y, const char *s, u32 color, int scale)
{
	while (*s) {
		tilos_char(x, y, *s, color, scale);
		x += (TILOS_FONT_W + 1) * scale;
		s++;
	}
}

static void tilos_text_n(int x, int y, const char *s, int n, u32 color, int scale)
{
	int i;

	for (i = 0; i < n && s[i]; i++) {
		tilos_char(x, y, s[i], color, scale);
		x += (TILOS_FONT_W + 1) * scale;
	}
}

static void tilos_draw_qr(int x0, int y0, int cell)
{
	int r, c, pad = 3 * cell;

	tilos_fill_rect(x0 - pad, y0 - pad,
			TILOS_QR_SIZE * cell + 2 * pad,
			TILOS_QR_SIZE * cell + 2 * pad, TILOS_C_WHITE);
	for (r = 0; r < TILOS_QR_SIZE; r++)
		for (c = 0; c < TILOS_QR_SIZE; c++)
			if (tilos_qr[r][c])
				tilos_fill_rect(x0 + c * cell, y0 + r * cell,
						cell, cell, 0x00000000);
}

static int tilos_panic_notify(struct notifier_block *nb, unsigned long event,
			      void *ptr)
{
	const char *msg = (const char *)ptr;
	int scale, qr_cell, qr_size, qx, qy, ty;

	if (!tilos_fb)
		return NOTIFY_DONE;

	tilos_msg = msg;
	tilos_fill_rect(0, 0, (int)tilos_w, (int)tilos_h, TILOS_C_BLUE);
	tilos_fill_rect(0, (int)tilos_h - 96, (int)tilos_w, 96, TILOS_C_BLUE2);

	scale = tilos_w >= 1280 ? 4 : 2;
	tilos_text(64, 56, "TilOS Gaming Edition", TILOS_C_WHITE, scale);

	ty = 56 + (TILOS_FONT_H + 6) * scale + 24;
	scale = tilos_w >= 1280 ? 5 : 3;
	tilos_text(64, ty, ":(  KERNEL PANIC", TILOS_C_WHITE, scale);

	ty += (TILOS_FONT_H + 8) * scale + 20;
	scale = tilos_w >= 1280 ? 2 : 1;

	tilos_text(64, ty, "TilOS has run into a problem and needs to restart.", TILOS_C_GRAY, scale);
	ty += (TILOS_FONT_H + 4) * scale + 10;
	tilos_text(64, ty, "Kernel panic - not syncing:", TILOS_C_GRAY, scale);
	ty += (TILOS_FONT_H + 4) * scale + 4;
	if (msg)
		tilos_text_n(64, ty, msg, 96, TILOS_C_WHITE, scale);

	qr_cell = tilos_w >= 1280 ? 10 : 5;
	qr_size = TILOS_QR_SIZE * qr_cell;
	qx = (int)tilos_w - qr_size - 64;
	qy = 150;
	if (qx > 64)
		tilos_draw_qr(qx, qy, qr_cell);

	ty = qy + qr_size + 24;
	if (qx > 64) {
		int tx = (int)tilos_w - 30 * 9 * scale - 16;
		if (tx < 16)
			tx = 16;
		tilos_text(tx, ty, "Scan QR for kernel panic help:", TILOS_C_WHITE, scale);
		ty += (TILOS_FONT_H + 4) * scale;
		tx = (int)tilos_w - (int)strlen(TILOS_PANIC_URL) * 9 * scale - 16;
		if (tx < 16)
			tx = 16;
		tilos_text(tx, ty, TILOS_PANIC_URL, TILOS_C_GREEN, scale);
	}

	tilos_text(64, (int)tilos_h - 56,
		   "STOP CODE: TILOS_KERNEL_PANIC", TILOS_C_WHITE, scale);
	return NOTIFY_DONE;
}

static struct notifier_block tilos_panic_nb = {
	.notifier_call = tilos_panic_notify,
	.priority = 0,
};

/* Перерисовать синий экран после финального console_flush_on_panic()
 * (иначе fbcon печатает поверх BSOD "---[ end Kernel panic ... ]---"). */
void tilos_panic_repaint(void)
{
	if (tilos_fb)
		tilos_panic_notify(&tilos_panic_nb, 0, (void *)tilos_msg);
}

static int __init tilos_panic_init(void)
{
	int i;

	for (i = 0; i < FB_MAX; i++) {
		struct fb_info *fb = registered_fb[i];
		if (!fb || !fb->screen_base)
			continue;
		if (fb->var.bits_per_pixel != 32)
			continue;
		if (!fb->var.xres || !fb->var.yres || !fb->fix.line_length)
			continue;
		tilos_fb = (char __iomem *)fb->screen_base;
		tilos_w = fb->var.xres;
		tilos_h = fb->var.yres;
		tilos_stride = fb->fix.line_length;
		break;
	}
	if (!tilos_fb) {
		pr_info("tilos_panic: no 32bpp framebuffer, blue screen disabled\n");
		return 0;
	}
	atomic_notifier_chain_register(&panic_notifier_list, &tilos_panic_nb);
	pr_info("tilos_panic: blue screen armed (%ux%u)\n", tilos_w, tilos_h);
	return 0;
}
late_initcall(tilos_panic_init);
