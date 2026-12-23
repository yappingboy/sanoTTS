/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * ui.c -- mode 0 text, 4bpp tiles. Tiles: 0..94 white glyphs
 * (ASCII 32..126), 95..189 red glyphs. Color value 1 = palette slot 1
 * (white), 2 = slot 2 (red); 0 = black.
 */
#include "gba.h"
#include "ui.h"

extern const unsigned char font8x8[128][8]; /* data/font_data.c (public domain) */

static vs16 *const map = (vs16 *)0x06004000; /* screen base 8 */

void ui_palette_refresh(void) {
	PALETTE_RAM[0] = 0x0000;
	PALETTE_RAM[1] = 0xFFFF;
	PALETTE_RAM[2] = 0x001F;
}

void ui_init(void) {
	/* palette (4bpp BG0 uses ONLY palette 0): slot0 black, slot1 white,
	 * slot2 red. GBA 555 layout: R=bits0-4, so red = 0x001F (0x01FF is yellow). */
	PALETTE_RAM[0] = 0x0000;
	PALETTE_RAM[1] = 0xFFFF;
	PALETTE_RAM[2] = 0x001F;

	/* Glyph tiles as the mGBA software renderer consumes them: one u32 per
	 * pixel row, 8 nibble-packed pixels (pixel k = nibble k, 4bpp addressing
	 * tile<<5 / row<<2), pixel 0 = leftmost. Colors: 1 = palette entry 1,
	 * 2 = entry 2. Tile stride 32 B (upper 16 B unused).
	 * Font rows: bit0 = leftmost pixel. */
	vs16 *t = (vs16 *)0x6000000;
	for (int c = 0; c < 128; c++) {
		for (int half = 0; half < 2; half++) { /* 0 white, 1 red */
			unsigned color = half + 1;
			unsigned* tw = (unsigned*)&t[(half * 128 + c) * 16];
			for (int row = 0; row < 8; row++) {
				unsigned char bits = font8x8[c][row];
				unsigned word = 0;
				for (int k = 0; k < 8; k++)
					if (bits & (1u << k)) word |= color << (4 * k);
				tw[row] = word;
			}
		}
	}

	/* One word, all fields: char block 0, 4bpp (bit 6 clear), map block 8.
	 * BGCNT_* aliases were separate 16-bit writes into one bitfield
	 * register, which read tile data as map entries -- see gba.h. */
	REG_BG0CNT = BG_CHARBASE(0) | BG_SCREENBASE(8) | BG_2BPP; /* map = VRAM + 8*0x800 */
	REG_DISPCNT = MODE_0 | BG0_ON;
	ui_cls();
}

void ui_cls(void) {
	for (int i = 0; i < 32 * 32; i++)
		map[i] = 0; /* tile index 0 == ASCII 32 (space), NOT literal 32: that is '@' */
}

void ui_text(int x, int y, int color, const char *s) {
	while (*s && x < UI_COLS) {
		unsigned char c = (unsigned char)*s++;
		if (c < 32 || c > 126) c = '?';
		int tile = (color == UI_RED ? 128 : 0) + c;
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
