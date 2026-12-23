# sanoTTS — Game Boy Advance port

Nuclear option: a neural text-to-speech model running on an ARM7TDMI at
240 MHz inside a 2001 handheld, emitting speech through the GBA's PWM
channels. No FPU, no SIMD, 32 KB of fast RAM, and a CPU that considers
multiplication a personal favor. It fits because E12-nano fits: ~294k
int8 parameters, streamed front-end, and weights read directly from the
cartridge (XIP) so RAM is left for activations.

## What's here

```
crt0.S            startup: mode stacks, .data/.iwram copies, EWRAM bss
                  clear, HLE-BIOS handler registration, IRQ dispatcher
gba.ld            memory map + section routing (IWRAM hot code, EWRAM
                  arena/statics, .dbg telemetry page)
gba.h             MMIO, DMA/IRQ bit maps (GBATEK-verified), key bits
snt_port_gba.c    port API: timing, arena, ROM-XIP weights, flash stubs
sound.c/h         32768 Hz audio: timer0 -> DMA3 FIFO A, ping-pong blocks,
                  Q16 24000->32768 resampler
ui.c/h            240x160 text-mode UI (8x8 bitmap font)
main.c            demo + autotest (golden protocol, on-device correlation)
tools/bin2c.py    fixture -> C arrays (weights, ids, durs, golden audio)
tools/gbafix.py   ROM header, Nintendo logo checksum, complement checksum
test/retro_test.c headless CI: drives the mGBA *libretro core* directly
test/test_run.sh  verdict grading (correlation gate, audio energy)
```

## Building

Requires `gcc-arm-none-eabi` (armv4t / arm7tdmi), `binutils`, python3.

```sh
make -f Makefile.gba                     # interactive demo ROM
make -f Makefile.gba CFLAGS_EXTRA=-DSNT_GBA_AUTOTEST   # CI autotest ROM
make -f Makefile.gba probe               # minimal DMA/IRQ bringup probe
```

Output: `build/sano_tts.gba` (8 MB with all 8 fixture rows + goldens).

Data regeneration (from repo root fixtures `mcu/test/fixtures/en_us_e12nano`):

```sh
python3 tools/bin2c.py            # rewrites data/*.c
```

## Running the autotest (headless)

Two runners, same verdict protocol scraped from the ROM's `.dbg` text
windows (0x0203F800 in EWRAM). The ROM prints its protocol there:

```
c=0.992 rtf=NNN dur=SS.s snd=BYTES SNTDONE     (err=<code> on failure)
```

1. **`test/mcore_dump.c` (preferred)** -- links `libmgba` directly through
   the public mCore API: boots the ROM (HLE BIOS), runs frames, drains the
   core's blip buffers for an audio-energy gate, and reads `.dbg` straight
   from `gba->memory.wram`. Build it against a source build of mGBA:

   ```sh
   git clone --depth 1 -b 0.10.5 https://github.com/mgba-emu/mgba.git
   cmake -B mgba-src/build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
         -DBUILD_QT=OFF -DBUILD_SDL=OFF -DBUILD_LIBRETRO=OFF \
         -DBUILD_PYGBA=OFF -DUSE_FFMPEG=OFF -DUSE_PYTHON=OFF \
         -DUSE_SQLITE3=OFF -DUSE_EPOXY=OFF mgba-src
   cmake --build mgba-src/build -j --target mgba
   make -f Makefile.gba mcore MCORE_SRC=$PWD/mgba-src
   MCORE=test/mcore_dump test/test_run.sh build/sano_tts.gba
   ```

2. **`test/retro_test.c` (fallback)** -- drives `mgba_libretro.so` over the
   libretro ABI only. Ubuntu's `mgba` binary has no scriptable headless
   mode, and the distro's `libmgba-dev` headers are gutted.

```sh
test/test_run.sh build/sano_tts.gba     # or: make -f Makefile.gba test
CORE=/path/to/mgba_libretro.so TIMEOUT=2400 test/test_run.sh
```

Gates: SNTDONE reached, no `err=`, `snd>0`, audio `energy>0`, and
correlation `c >= 0.98` against the embedded golden waveform.

Note: under mGBA, DMA-completion IRQs fire per FIFO chunk pull (every few
bytes), not once per block like retail hardware, so the `snd=` counter
overcounts consumed bytes there. The gate only checks it is nonzero.

Also mGBA-only: enabling channel A produces a ~80 ms sinc transient in the
core's audio output (measured ~2.6k nonzero samples, peak 12295) because
its mixer is AC-coupled band-limited resampling and any level step rings.
On retail hardware an enabled channel with an empty or 0x80-filled FIFO
sits at center level and is silent, so the ROM needs no mitigation. Do
not gate on `nz > 0` before playback begins.

## Interactive ROM

Boot, then: **D-pad** selects phrase row (0-7), **START** runs the golden
gate (teacher-forced durations + on-device correlation readout), **SELECT**
runs production mode (model-predicted durations -- what an end user hears).
Audio streams live through channels A/B. On mGBA: enable audio; the core's
resampling hides nothing, what you hear is the ROM's 32768 Hz FIFO stream.

## Memory map

| region | use |
|---|---|
| ROM 0x08000000 | code LMA, weights (`model_q8.bin`, `front_q8.bin`), golden fixtures |
| IWRAM 32 KB | vectors@0x03000000, kernels + softfloat (`.iwram`), block buffers, stacks |
| EWRAM 256 KB | 170 KB runtime arena + ~85.5 KB nano statics + 2 KB `.dbg` page |

