/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ampixa
 *
 * gba.h -- the only Game Boy Advance hardware registers this port touches.
 * Deliberately minimal: no libgba dependency, one header, every name here
 * is a Memory-Mapped I/O register from the official hardware map.
 */
#ifndef GBA_H
#define GBA_H

#include <stdint.h>

typedef volatile uint16_t vs16;
typedef volatile uint32_t vs32;

/* ---- LCDC / display ---------------------------------------------------- */
#define REG_DISPCNT (*(vs16 *)0x04000000)
#define REG_DISPSTAT (*(vs16 *)0x04000004)
#define REG_VCOUNT (*(vs16 *)0x04000006)
#define MODE_0 0x0000
#define BG0_ON 0x0100
/* REG_BG0CNT: char base, color depth and screen base are BITFIELDS OF THE
 * SAME 16-BIT REGISTER -- there is no separate "screenbase register" at
 * 0x0A (that's BG1CNT). Build the whole word in one write. */
#define REG_BG0CNT (*(vs16 *)0x04000008)
#define BG_CHARBASE(b) (((b) & 3) << 2)   /* tile blocks at VRAM + b*16K */
#define BG_2BPP       0x0800              /* default is 4bpp */
#define BG_SCREENBASE(s) (((s) & 0xF) << 8) /* map at VRAM + s*2K */
#define BG_MAP_2BPP BG_2BPP               /* deprecated alias */
#define BG_MAP_32x32 0x0000
#define PALETTE_RAM ((vs16 *)0x5000000)
#define TILE_RAM ((vs16 *)0x6000000)
#define SCREEN_BASE(n) ((vs16 *)0x6000000 + ((n) * 0x400)) /* 32x32 map */

/* ---- interrupts / keys -------------------------------------------------- */
#define REG_IME (*(vs16 *)0x04000208)
#define REG_IE (*(vs16 *)0x04000200)
#define REG_IF (*(vs16 *)0x04000202)
#define REG_WAITCNT (*(vs16 *)0x04000204)
/* IF/IE bit map, GBATEK order, verified against hleBios.S behavior:
 * 0 vblank, 1 stat, 2 vcount, 3 timer0, 4 timer1, 5 timer2, 6 timer3,
 * 7 serial, 8-11 DMA0-3, 12 key, 13 gamepak. (Timer bits are NOT 0x4/0x8:
 * that misread starved the whole interrupt system for an hour.) */
#define IRQ_VBLANK 0x0001
#define IRQ_STAT 0x0002
#define IRQ_VCOUNT 0x0004
#define IRQ_TIMER0 0x0008
#define IRQ_TIMER1 0x0010
#define IRQ_TIMER2 0x0020
#define IRQ_TIMER3 0x0040
#define IRQ_DMA1 0x0200
#define IRQ_DMA3 0x0800

#define REG_KEYINPUT (*(vs16 *)0x04000130) /* active-low */
#define KEY_A 0x0001
#define KEY_B 0x0002
#define KEY_SELECT 0x0004
#define KEY_START 0x0008
#define KEY_RIGHT 0x0010
#define KEY_LEFT 0x0020
#define KEY_UP 0x0040
#define KEY_DOWN 0x0080
#define KEY_R 0x0100
#define KEY_L 0x0200
#define KEY_ANY 0x03FF

/* ---- timers ------------------------------------------------------------- */
#define REG_TM0CNT_L (*(vs16 *)0x04000100)
#define REG_TM0CNT_H (*(vs16 *)0x04000102)
#define REG_TM1CNT_L (*(vs16 *)0x04000104)
#define REG_TM1CNT_H (*(vs16 *)0x04000106)
#define REG_TM2CNT_L (*(vs16 *)0x04000108)
#define REG_TM2CNT_H (*(vs16 *)0x0400010A)
#define TM_ENABLE 0x0080
#define TM_IRQ 0x0040
#define TM_PRESC_1 0x0000    /* 16.777216 MHz */
#define TM_PRESC_64 0x0001
#define TM_PRESC_256 0x0002
#define TM_PRESC_1024 0x0003

/* ---- DMA -------------------------------------------------------------
 * Hardware DMA slots are 12 bytes (SAD, DAM, CNT); slot N base is
 * 0x040000B0 + 0x0C*N, so DMA3 lives at D4/D8/DC. CNT is one 32-bit view:
 * low halfword = transfer count, high halfword = control. A struct with
 * 4-byte halves and 16-byte stride lands CNT_H in the next slot's SAD --
 * this exact bug ate a whole audio bringup afternoon. Use raw addresses. */
