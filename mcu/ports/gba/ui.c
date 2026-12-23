/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * ui.c -- mode 0 text. Tiles: 0..94 white glyphs (ASCII 32..126),
 * 95..189 red glyphs. One tile per 8x8 cell, 2bpp value 1 = color slot 1
 * of each palette (white / red); value 0 = slot 0 (black).
 */
#include "gba.h"
#include "ui.h"

extern const unsigned char font8x8[95][8]; /* data/font_data.c (public domain) */

static vs16 *const map = (vs16 *)0x06004000; /* screen base 4 */

void ui_init(void) {
	/* palette: slot0 black; slot1 per-palette text color */
	PALETTE_RAM[0] = 0x0000;  /* pal0 slot0 */
	PALETTE_RAM[1] = 0xFFFF;  /* pal0 slot1: white  */
	PALETTE_RAM[4] = 0x0000;  /* pal1 slot0 */
	PALETTE_RAM[5] = 0x01FF;  /* pal1 slot1: red    */

	/* build glyph tiles: 2bpp row = {plane0 mask, plane1 = 0} */
	vs16 *t = (vs16 *)0x6000000;
	for (int c = 0; c < 95; c++) {
		for (int half = 0; half < 2; half++) { /* 0 white, 1 red */
			int tile = half * 95 + c;
			for (int row = 0; row < 8; row++) {
				unsigned char bits = font8x8[c][row];
				t[tile * 16 + row * 2] = bits;     /* plane 0 */
				t[tile * 16 + row * 2 + 1] = 0;    /* plane 1 */
			}
		}
	}

	BGCNT_CHARBASE(0) = 0;  /* tiles at 0x06000000 */
	BGCNT_SCREENBASE(0) = 4;
	BGCNT_CHARBASE(0) |= BG_MAP_2BPP;
	REG_DISPCNT = MODE_0 | BG0_ON;
	ui_cls();
}

void ui_cls(void) {
	for (int i = 0; i < 32 * 32; i++)
		map[i] = 32; /* the space glyph, white set */
}

void ui_text(int x, int y, int color, const char *s) {
	while (*s && x < UI_COLS) {
		unsigned char c = (unsigned char)*s++;
		if (c < 32 || c > 126) c = '?';
		int tile = (color == UI_RED ? 95 : 0) + (c - 32);
		if (x >= 0 && y >= 0 && y < UI_ROWS)
			map[y * 32 + x] = tile;
		x++;
	}
}

void ui_num(int x, int y, int color, unsigned v) {
	char buf[12];
	int i = 0;
	char tmp[12];
	int t = 0;
	if (v == 0) tmp[t++] = '0';
	while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
	while (t) buf[i++] = tmp[--t];
	buf[i] = 0;
	ui_text(x, y, color, buf);
}

void ui_fix1(int x, int y, int color, unsigned hundredths) {
	char buf[16];
	int i = 0;
	unsigned ip = hundredths / 100, dp = (hundredths / 10) % 10;
	char tmp[12];
	int t = 0;
	if (ip == 0) tmp[t++] = '0';
	while (ip) { tmp[t++] = (char)('0' + ip % 10); ip /= 10; }
	while (t) buf[i++] = tmp[--t];
	buf[i++] = '.';
	buf[i++] = (char)('0' + dp);
	buf[i] = 0;
	ui_text(x, y, color, buf);
}
