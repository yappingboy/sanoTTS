/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * main.c -- sanoTTS GBA demo: the E12-nano golden contract, on a Game Boy.
 *
 * Protocol (mirrors mcu/test/nano_golden_main.c exactly):
 *   - phoneme IDs, frozen float durations (dur_override) and the per-row
 *     sha256(row_id) noise seed come from the versioned fixture, embedded
 *     as ROM arrays;
 *   - the runtime renders float PCM through the callback; we convert it into
 *     the sound engine AND accumulate correlation sums against the float
 *     reference waveform from the same fixture (read XIP from the cartridge);
 *   - the repo's porting contract is correlation >= 0.98 vs the golden audio
 *     -- the ROM computes it and shows PASS/FAIL on screen. SELECT runs
 *     production mode (the int8 duration student, no override): playable,
 *     not gate-scored.
 *
 * Debug mirror: status lines are mirrored as ASCII into the linker-reserved
 * EWRAM page at 0x0203F000; the headless mGBA Lua harness waits for the
 * SNTDONE marker and scrapes results without a screen or audio capture.
 */
#include "gba.h"
#include "sound.h"
#include "ui.h"
#include "snt_nano.h"

#include <math.h>
#include <string.h>

#include "romdata.h"
#include "quick.h"

extern void snt_port_timer1_irq(void);
extern void snt_port_clock_start(void);

typedef struct {
	const int32_t *ids, *durs;
	const float *ref;
	unsigned tokens, frames, samples;
	unsigned long long seed;
} row_t;

/* ids/durations/reference-audio counts and seeds from
 * test/fixtures/en_us_e12nano/rows.txt -- keep in lockstep with the fixture */
static const row_t rows[8] = {
	{ (const int32_t *)snt_rom_r0_ids, (const int32_t *)snt_rom_r0_durs, (const float *)snt_rom_r0_audio,  73, 415, 105984, 2236265385529901705ULL },
	{ (const int32_t *)snt_rom_r1_ids, (const int32_t *)snt_rom_r1_durs, (const float *)snt_rom_r1_audio,  71, 427, 109056, 3701943533470052915ULL },
	{ (const int32_t *)snt_rom_r2_ids, (const int32_t *)snt_rom_r2_durs, (const float *)snt_rom_r2_audio,  80, 480, 122624, 1119747897820563745ULL },
	{ (const int32_t *)snt_rom_r3_ids, (const int32_t *)snt_rom_r3_durs, (const float *)snt_rom_r3_audio,  85, 573, 146432, 13979674133059659223ULL },
	{ (const int32_t *)snt_rom_r4_ids, (const int32_t *)snt_rom_r4_durs, (const float *)snt_rom_r4_audio,  90, 583, 148992, 11009205998741855493ULL },
	{ (const int32_t *)snt_rom_r5_ids, (const int32_t *)snt_rom_r5_durs, (const float *)snt_rom_r5_audio,  99, 614, 156928, 16250164440165621818ULL },
	{ (const int32_t *)snt_rom_r6_ids, (const int32_t *)snt_rom_r6_durs, (const float *)snt_rom_r6_audio, 107, 629, 160768, 14351038112024617452ULL },
	{ (const int32_t *)snt_rom_r7_ids, (const int32_t *)snt_rom_r7_durs, (const float *)snt_rom_r7_audio,  92, 609, 155648, 6093641443730306605ULL },
};

#define ARENA_BYTES (170 * 1024) /* host-measured peak 171,008 B + margin;
	                              * EWRAM is full to ~448 bytes of slack */
static unsigned char arena[ARENA_BYTES]
	__attribute__((section(".ewram"), aligned(32)));

static char dbgb[2048] __attribute__((section(".dbg")));
static int dbg_off;

static void dbg_reset(void) { dbg_off = 0; memset(dbgb, 0, 2048); }