/* Sound DMA lives on DMA1: SAD 0x040000BC / DAM 0x0C0 / CNT 0x0C4 (GBATEK
 * "DMA1C", mGBA io.h REG_DMA1SAD). The 0x0B0 block is DMA0 -- mGBA logs
 * "Discarding invalid DMA0 scheduling" for FIFO requests there. */
#define REG_DMA1SAD (*(vs32 *)0x040000BC)
#define REG_DMA1DAM (*(vs32 *)0x040000C0)
#define REG_DMA1CNT (*(vs32 *)0x040000C4)
#define REG_DMA3SAD (*(vs32 *)0x040000D4)
#define REG_DMA3DAM (*(vs32 *)0x040000D8)
#define REG_DMA3CNT (*(vs32 *)0x040000DC)
#define DMA_ENABLE 0x80000000u
#define DMA_IRQ 0x40000000u
/* CNT_H field map, confirmed against libgba's gba_dma.h:
 * 21-22 dst ctrl (00=inc), 23-24 src ctrl (00=inc), 25 repeat,
 * 26-27 size (00=16-bit, 01=32-bit, 10=8-bit), 28-29 start,
 * 30 IRQ enable, 31 enable. */
/* GBATEK DMAxCNT: bit 26 = 0:16-bit, 1:32-bit. There is no 8-bit bit --
 * in FIFO mode (start=3, dest in 0x0400..A0..A7) the transfer unit is
 * HARDWARE-FORCED to 8-bit, so the correct encoding is bit26 = 0. */
#define DMA_8BIT 0u
#define DMA_32BIT 0x04000000u
#define DMA_REPEAT 0x02000000u
/* "special" start: for a destination in the sound FIFO range this means
 * the FIFO's selected timer (timer0 with SOUNDCNT_A timer-select = 0) */
#define DMA_START_SPECIAL 0x30000000u

/* ---- sound ----------------------------------------------------------------
 * GBATEK IO map: 0400:00A0-00A3 Sound A FIFO (write-only), 0400:00A4-00A7
 * Sound B FIFO. Byte write pushes ONE sample; word push TWO (low byte
 * first). The DAC pops one sample per selected-timer overflow (timer0 when
 * SOUNDCNT_H bit14 = 0). DMA detects "FIFO DMA" by the DESTINATION being
 * in 0x040000A0..0x040000A7 -- anything else silently degrades to a normal
 * (timer-gated) DMA. 0x04000008, where this driver's first draft pointed,
 * is BG0CNT, which made for excellent background garbage and no audio. */
/* SOUNDCNT_H, empirically verified against the mGBA core (audio struct
 * peeked live: GBAAudioWriteSOUNDCNT_HI reads right=bit8, left=bit9,
 * timer=bit10, reset=bit11, 50%-A=bit2; tonc agrees, my GBATEK recollection
 * did not). There is NO FIFO-enable bit: routing A to L/R is what enables
 * the FIFO pump (mGBA timer.c: chALeft || chARight gates the DMA pull).
 * Bit 0-1: master volume (0=100%). Bit 2: A 50% attenuator.
 * Bit 8: A->right, 9: A->left, 10: A timer (0=timer0), 11: reset A FIFO.
 * 12-15 mirror for B. */
#define REG_SOUNDCNT_L (*(vs16 *)0x04000080)
#define REG_SOUNDCNT_H (*(vs16 *)0x04000082)
#define REG_SOUNDCNT_X (*(vs16 *)0x04000084)
#define REG_SOUNDBIAS (*(vs16 *)0x04000088)
#define REG_FIFO_A (*(vs32 *)0x040000A0)
#define SND_DMA_A_TIMER0 0x0000
#define SND_DMA_A_100 0x0000 /* bit 2 = 0 -> 100% */
#define SND_DMA_A_50 0x0004
#define SND_DMA_A_RIGHT 0x0100
#define SND_DMA_A_LEFT 0x0200
#define SND_DMA_A_BOTH 0x0300
#define SND_DMA_A_TIMER1 0x0400
#define SND_FIFO_A_RESET 0x0800
#define SND_FIFO_A_ENABLE 0x0000 /* no separate enable exists; A routing */
#define SND_ENABLE 0x0080 /* SOUNDCNT_X master */

/* ---- shared debug mirror --------------------------------------------------
 * A small ASCII scratch region the headless test harness scrapes from EWRAM
 * with an mGBA Lua script: lets CI verify synthesis results without a screen
 * or audio pipeline. Lives at a fixed address; never contains secrets. */
#define DBG_BASE ((vs16 *)0x0203F800) /* last 2 KB of EWRAM, linker-reserved */

#endif /* GBA_H */
