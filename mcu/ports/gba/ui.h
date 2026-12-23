/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * ui.h -- 32x20 character text UI (mode 0, 8x8 cells, 2bpp).
 * White and red glyph tile sets; the tile index encodes the color, so map
 * entries never touch the palette fields.
 */
#ifndef UI_H
#define UI_H

#define UI_COLS 30
#define UI_ROWS 20

#define UI_WHITE 0
#define UI_RED 1

void ui_init(void);
void ui_cls(void);
void ui_text(int x, int y, int color, const char *s);
void ui_num(int x, int y, int color, unsigned v);
/* fixed-point one-decimal display, e.g. 423 -> "4.2" */
void ui_fix1(int x, int y, int color, unsigned hundredths);

#endif /* UI_H */