static void dbg_line(const char *s) {
	while (*s && dbg_off < 2000) dbgb[dbg_off++] = *s++;
	dbgb[dbg_off++] = '\n';
	dbgb[dbg_off] = 0;
}

/* tiny formatters (no libc printf on purpose) */
static char *fmt_u(char *p, unsigned v) {
	char t[12];
	int n = 0;
	if (!v) t[n++] = '0';
	while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
	while (n) *p++ = t[--n];
	*p = 0;
	return p;
}

static char *fmt_hex(char *p, unsigned v) {
	static const char H[] = "0123456789abcdef";
	for (int i = 7; i >= 0; i--) *p++ = H[(v >> (4 * i)) & 0xF];
	*p = 0;
	return p;
}

static char *fmt_f3(char *p, double v) { /* 3 decimals, non-negative */
	unsigned h = (unsigned)(v * 1000.0 + 0.5);
	p = fmt_u(p, h / 1000);
	*p++ = '.';
	unsigned f = h % 1000;
	*p++ = (char)('0' + f / 100); f %= 100;
	*p++ = (char)('0' + f / 10);
	*p++ = (char)('0' + f % 10);
	*p = 0;
	return p;
}

/* Live HUD hook: ROM-side progress painter. pcm_cb is IWRAM-resident and
 * ROM is outside BL range from there, so every call goes through a
 * function pointer (BX: no range limit) -- same trick as the IRQ stubs. */
static unsigned ui_total_s; /* expected 24k samples, 0 = unknown (prod)  */
static void (*live_hook)(unsigned);

static void ui_progress(unsigned done) {
	ui_text(0, 2, UI_WHITE, "render ");
	ui_fix1(7, 2, UI_WHITE, done / 240u); /* hundredths of audio second */
	ui_text(13, 2, UI_WHITE, "of");
	if (ui_total_s) {
		ui_fix1(16, 2, UI_WHITE, ui_total_s / 240u);
		unsigned pct = (unsigned)((unsigned long long)done * 100ull /
		                          ui_total_s);
		if (pct > 100u) pct = 100u;
		ui_num(21, 2, UI_WHITE, pct);
		ui_text(25, 2, UI_WHITE, "%");
		char bar[32];
		char *p = bar;
		*p++ = '[';
		unsigned fill = (unsigned)((unsigned long long)done * 28ull / ui_total_s);
		if (fill > 28u) fill = 28u;
		for (unsigned i = 0; i < 28u; i++) *p++ = (i < fill) ? '#' : '.';
		*p++ = ']';
		*p = 0;
		ui_text(0, 12, UI_WHITE, bar);
	} else {
		ui_text(16, 2, UI_WHITE, "???");
	}
}

static void ui_play_progress(unsigned done, unsigned total) {
	ui_text(0, 2, UI_WHITE, "play ");
	ui_fix1(5, 2, UI_WHITE, done / 80u); /* samples are 8 kHz now */
	ui_text(11, 2, UI_WHITE, "of");
	if (total) ui_fix1(14, 2, UI_WHITE, total / 80u);
	unsigned pct = total
		? (unsigned)((unsigned long long)done * 100ull / total) : 0u;
	if (pct > 100u) pct = 100u;
	char ln[8];
	char *p = ln;
	p = fmt_u(p, pct);
	*p++ = '%';
	*p = 0;
	ui_text(20, 2, UI_WHITE, ln);
}

/* ---- correlation accumulation (double: 100k-sample sums need mantissa) */
static const float *corr_ref;
static double s_xx, s_xy, s_yy;
static unsigned s_n;

/* IWRAM-resident: it directly calls the IWRAM resampler, and BL does not
 * reach 0x03000000 from ROM. The runtime calls us through a function
 * pointer (BX register: no range limit), so the entry side is safe. */
