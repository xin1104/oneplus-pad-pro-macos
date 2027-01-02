/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Stage 0 HD 3K graphical boot menu for OPD2404 (3000x2120 32bpp BGRX).
 * Uses the exact anti-aliased rounded corners, 96x96 OS icons, 40x40 utility
 * icons, and 67px/45px Chinese+English glyph atlas extracted from boot/ui_assets.h.
 * Runs directly on the ABL cont_splash framebuffer BEFORE UEFI starts.
 * Zero relocations, single .text section, general-purpose registers only.
 */
#ifndef BOOT_STAGE0_MENU_H
#define BOOT_STAGE0_MENU_H

#include "stage0_hd_assets.h"

#define S0_FB_W          3000u
#define S0_FB_H          2120u
#define S0_FB_MIN_BYTES  (3000ULL * 2120ULL * 4ULL)

/* Exact PadUiPicker.c dark minimalist 3K palette (0x00RRGGBB = BGRX little-endian) */
#define S0_COL_BG        0x000A0C10u
#define S0_COL_IDLE      0x00141821u
#define S0_COL_SEL       0x001E2536u
#define S0_COL_BDR_IDLE  0x00283040u
#define S0_COL_BDR_SEL   0x00E8EEF7u
#define S0_COL_ICON_BG   0x001B212Eu
#define S0_COL_FG        0x00F3F6FBu
#define S0_COL_MUTED     0x008F99ABu
#define S0_COL_AMBER     0x00F5B971u
#define S0_COL_ACCENT    0x004A8FF7u
#define S0_COL_BAR_BG    0x001E2430u

#define S0_COL_MACOS     S0_COL_ACCENT
#define S0_COL_ANDROID   0x0034C759u
#define S0_COL_FASTBOOT  S0_COL_AMBER
#define S0_COL_RECOVERY  0x00A78BFAu
#define S0_COL_POWEROFF  0x00F87171u

#define S0_MENU_COUNT    5u
#define S0_MENU_TIMEOUT  15u

/* Top bar */
#define S0_TOP_H         148u

/* Two large side-by-side OS cards: centered inside 3000x2120 */
#define S0_OS_CARD_W     660u
#define S0_OS_CARD_H     580u
#define S0_OS_CARD_GAP   80u
#define S0_OS_CARD_Y     500u
#define S0_OS_CARD0_X    ((S0_FB_W - (S0_OS_CARD_W * 2u + S0_OS_CARD_GAP)) / 2u) /* 800 */
#define S0_OS_CARD1_X    (S0_OS_CARD0_X + S0_OS_CARD_W + S0_OS_CARD_GAP)        /* 1540 */
#define S0_OS_WELL_PX    210u

/* Three sleek utility pill cards centered below */
#define S0_UTIL_W        420u
#define S0_UTIL_H        108u
#define S0_UTIL_GAP      40u
#define S0_UTIL_Y        1200u
#define S0_UTIL_X0       ((S0_FB_W - (S0_UTIL_W * 3u + S0_UTIL_GAP * 2u)) / 2u) /* 830 */

/* Bottom countdown bar & status lines */
#define S0_BAR_X         900u
#define S0_BAR_W         1200u
#define S0_BAR_H         8u
#define S0_BAR_Y         1720u
#define S0_STATUS_Y      1620u
#define S0_HINT_Y        1780u

#define S0_PSCI_SYSTEM_OFF    0x84000008ULL
#define S0_PSCI_SYSTEM_RESET  0x84000009ULL

/* PMK8550 SDAM2 reboot-reason@48 (bits <1 7>, verified against Linux qcom,pon + PadBootBridge.c) */
#define S0_SDAM_REBOOT_REASON    0x48u
#define S0_REBOOT_MODE_RECOVERY  (0x01u << 1) /* 0x02 */
#define S0_REBOOT_MODE_BOOTLDR   (0x02u << 1) /* 0x04 */

