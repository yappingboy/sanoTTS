/* SPDX-License-Identifier: MIT
 * dma_probe.c -- minimal GBA audio-DMA bringup test (no TTS). v2
 *
 * Mirrors fixed-offset ASCII slots the libretro harness can parse:
 *   irq=   IRQ dispatcher entries
 *   csm=   bytes consumed via DMA block IRQs
 *   if=    raw REG_IF (unmask whether the DMA bit ever latches)
 *   dcnt=  live DMA3 transfer-count halfword
 *   dctl=  live DMA3 control halfword
 *   t0=    timer0 control halfword
 *   sch=   SOUNDCNT_H halfword
 */
#include "../../gba.h"

#define BLK 8192
static unsigned char buf[BLK] __attribute__((aligned(4)));
static const unsigned char silent[BLK] = {[0 ... BLK - 1] = 0x80};
static volatile unsigned consumed;
static volatile unsigned irqs;
static char dbgb[2048] __attribute__((section(".dbg")));

static char *hexu(char *p, unsigned v) {
	static const char d[] = "0123456789abcdef";
	int leading = 1;
	for (int sh = 28; sh >= 0; sh -= 4) {
		unsigned nib = (v >> sh) & 0xFu;
		if (leading && nib && sh) leading = 0;
		if (!leading || nib == 0u) { leading = 0; *p++ = d[nib]; }
	}
	*p = 0;
	return p;
}

static void slot(int n, const char *key, unsigned v) {
	char *p = dbgb + n * 24;
	while (*key) *p++ = *key++;
	*p++ = '=';
	p = hexu(p, v);
	*p++ = ' ';
	*p = 0;
}

static volatile unsigned ticks;

static volatile unsigned vec_hit;

__attribute__((section(".iwram"), used, externally_visible))
void irq_vec_probe(void) {
	vec_hit++;
	__asm__ volatile("bx lr");
}

__attribute__((section(".iwram")))
void irq_handler(unsigned if_eif) {
	unsigned if16 = if_eif & 0xFFFFu;
	irqs++;
	if (if16 & IRQ_DMA1) {
		consumed += BLK;
		if (consumed < BLK * 1000u) /* continuous mode set later */
			REG_DMA1SAD = (consumed & (1u << 13)) ? (unsigned)buf : (unsigned)silent;
	}
	if (if16 & IRQ_TIMER1) ticks++;
}

int main(void) {
	for (int i = 0; i < BLK; i++) buf[i] = (i & 0x20) ? 0xFF : 0x00; /* ~512Hz square */

	/* phase A: plain immediate 8-bit DMA to FIFO, no sound regs at all */
	REG_DMA1SAD = (unsigned)buf;
	REG_DMA1DAM = (unsigned)&REG_FIFO_A;
	REG_DMA1CNT = (unsigned)BLK | 0x00800000u /* dst fixed: INC here would walk the burst across FIFO B into the DMA regs */
	                              | 0x40000000u | 0x80000000u; /* immediate+IRQ+EN */

	/* phase B: timer1 free-run IRQ, proves timers + dispatcher */
	REG_TM1CNT_L = (short)(65536 - 16384);
	REG_TM1CNT_H = 0x00C0; /* enable + IRQ, presc 1 */

	/* PSG oracle: channel 1 square wave, no FIFO/DMA involved.
	 * If this produces energy the libretro audio path works. */
	*(vs16 *)0x04000060 = 0x0080; /* NR10 sweep off */
	*(vs16 *)0x04000062 = 0x003F; /* NR11 duty 50%, len 0 */
	*(vs16 *)0x04000064 = 0x00F3; /* NR12 env: attack 15 */
	*(vs16 *)0x04000066 = 0x0000; /* NR13 freq lo */
	*(vs16 *)0x04000068 = 0x0087; /* NR14 start, freq hi 7 (~4kHz) */
	REG_SOUNDBIAS = 0x0600;
	REG_SOUNDCNT_X = 0x0080; /* master enable before H: see sound.c */
	REG_SOUNDCNT_H = 0x0300; /* A->L+R, timer0 (mGBA-verified layout) */
	REG_TM0CNT_L = (short)(65536 - 32768);
	REG_TM0CNT_H = 0x0080;

	/* phase C: re-arm continuous special (FIFO-timer) streaming */
	REG_DMA1CNT = 0; /* stop phase A */
	REG_DMA1SAD = (unsigned)buf;
	REG_DMA1DAM = (unsigned)&REG_FIFO_A;
	REG_DMA1CNT = (unsigned)BLK | (0x02000000u | 0x30000000u | 0x08000000u
	                               | 0x40000000u | 0x80000000u);

	REG_DISPCNT = 0;
	REG_IE = IRQ_DMA1 | IRQ_TIMER1;
	REG_IME = 1;

	REG_DISPCNT = 0x0404; /* BG2 on, mode 0: IO read sanity check */
	for (;;) {
		for (volatile int i = 0; i < 100000; i++) { }
		REG_IE = IRQ_DMA1 | IRQ_TIMER1;   /* re-arm every iteration */
		REG_IME = 1;
		slot(0, "irq", irqs);
		slot(1, "csm", consumed);
		slot(2, "if", REG_IF);
		slot(3, "dcnt", REG_DMA1CNT);
		
		slot(5, "t0", REG_TM0CNT_H);
		slot(6, "sch", REG_SOUNDCNT_H);
		slot(7, "tick", ticks);
		slot(8, "sx", REG_SOUNDCNT_X);
		slot(9, "bias", REG_SOUNDBIAS);
		slot(15, "nr14", *(vs16 *)0x04000068);
		slot(16, "schh", REG_SOUNDCNT_H);
		slot(17, "tm1", REG_TM1CNT_H);
		{
			unsigned cpsr;
			__asm__ volatile("mrs %0, cpsr" : "=r"(cpsr));
			slot(10, "psr", cpsr);
		}
		slot(11, "ie", REG_IE);
		slot(12, "ime", REG_IME);
		slot(13, "dsc", REG_DISPCNT);
		slot(14, "vec", vec_hit);
	}
	return 0;
}