__attribute__((section(".iwram")))
static int pcm_cb(const float *pcm, int n, void *user) {
	(void)user;
	if (corr_ref) {
		for (int i = 0; i < n; i++) {
			double x = pcm[i], y = corr_ref[s_n + i];
			s_xx += x * x; s_xy += x * y; s_yy += y * y;
		}
		s_n += (unsigned)n;
	}
#ifdef SNT_GBA_AUTOTEST
	/* live progress slot for the CI harness (fixed offset, overwrite) */
	{
		char b[48];
		char *q = b;
		*q++ = 'l'; *q++ = 'i'; *q++ = 'v'; *q++ = 'e'; *q++ = ' ';
		q = fmt_u(q, s_n);
		*q++ = ' ';
		q = fmt_u(q, snd_consumed());
		*q = 0;
		memcpy(dbgb + 1500, b, (size_t)(q - b) + 1);
	}
#endif
	snd_render_write(pcm, n);
	{
		/* repaint every 0.2 s of audio; on run restart s_n < last_hud
		 * wraps unsigned arithmetic huge -> first repaint is immediate,
		 * so no explicit reset is needed */
		static unsigned last_hud;
		if (live_hook && s_n - last_hud >= 4800u) {
			last_hud = s_n;
			live_hook(s_n);
		}
	}
	return 0;
}

/* ---- CRT0 IRQ dispatcher: low 16 bits of the IF/EIF latch -------------
 * MUST be IWRAM-resident: the dispatcher branch in crt0 is a plain BL,
 * and ROM (0x08000000) is outside BL range from the vector area at
 * 0x03000000 -- the linker truncates the relocation otherwise. */
__attribute__((section(".iwram")))
void irq_handler(unsigned if_eif) {
	unsigned if16 = if_eif & 0xFFFFu;
	if (if16 & IRQ_DMA1) snd_dma_irq();
	if (if16 & IRQ_TIMER1) snt_port_timer1_irq();
}

/* ---- input ------------------------------------------------------------ */
static unsigned key_now(void) { return (unsigned)REG_KEYINPUT ^ 0x3FFu; }

extern void ui_palette_refresh(void);

static void vblank(void) {
	while (REG_VCOUNT >= 160) { }
	while (REG_VCOUNT < 160) { }
	ui_palette_refresh(); /* re-present palette after the frame latch */
}

static void draw_menu(int sel) {
	ui_cls();
	ui_text(0, 0, UI_WHITE, "sanoTTS - E12-nano - GBA");
	ui_text(0, 2, UI_WHITE, "Phrase (L/R):");
	for (int i = 0; i < 8; i++) {
		char ln[24];
		char *p = ln;
		*p++ = i == sel ? '>' : ' ';
		*p++ = (char)('0' + i);
		*p++ = ' ';
		p = fmt_u(p, rows[i].tokens);
		*p++ = 't';
		*p++ = ' ';
		unsigned sec10 = rows[i].samples * 10u / 24000u;
		p = fmt_u(p, sec10 / 10u);
		*p++ = '.';
		*p++ = (char)('0' + sec10 % 10u);
		*p = 0;
		ui_text(1, 3 + i, i == sel ? UI_WHITE : UI_RED, ln);
	}
	ui_text(0, 13, UI_WHITE, "START=golden gate");
	ui_text(0, 14, UI_WHITE, "SELECT=production");
	ui_text(0, 15, UI_RED, "R=baked audio (instant)");
	ui_text(0, 17, UI_RED, "neural TTS on ARM7TDMI");
}

/* Baked utterance: golden row 0 rendered offline into ROM. Playback is
 * bit-identical to a golden render of the same row, and takes ONE
 * second of device time -- the audio chain judgeable on handhelds that
 * would otherwise sit through 13+ minutes of synthesis first. */