enum s0_menu_choice {
	S0_CHOICE_MACOS    = 0u,
	S0_CHOICE_ANDROID  = 1u,
	S0_CHOICE_FASTBOOT = 2u,
	S0_CHOICE_RECOVERY = 3u,
	S0_CHOICE_POWEROFF = 4u
};

/* Embed UTF-8 strings inside .text so there is zero .rodata / R_AARCH64 relocation. */
__asm__(
	".section .text,\"ax\",%progbits\n"
	"	.balign 4\n"
	"s0_str_title:     .asciz \"OnePlus Pad Pro\"\n"
	"s0_str_sub:       .asciz \"\\xe5\\x90\\xaf\\xe5\\x8a\\xa8\\xe8\\x8f\\x9c\\xe5\\x8d\\x95\"\n" /* 启动菜单 */
	"s0_str_macos:     .asciz \"macOS\"\n"
	"s0_str_android:   .asciz \"Android\"\n"
	"s0_str_fastboot:  .asciz \"Fastboot\"\n"
	"s0_str_recovery:  .asciz \"\\xe6\\x81\\xa2\\xe5\\xa4\\x8d\\xe6\\xa8\\xa1\\xe5\\xbc\\x8f\"\n" /* 恢复模式 */
	"s0_str_poweroff:  .asciz \"\\xe5\\x85\\xb3\\xe6\\x9c\\xba\"\n" /* 关机 */
	"s0_str_cd_suf:    .asciz \"\\xe7\\xa7\\x92\\xe5\\x90\\x8e\\xe8\\x87\\xaa\\xe5\\x8a\\xa8\\xe5\\x90\\xaf\\xe5\\x8a\\xa8 \\xc2\\xb7 macOS\"\n" /* 秒后自动启动 · macOS */
	"s0_str_paused:    .asciz \"\\xe5\\xb7\\xb2\\xe6\\x9a\\x82\\xe5\\x81\\x9c \\xc2\\xb7 \\xe7\\x94\\xb5\\xe6\\xba\\x90\\xe9\\x94\\xae\\xe7\\xa1\\xae\\xe8\\xae\\xa4\"\n" /* 已暂停 · 电源键确认 */
	"s0_str_hint:      .asciz \"\\xe9\\x9f\\xb3\\xe9\\x87\\x8f\\xe9\\x94\\xae\\xe5\\x88\\x87\\xe6\\x8d\\xa2 \\xc2\\xb7 \\xe7\\x94\\xb5\\xe6\\xba\\x90\\xe9\\x94\\xae\\xe7\\xa1\\xae\\xe8\\xae\\xa4\"\n" /* 音量键切换 · 电源键确认 */
	"s0_str_go_mac:    .asciz \"\\xe6\\xad\\xa3\\xe5\\x9c\\xa8\\xe5\\x90\\xaf\\xe5\\x8a\\xa8 macOS...\"\n" /* 正在启动 macOS... */
	"s0_str_go_and:    .asciz \"\\xe6\\xad\\xa3\\xe5\\x9c\\xa8\\xe5\\x90\\xaf\\xe5\\x8a\\xa8 Android...\"\n" /* 正在启动 Android... */
	"s0_str_go_fb:     .asciz \"\\xe6\\xad\\xa3\\xe5\\x9c\\xa8\\xe9\\x87\\x8d\\xe5\\x90\\xaf\\xe8\\x87\\xb3 Fastboot...\"\n" /* 正在重启至 Fastboot... */
	"s0_str_go_rec:    .asciz \"\\xe6\\xad\\xa3\\xe5\\x9c\\xa8\\xe9\\x87\\x8d\\xe5\\x90\\xaf\\xe8\\x87\\xb3 Recovery...\"\n" /* 正在重启至 Recovery... */
	"s0_str_go_off:    .asciz \"\\xe6\\xad\\xa3\\xe5\\x9c\\xa8\\xe5\\x85\\xb3\\xe6\\x9c\\xba...\"\n" /* 正在关机... */
	"s0_str_err_sdam:  .asciz \"\\xe5\\x86\\x99\\xe5\\x85\\xa5\\xe5\\xa4\\xb1\\xe8\\xb4\\xa5 \\xc2\\xb7 \\xe8\\xaf\\xb7\\xe9\\x87\\x8d\\xe8\\xaf\\x95\"\n" /* 写入失败 · 请重试 */
	"s0_str_err_psci:  .asciz \"\\xe9\\x87\\x8d\\xe5\\x90\\xaf\\xe5\\xa4\\xb1\\xe8\\xb4\\xa5\"\n" /* 重启失败 */
	"	.balign 4\n"
	".previous\n");