The linker script parks the runtime's file-scope statics into `.ewram`
(placed **before** `.bss`; crt0 zero-fills it with a second loop). Vectors
must live at exactly 0x03000000 (BIOS copies the ROM table there); since ROM
is 84 MB from IWRAM -- outside BL range -- every vector entry branches to an
IWRAM stub, and ROM→IWRAM calls from IWRAM code go through function
pointers, never bare `bl`.

## Audio chain

```
synth (24 kHz float) -> resampler (Q16 step 48000/65536) -> int16 8k blocks
    -> ping-pong IWRAM buffer -> DMA1 (repeat, start=FIFO/timer0)
    -> sound A FIFO @ 32768 Hz -> SOUNDBIAS 8-bit PWM
```

The sound FIFO DMA is **DMA1 only** (SAD 0x040000BC / DAM 0x0C0 / CNT
0x040000C4). mGBA drops special-start DMAs on channel 0 ("Discarding
invalid DMA0 scheduling") and silently ignores channel 3 -- "DMA3 is
sound" is Nintendo DS folklore. `SOUNDCNT_H` bit layout that actually
works on hardware cores (mGBA + tonc agree; several online tables don't):
bits 0-1 master volume, bit 2 A-50%, **bit 8 A-right, bit 9 A-left, bit 10
A-timer, bit 11 reset A FIFO** -- so `0x0300` is the correct init value.
There is no FIFO-enable bit: routing A to a speaker is what enables the
pump. timer0 free-runs at 32768 Hz driving the FIFO; the DMA block IRQ
refills the other half; timer1 is a ~1 kHz system tick. All handlers run
from IWRAM.

## The IRQ return contract (learned the hard way)

Three different "start my IRQ handler" conventions collide here:

1. **Real AGB BIOS**: dispatcher runs first, saves state, jumps to
   `[0x03000018]` with its own frame on the IRQ stack.
2. **mGBA's hleBios** (`src/gba/hle-bios.s:irqBase`): pushes
   `{r0-r3,r12,lr}`, overwrites `lr` with **the address of its own
   epilogue (0x00000194)**, then tails into `[0x03FFFFFC]`. If your handler
   pops its own frame and jumps to that `lr`, or adjusts it (`subs lr,#4`),
   the stub epilogue runs against a half-clobbered state -- intermittent
   garbage that looks nothing like an IRQ bug.
3. **Direct vector**: emulator jumps to your `0x03000018` table entry in
   IRQ mode with `lr = interrupted PC + 4`.

`crt0.S:irq_entry` discriminates: the handler's private stash (`{r8, r9,
lr}`) goes on the **IRQ stack** -- r8-r12 are NOT banked in IRQ mode (only
FIQ banks them), so stashing there and calling C in system mode lets the
compiler shred your return link (it did, quietly, for hours). On return:
`lr < 0x400` means convention (2) and the handler completes the HLE stub's
own epilogue (pop its frame in IRQ mode, `subs pc, lr, #4` -- which is what
moves SPSR into CPSR); otherwise the classic `movs pc, lr` after restoring
SPSR. crt0 registers `irq_entry` into both `[0x02FFFFFC]` and `[0x03007FFC]`
(never stack-overflow past 0x03007FFC!) plus the linked vector table, so all
three paths land in the same dispatcher.

## Video / UI gotchas (learned even harder)

The display driver looks simple and still ate an evening. What is actually
true, verified against the mGBA 0.10.5 core via framebuffer capture:

- **REG_BG0CNT is ONE 16-bit register** (0x4000008): char base, color depth
  and screen base are bitfields of the same word. There is no "screenbase
  register" at 0x400000A -- that is BG1CNT. Write the whole word at once
  (see `REG_BG0CNT` in gba.h).
- **mCore's scanline renderer consumes nibble-packed tiles**: one u32 per
  pixel row with 8 pixel color-indices (pixel k = nibble k, pixel 0 =
  leftmost, tile stride 32 B). Classic planar {plane0..3} rows decode as
  garbage there. ui.c builds the packed form; on any future emulator or
  hardware bring-up, re-derive the tile path from GBATEK before trusting
  pixels.
- **Palette entries are 15-bit BGR555**: pure red is 0x001F, not 0x01FF
  (yellow). The core's 32-bit output is 0xAABBGGRR with an alpha tag in
  the top byte -- decode accordingly when grabbing frames.
- **BG0 in mode 0 uses palette 0 only**; map-entry bits 12-15 select one
  of 16 palettes, bits 0-9 the tile index (ASCII-indexed here).
- The font (`data/font_data.c`) is hepper's `font8x8_basic` in U+0000-007F
  order, bit0 = leftmost pixel -- regenerate with the snippet in the file
  header if it ever drifts.

## Known limits / caveats

- **Retail hardware**: untested (no flash cart in hand). Two BIOS
  dependencies to know: the Nintendo logo area is zero-filled, which a retail
  BIOS will reject unless the flash cart skips/patches the logo check (most
  do); and the retail BIOS dispatcher path through `[0x03000018]` is the
  least-exercised of the three conventions above.
- The autotest ROM (`-DSNT_GBA_AUTOTEST`) is 1 MB and runs row 0 only --
  sized for CI wall-clock.
- `SOUNDBIAS`/`SOUNDCNT_H` readback quirks in mGBA 0.10.5 are ignored by the
  drivers (write-only semantics assumed, as GBATEK does).
- Emulation speed observed ~9x realtime on the CI host; the ROM's own RTF
  telemetry (`rtf=`) is host-independent and reported on the results screen.