static void run_quick(void) {
	dbg_reset();
	ui_cls();
	ui_text(0, 0, UI_WHITE, "QUICK PLAY (BAKED)");
	ui_text(0, 2, UI_WHITE, "play ");
	{
		unsigned n = snd_load_nibbles(quick_nibbles, QUICK_NIB_BYTES);
		char ln[32];
		char *p = ln;
		*p++ = 'n'; *p++ = '=';
		p = fmt_u(p, n);
		*p = 0;
		ui_text(0, 1, UI_WHITE, ln);
		if (n) {
			extern void (*snd_play_hook)(unsigned, unsigned);
			snd_play_hook = ui_play_progress;
			snd_play_all();
			snd_play_hook = 0;
		}
		p = ln;
		*p++ = 'q'; *p++ = 'd'; *p++ = 'o'; *p++ = 'n'; *p++ = 'e'; *p++ = '=';
		p = fmt_u(p, snd_consumed());
		*p = 0;
		dbg_line(ln); /* QUICKDONE scraped by the harness */
		dbg_line("QUICKDONE");
	}
	ui_text(0, 18, UI_RED, "START again");
	while (!(key_now() & (KEY_START | KEY_SELECT))) { vblank(); }
	while (key_now() & (KEY_START | KEY_SELECT)) { vblank(); }
}

static void run_row(int sel, int golden) {
	const row_t r = rows[sel];
	dbg_reset();
	ui_cls();
	ui_text(0, 0, UI_WHITE, golden ? "GOLDEN GATE RUN" : "PRODUCTION RUN");
	char ln[32];
	char *p = ln;
	*p++ = 'r';
	p = fmt_u(p, (unsigned)sel);
	*p = 0;
	ui_text(0, 1, UI_WHITE, ln);

	corr_ref = golden ? r.ref : 0;
	s_xx = s_xy = s_yy = 0.0;
	s_n = 0;
	snd_render_reset();
	ui_total_s = golden ? r.samples : 0;
	live_hook = ui_progress;
	ui_progress(0);

	snt_nano_config cfg;
	cfg.front_blob = snt_rom_front;
	cfg.dec_blob = snt_rom_dec;
	cfg.arena = arena;
	cfg.arena_size = ARENA_BYTES;
	cfg.dur_override = golden ? r.durs : 0;
	cfg.noise_seed = r.seed;

	snt_nano_stats st;
	int rc = snt_nano_synthesize(&cfg, r.ids, (int)r.tokens, pcm_cb, 0, &st);

	if (rc != 0) {
		ui_text(0, 3, UI_RED, "SYNTH ERROR");
		ui_num(13, 3, UI_RED, (unsigned)(-rc));
		p = ln;
		*p++ = 'e';
		*p++ = 'r';
		*p++ = 'r';
		*p++ = '=';
		p = fmt_u(p, (unsigned)rc);
		*p = 0;
		dbg_line(ln);
		dbg_line("SNTDONE");
		return;
	}

	if (snd_overflow()) {
		ui_text(0, 3, UI_RED, "ROW TOO LONG");
		dbg_line("err=overflow");
		dbg_line("SNTDONE");
		return;
	}
	/* play-phase HUD: sound.c calls the hook after each staged half */
	{
		extern void (*snd_play_hook)(unsigned, unsigned);
		live_hook = 0;
		ui_text(0, 12, UI_WHITE,
		        "                              "); /* clear bar */
		snd_play_hook = ui_play_progress;
		snd_play_all();
		snd_play_hook = 0;
	}
	ui_text(0, 2, UI_WHITE, "          ");
	{
		extern unsigned snd_dbg_chunks(void);
		extern unsigned snd_dbg_content(unsigned *, unsigned *);
		unsigned sram0, nibs;
		unsigned ws = snd_dbg_content(&sram0, &nibs);
		char dl[48];
		char *q = dl;
		*q++ = 'd'; *q++ = 'm'; *q++ = 'a'; *q++ = '=';
		q = fmt_u(q, snd_dbg_chunks());
		*q++ = '/';
		q = fmt_u(q, snd_consumed());
		*q++ = '/';
		q = fmt_hex(q, ws);
		*q++ = '/';
		q = fmt_hex(q, sram0);
		*q++ = '/';
		q = fmt_u(q, nibs);
		*q = 0;
		dbg_line(dl);
	}

	double corr = 0.0;
	int pass = 0;
	if (golden && s_n == r.samples) {
		corr = s_xy / sqrt(s_xx * s_yy);
		pass = corr >= 0.98;
	}
	/* RTF = compute seconds / audio seconds, in hundredths */
	unsigned rtf100 = st.samples
		? (unsigned)((double)st.elapsed_us * 2400.0 / (double)st.samples / 100.0)
		: 0;
	unsigned secs100 = (unsigned)(st.elapsed_us / 10000ULL);

	ui_text(0, 3, UI_WHITE, "frames");
	ui_num(10, 3, UI_WHITE, (unsigned)st.frames);
	ui_text(0, 4, UI_WHITE, "samples");
	ui_num(10, 4, UI_WHITE, (unsigned)st.samples);
	ui_text(0, 5, UI_WHITE, "render");
	ui_fix1(10, 5, UI_WHITE, secs100);
	ui_text(0, 6, UI_WHITE, "x RT");
	ui_fix1(10, 6, UI_WHITE, rtf100);
	ui_text(0, 7, UI_WHITE, "arena");
	ui_num(10, 7, UI_WHITE, (unsigned)st.arena_peak);
	if (golden) {
		ui_text(0, 9, UI_WHITE, "correlation");
		ui_fix1(12, 9, pass ? UI_WHITE : UI_RED, (unsigned)(corr * 1000.0 + 0.5));
		ui_text(0, 10, pass ? UI_WHITE : UI_RED, pass ? "GATE PASS (>=0.98)" : "GATE FAIL");
	}
	ui_text(0, 18, UI_RED, "START again");

	p = ln;
	*p++ = 'c';
	*p++ = '=';
	p = fmt_f3(p, corr);
	dbg_line(ln);
	p = ln;
	*p++ = 'r';
	*p++ = 't';
	*p++ = 'f';
	*p++ = '=';
	p = fmt_u(p, rtf100);
	dbg_line(ln);
	p = ln;
	*p++ = 'd';
	*p++ = 'u';
	*p++ = 'r';
	*p++ = '=';
	p = fmt_u(p, secs100);
	dbg_line(ln);
	p = ln;
	*p++ = 's';
	*p++ = 'n';
	*p++ = 'd';
	*p++ = '=';
	p = fmt_u(p, snd_consumed());
	dbg_line(ln);
	dbg_line("SNTDONE");
}