#define S0_SYM(label) ({ \
	const char *_p; \
	__asm__("adr %0, " #label : "=r"(_p)); \
	_p; \
})

static void s0_psci_call(stage0_u64 fn)
{
	register stage0_u64 x0 __asm__("x0") = fn;
	register stage0_u64 x1 __asm__("x1") = 0ULL;
	register stage0_u64 x2 __asm__("x2") = 0ULL;
	register stage0_u64 x3 __asm__("x3") = 0ULL;

	__asm__ volatile("smc #0"
		: "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
		:
		: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		  "x12", "x13", "x14", "x15", "x16", "x17", "memory");
}

static stage0_u32 s0_blend2(stage0_u32 fg, stage0_u32 bg, unsigned alpha)
{
	unsigned fr, fgg, fb, br, bgg, bb, ia;
	if (alpha == 0u)
		return bg;
	if (alpha >= 3u)
		return fg;
	ia = 3u - alpha;
	fr = (fg >> 16) & 0xFFu;
	fgg = (fg >> 8) & 0xFFu;
	fb = fg & 0xFFu;
	br = (bg >> 16) & 0xFFu;
	bgg = (bg >> 8) & 0xFFu;
	bb = bg & 0xFFu;
	return (((fr * alpha + br * ia + 1u) / 3u) << 16) |
	       (((fgg * alpha + bgg * ia + 1u) / 3u) << 8) |
	       ((fb * alpha + bb * ia + 1u) / 3u);
}