int main(void) {
	ui_init();
	snd_init();
	snt_port_clock_start();
	REG_IE = IRQ_TIMER1 | IRQ_DMA1;
	REG_IME = 1;
#ifdef SNT_GBA_PROBE
	{ extern void snd_probe_run(void); snd_probe_run(); }
#endif

#ifdef SNT_GBA_AUTOTEST
	/* CI build: no input needed; headless harness scrapes the debug mirror */
	run_row(0, 1);
	for (;;) { vblank(); }
#endif

	int sel = 0;
	for (;;) {
		draw_menu(sel);
		int go = -1;
		while (go < 0) {
			unsigned k = key_now();
			if (k & KEY_LEFT)  {
				sel = (sel + 7) & 7;
				while (key_now()) { vblank(); } /* edge, not level: no repeats */
				break;
			}
			if (k & KEY_RIGHT) {
				sel = (sel + 1) & 7;
				while (key_now()) { vblank(); }
				break;
			}
			if (k & KEY_START)  go = 1;
			else if (k & KEY_SELECT) go = 0;
			else if (k & KEY_R) {
				run_quick();
				while (key_now()) { vblank(); }
				go = -2; /* back to menu redraw, no row run */
				break;
			}
			else vblank();
		}
		if (go == 1) run_row(sel, 1);
		else if (go == 0) run_row(sel, 0);
		while (key_now() & (KEY_START | KEY_SELECT)) { vblank(); }
	}
}