static stage0_u32 s0_utf8_next(const char **cursor)
{
	const stage0_u8 *s = (const stage0_u8 *)(*cursor);
	stage0_u32 cp;
	if (!s || !s[0])
		return 0u;
	if ((s[0] & 0x80u) == 0u) {
		*cursor += 1;
		return s[0];
	}
	if ((s[0] & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
		cp = ((stage0_u32)(s[0] & 0x1Fu) << 6) | (stage0_u32)(s[1] & 0x3Fu);
		*cursor += 2;
		return cp;
	}
	if ((s[0] & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
		cp = ((stage0_u32)(s[0] & 0x0Fu) << 12) |
		     ((stage0_u32)(s[1] & 0x3Fu) << 6) |
		     (stage0_u32)(s[2] & 0x3Fu);
		*cursor += 3;
		return cp;
	}
	*cursor += 1;
	return '?';
}

static void s0_fb_flush_rect(stage0_u64 fb_base, stage0_u32 x, stage0_u32 y, stage0_u32 w, stage0_u32 h)
{
	stage0_u32 row;
	if (y >= S0_FB_H || x >= S0_FB_W)
		return;
	if (y + h > S0_FB_H)
		h = S0_FB_H - y;
	if (x + w > S0_FB_W)
		w = S0_FB_W - x;
	for (row = y; row < y + h; ++row) {
		stage0_u64 addr = fb_base + ((stage0_u64)row * S0_FB_W + x) * 4ULL;
		cache_clean_inval(addr, (stage0_u64)w * 4ULL);
	}
}

static void s0_fb_fill(stage0_u64 fb_base, stage0_u32 x, stage0_u32 y, stage0_u32 w, stage0_u32 h, stage0_u32 col)
{
	volatile stage0_u32 *fb = (volatile stage0_u32 *)fb_base;
	stage0_u64 col64 = ((stage0_u64)col << 32) | (stage0_u64)col;
	stage0_u32 row, i;

	if (x >= S0_FB_W || y >= S0_FB_H || !w || !h)
		return;
	if (x + w > S0_FB_W)
		w = S0_FB_W - x;
	if (y + h > S0_FB_H)
		h = S0_FB_H - y;
	for (row = y; row < y + h; ++row) {
		volatile stage0_u32 *p = fb + (stage0_u64)row * S0_FB_W + x;
		i = 0u;
		if (((stage0_u64)p & 7ULL) && i < w)
			p[i++] = col;
		while (i + 2u <= w) {
			*(volatile stage0_u64 *)(p + i) = col64;
			i += 2u;
		}
		if (i < w)
			p[i] = col;
	}
}

static void s0_fb_clear_screen(stage0_u64 fb_base, stage0_u32 col)
{
	volatile stage0_u64 *p = (volatile stage0_u64 *)fb_base;
	stage0_u64 col64 = ((stage0_u64)col << 32) | (stage0_u64)col;
	stage0_u64 count = ((stage0_u64)S0_FB_W * S0_FB_H) >> 1;
	stage0_u64 i;

	for (i = 0ULL; i < count; ++i)
		p[i] = col64;
	cache_clean_inval(fb_base, (stage0_u64)S0_FB_W * S0_FB_H * 4ULL);
}

/* Exact PadUiPicker.c 20px anti-aliased rounded rectangle */
static void s0_draw_rounded(stage0_u64 fb_base, stage0_u32 x, stage0_u32 y,
	stage0_u32 w, stage0_u32 h, stage0_u32 fill, stage0_u32 border,
	stage0_u32 bg, int with_border)
{
	const stage0_u8 *corner = (const stage0_u8 *)S0_SYM(s0_hd_corner);
	volatile stage0_u32 *fb = (volatile stage0_u32 *)fb_base;
	const stage0_u32 r = S0_UI_CORNER_R;
	stage0_u32 quad, dy, dx;

	if (w < 2u * r + 4u || h < 2u * r + 4u) {
		s0_fb_fill(fb_base, x, y, w, h, fill);
		return;
	}
	s0_fb_fill(fb_base, x + r, y, w - 2u * r, h, with_border ? border : fill);
	s0_fb_fill(fb_base, x, y + r, w, h - 2u * r, with_border ? border : fill);
	if (with_border) {
		s0_fb_fill(fb_base, x + r, y + 2u, w - 2u * r, h - 4u, fill);
		s0_fb_fill(fb_base, x + 2u, y + r, w - 4u, h - 2u * r, fill);
	}
	for (quad = 0u; quad < 4u; ++quad) {
		stage0_u32 cx = (quad & 1u) ? (x + w - r) : x;
		stage0_u32 cy = (quad & 2u) ? (y + h - r) : y;
		for (dy = 0u; dy < r; ++dy) {
			stage0_u32 my = (quad & 2u) ? (r - 1u - dy) : dy;
			volatile stage0_u32 *row = fb + (stage0_u64)(cy + dy) * S0_FB_W + cx;
			for (dx = 0u; dx < r; ++dx) {
				stage0_u32 mx = (quad & 1u) ? (r - 1u - dx) : dx;
				unsigned a = corner[my * r + mx];
				int edge = with_border && a > 0u &&
					(mx < 2u || my < 2u ||
					 corner[(my - 2u) * r + mx] == 0u ||
					 corner[my * r + (mx - 2u)] == 0u);
				row[dx] = s0_blend2(edge ? border : fill, bg, a);
			}
		}
	}
}

/* Exact PadUiPicker.c 2-bit RLE decoder directly to framebuffer */
static void s0_blit_rle(stage0_u64 fb_base, stage0_u32 x, stage0_u32 y,
	stage0_u32 w, stage0_u32 h, const stage0_u8 *rle,
	stage0_u32 fg, stage0_u32 bg)
{
	volatile stage0_u32 *fb = (volatile stage0_u32 *)fb_base;
	stage0_u32 total = w * h;
	stage0_u32 idx = 0u;
	stage0_u32 px = 0u, py = 0u;

	if (!total || x + w > S0_FB_W || y + h > S0_FB_H)
		return;
	while (idx < total) {
		stage0_u8 byte = *rle++;
		stage0_u32 run = (stage0_u32)(byte >> 2) + 1u;
		stage0_u32 pix = s0_blend2(fg, bg, (unsigned)(byte & 3u));
		while (run-- > 0u && idx < total) {
			fb[(stage0_u64)(y + py) * S0_FB_W + (x + px)] = pix;
			++idx;
			++px;
			if (px >= w) {
				px = 0u;
				++py;
			}
		}
	}
}

static const struct s0_glyph *s0_find_glyph(stage0_u32 cp, int is_title)
{
	const struct s0_glyph *tbl = (const struct s0_glyph *)(is_title
		? S0_SYM(s0_hd_title_glyphs)
		: S0_SYM(s0_hd_body_glyphs));
	unsigned count = is_title ? S0_UI_TITLE_COUNT : S0_UI_BODY_COUNT;
	unsigned i;
	for (i = 0u; i < count; ++i) {
		if (tbl[i].cp == cp)
			return &tbl[i];
	}
	return 0;
}

static stage0_u32 s0_text_width(const char *s, int is_title)
{
	const char *c = s;
	stage0_u32 w = 0u;
	while (c && *c) {
		stage0_u32 cp = s0_utf8_next(&c);
		const struct s0_glyph *g = s0_find_glyph(cp, is_title);
		w += g ? (stage0_u32)g->adv : (is_title ? 20u : 12u);
	}
	return w;
}

static void s0_draw_text(stage0_u64 fb_base, stage0_u32 x, stage0_u32 y,
	const char *s, int is_title, stage0_u32 fg, stage0_u32 bg)
{
	const stage0_u8 *rle_base = (const stage0_u8 *)(is_title
		? S0_SYM(s0_hd_title_rle)
		: S0_SYM(s0_hd_body_rle));
	const char *c = s;
	stage0_u32 cx = x;

	while (c && *c) {
		stage0_u32 cp = s0_utf8_next(&c);
		const struct s0_glyph *g = s0_find_glyph(cp, is_title);
		if (!g) {
			cx += is_title ? 20u : 12u;
			continue;
		}
		if (g->w > 0u && g->h > 0u) {
			int gx = (int)cx + (int)g->dx;
			int gy = (int)y + (int)g->dy;
			if (gx >= 0 && gy >= 0) {
				s0_blit_rle(fb_base, (stage0_u32)gx, (stage0_u32)gy,
					g->w, g->h, rle_base + g->off, fg, bg);
			}
		}
		cx += g->adv;
	}
}

/* Fast selection-only highlight: updates only the 4px border + 20x20 corners
 * (<2% of card pixels) instead of repainting the 660x580 interior over uncached
 * VRAM, eliminating the top-to-bottom wipe animation completely. */
static void s0_update_slot_border(stage0_u64 fb_base, unsigned idx, int selected)
{
	const stage0_u8 *corner = (const stage0_u8 *)S0_SYM(s0_hd_corner);
	volatile stage0_u32 *fb = (volatile stage0_u32 *)fb_base;
	const stage0_u32 r = S0_UI_CORNER_R;
	stage0_u32 x, y, w, h, bdr, fill, quad, dy, dx;

	if (idx == S0_CHOICE_MACOS || idx == S0_CHOICE_ANDROID) {
		x = (idx == S0_CHOICE_MACOS) ? S0_OS_CARD0_X : S0_OS_CARD1_X;
		y = S0_OS_CARD_Y;
		w = S0_OS_CARD_W;
		h = S0_OS_CARD_H;
	} else {
		unsigned u = idx - 2u;
		x = S0_UTIL_X0 + u * (S0_UTIL_W + S0_UTIL_GAP);
		y = S0_UTIL_Y;
		w = S0_UTIL_W;
		h = S0_UTIL_H;
	}
	fill = S0_COL_IDLE;
	bdr = selected ? S0_COL_BDR_SEL : S0_COL_BDR_IDLE;

	/* Top, bottom, left, right 4px strips (outer 2px = border, inner 2px = border when selected else card fill) */
	s0_fb_fill(fb_base, x + r, y, w - 2u * r, 2u, bdr);
	s0_fb_fill(fb_base, x + r, y + 2u, w - 2u * r, 2u, selected ? S0_COL_ACCENT : fill);
	s0_fb_fill(fb_base, x + r, y + h - 2u, w - 2u * r, 2u, bdr);
	s0_fb_fill(fb_base, x + r, y + h - 4u, w - 2u * r, 2u, selected ? S0_COL_ACCENT : fill);
	s0_fb_fill(fb_base, x, y + r, 2u, h - 2u * r, bdr);
	s0_fb_fill(fb_base, x + 2u, y + r, 2u, h - 2u * r, selected ? S0_COL_ACCENT : fill);
	s0_fb_fill(fb_base, x + w - 2u, y + r, 2u, h - 2u * r, bdr);
	s0_fb_fill(fb_base, x + w - 4u, y + r, 2u, h - 2u * r, selected ? S0_COL_ACCENT : fill);

	for (quad = 0u; quad < 4u; ++quad) {
		stage0_u32 cx = (quad & 1u) ? (x + w - r) : x;
		stage0_u32 cy = (quad & 2u) ? (y + h - r) : y;
		for (dy = 0u; dy < r; ++dy) {
			stage0_u32 my = (quad & 2u) ? (r - 1u - dy) : dy;
			volatile stage0_u32 *row = fb + (stage0_u64)(cy + dy) * S0_FB_W + cx;
			for (dx = 0u; dx < r; ++dx) {
				stage0_u32 mx = (quad & 1u) ? (r - 1u - dx) : dx;
				unsigned a = corner[my * r + mx];
				int edge = a > 0u &&
					(mx < 2u || my < 2u ||
					 corner[(my - 2u) * r + mx] == 0u ||
					 corner[my * r + (mx - 2u)] == 0u);
				int inner = selected && !edge && a > 0u &&
					(mx < 4u || my < 4u ||
					 corner[(my - 4u) * r + mx] == 0u ||
					 corner[my * r + (mx - 4u)] == 0u);
				row[dx] = s0_blend2(edge ? bdr : (inner ? S0_COL_ACCENT : fill), S0_COL_BG, a);
			}
		}
		s0_fb_flush_rect(fb_base, cx, cy, r, r);
	}
	s0_fb_flush_rect(fb_base, x + r, y, w - 2u * r, 4u);
	s0_fb_flush_rect(fb_base, x + r, y + h - 4u, w - 2u * r, 4u);
	s0_fb_flush_rect(fb_base, x, y + r, 4u, h - 2u * r);
	s0_fb_flush_rect(fb_base, x + w - 4u, y + r, 4u, h - 2u * r);
}

static void s0_draw_slot(stage0_u64 fb_base, unsigned idx, int selected)
{
	stage0_u32 fill = S0_COL_IDLE;
	stage0_u32 bdr = selected ? S0_COL_BDR_SEL : S0_COL_BDR_IDLE;
	stage0_u32 fg = S0_COL_FG;

	if (idx == S0_CHOICE_MACOS || idx == S0_CHOICE_ANDROID) {
		stage0_u32 x = (idx == S0_CHOICE_MACOS) ? S0_OS_CARD0_X : S0_OS_CARD1_X;
		stage0_u32 y = S0_OS_CARD_Y;
		stage0_u32 well_x = x + (S0_OS_CARD_W - S0_OS_WELL_PX) / 2u;
		stage0_u32 well_y = y + 120u;
		const stage0_u8 *os_rle = (const stage0_u8 *)S0_SYM(s0_hd_os_rle);
		stage0_u32 icon_off = (idx == S0_CHOICE_MACOS) ? S0_OS_ICON_MACOS_OFF : S0_OS_ICON_ANDROID_OFF;
		const char *label = (idx == S0_CHOICE_MACOS) ? S0_SYM(s0_str_macos) : S0_SYM(s0_str_android);
		stage0_u32 tw = s0_text_width(label, 1);

		s0_draw_rounded(fb_base, x, y, S0_OS_CARD_W, S0_OS_CARD_H, fill, bdr, S0_COL_BG, 1);
		s0_draw_rounded(fb_base, well_x, well_y, S0_OS_WELL_PX, S0_OS_WELL_PX,
			S0_COL_ICON_BG, S0_COL_ICON_BG, fill, 0);
		s0_blit_rle(fb_base,
			well_x + (S0_OS_WELL_PX - S0_UI_OS_ICON_PX) / 2u,
			well_y + (S0_OS_WELL_PX - S0_UI_OS_ICON_PX) / 2u,
			S0_UI_OS_ICON_PX, S0_UI_OS_ICON_PX,
			os_rle + icon_off,
			S0_COL_FG,
			S0_COL_ICON_BG);
		s0_draw_text(fb_base,
			x + ((tw < S0_OS_CARD_W) ? (S0_OS_CARD_W - tw) / 2u : 16u),
			well_y + S0_OS_WELL_PX + 54u,
			label, 1, fg, fill);
		if (selected)
			s0_update_slot_border(fb_base, idx, 1);
		else
			s0_fb_flush_rect(fb_base, x, y, S0_OS_CARD_W, S0_OS_CARD_H);
	} else {
		unsigned u = idx - 2u;
		stage0_u32 x = S0_UTIL_X0 + u * (S0_UTIL_W + S0_UTIL_GAP);
		stage0_u32 y = S0_UTIL_Y;
		const stage0_u8 *util_rle = (const stage0_u8 *)S0_SYM(s0_hd_util_rle);
		stage0_u32 icon_off = (u == 0u) ? S0_UTIL_FASTBOOT_OFF
			: (u == 1u) ? S0_UTIL_RECOVERY_OFF : S0_UTIL_POWER_OFF;
		const char *label = (u == 0u) ? S0_SYM(s0_str_fastboot)
			: (u == 1u) ? S0_SYM(s0_str_recovery) : S0_SYM(s0_str_poweroff);
		stage0_u32 tw = s0_text_width(label, 0);
		stage0_u32 total_w = S0_UI_UTIL_ICON_PX + 18u + tw;
		stage0_u32 sx = x + ((total_w < S0_UTIL_W) ? (S0_UTIL_W - total_w) / 2u : 16u);
		stage0_u32 ty = y + (S0_UTIL_H - S0_UI_BODY_H) / 2u;

		s0_draw_rounded(fb_base, x, y, S0_UTIL_W, S0_UTIL_H, fill, bdr, S0_COL_BG, 1);
		s0_blit_rle(fb_base, sx, y + (S0_UTIL_H - S0_UI_UTIL_ICON_PX) / 2u,
			S0_UI_UTIL_ICON_PX, S0_UI_UTIL_ICON_PX,
			util_rle + icon_off, fg, fill);
		s0_draw_text(fb_base, sx + S0_UI_UTIL_ICON_PX + 18u, ty, label, 0, fg, fill);
		if (selected)
			s0_update_slot_border(fb_base, idx, 1);
		else
			s0_fb_flush_rect(fb_base, x, y, S0_UTIL_W, S0_UTIL_H);
	}
}

static void s0_draw_status(stage0_u64 fb_base, const char *msg, stage0_u32 col)
{
	stage0_u32 tw = s0_text_width(msg, 0);
	stage0_u32 tx = (tw < S0_FB_W) ? (S0_FB_W - tw) / 2u : 20u;
	s0_fb_fill(fb_base, 300u, S0_STATUS_Y - 12u, S0_FB_W - 600u, S0_UI_BODY_H + 28u, S0_COL_BG);
	s0_draw_text(fb_base, tx, S0_STATUS_Y, msg, 0, col, S0_COL_BG);
	s0_fb_flush_rect(fb_base, 300u, S0_STATUS_Y - 12u, S0_FB_W - 600u, S0_UI_BODY_H + 28u);
}

static void s0_draw_countdown(stage0_u64 fb_base, unsigned sec_left, int active)
{
	char line[96];
	unsigned n = 0u, i;
	const char *suf;
	stage0_u32 fill_w;

	if (!active) {
		s0_fb_fill(fb_base, S0_BAR_X, S0_BAR_Y, S0_BAR_W, S0_BAR_H, S0_COL_BG);
		s0_fb_flush_rect(fb_base, S0_BAR_X, S0_BAR_Y, S0_BAR_W, S0_BAR_H);
		s0_draw_status(fb_base, S0_SYM(s0_str_paused), S0_COL_FG);
		return;
	}
	fill_w = (S0_BAR_W * sec_left) / S0_MENU_TIMEOUT;
	s0_fb_fill(fb_base, S0_BAR_X, S0_BAR_Y, S0_BAR_W, S0_BAR_H, S0_COL_BAR_BG);
	if (fill_w > 0u)
		s0_fb_fill(fb_base, S0_BAR_X, S0_BAR_Y, fill_w, S0_BAR_H, S0_COL_ACCENT);
	s0_fb_flush_rect(fb_base, S0_BAR_X, S0_BAR_Y, S0_BAR_W, S0_BAR_H);

	if (sec_left >= 10u) {
		line[n++] = (char)('0' + (sec_left / 10u));
		line[n++] = (char)('0' + (sec_left % 10u));
	} else {
		line[n++] = (char)('0' + sec_left);
	}
	suf = S0_SYM(s0_str_cd_suf);
	for (i = 0u; suf[i] && n + 1u < sizeof(line); ++i)
		line[n++] = suf[i];
	line[n] = '\0';
	s0_draw_status(fb_base, line, S0_COL_FG);
}

static void s0_menu_draw_all(stage0_u64 fb_base, unsigned sel, unsigned sec_left, int countdown)
{
	const char *sub = S0_SYM(s0_str_sub);
	const char *hint = S0_SYM(s0_str_hint);
	stage0_u32 sub_w = s0_text_width(sub, 0);
	stage0_u32 hint_w = s0_text_width(hint, 0);
	unsigned i;

	s0_fb_clear_screen(fb_base, S0_COL_BG);
	/* Top header bar matching PadUiPicker.c */
	s0_draw_text(fb_base, 88u, (S0_TOP_H - S0_UI_TITLE_H) / 2u,
		S0_SYM(s0_str_title), 1, S0_COL_FG, S0_COL_BG);
	s0_draw_text(fb_base,
		(sub_w + 88u < S0_FB_W) ? (S0_FB_W - sub_w - 88u) : 88u,
		(S0_TOP_H - S0_UI_BODY_H) / 2u,
		sub, 0, S0_COL_MUTED, S0_COL_BG);
	s0_fb_fill(fb_base, 0u, S0_TOP_H, S0_FB_W, 2u, S0_COL_BDR_IDLE);
	s0_fb_flush_rect(fb_base, 0u, 0u, S0_FB_W, S0_TOP_H + 4u);

	for (i = 0u; i < S0_MENU_COUNT; ++i)
		s0_draw_slot(fb_base, i, i == sel);

	s0_draw_countdown(fb_base, sec_left, countdown);
	s0_draw_text(fb_base,
		(hint_w < S0_FB_W) ? (S0_FB_W - hint_w) / 2u : 20u,
		S0_HINT_Y, hint, 0, S0_COL_MUTED, S0_COL_BG);
	s0_fb_flush_rect(fb_base, 300u, S0_HINT_Y - 8u, S0_FB_W - 600u, S0_UI_BODY_H + 20u);
}

#endif /* BOOT_STAGE0_MENU_H */
