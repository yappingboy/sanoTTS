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
sound.c/h         two-transport audio: timer0 ticks -> single-arm DMA1
                  FIFO A stream (emu 4-samples/word @8000.58 Hz; HW cccc
                  @8192 Hz), Q16 24000->32768 resampler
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

Note: audio progress is paced by timer0 ticks, not DMA IRQs (mCore
fires phantom chunk IRQs against FIFO re-arms; retail DMA IRQs land at
count-zero). The `snd=` counter reports nibbles consumed; the gate only
checks it is nonzero.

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
The screen shows `synth...` while the row renders -- minutes, not seconds
(7-8 minutes per row; see Render cost) -- then the utterance plays from the
rendered buffer.
On mGBA: enable audio. The default build's transport is emulator-shaped
(four consecutive signed samples per FIFO word) and plays byte-exact at
8000.58 Hz -- the pushed byte stream is bit-identical to the golden
mirror, verified by a FIFO-level ring dump. Build
`-DSNT_GBA_HW_MODE` for the retail-shaped cccc replica; see Two transports.

## Memory map

| region | use |
|---|---|
| ROM 0x08000000 | code LMA, weights (`model_q8.bin`, `front_q8.bin`), golden fixtures |
| IWRAM 32 KB | vectors@0x03000000, kernels + softfloat (`.iwram`), ping-pong FIFO fallback buffers (2x10 KB `.bss`), stacks |
| EWRAM 256 KB | 170 KB runtime arena (loaned as the FIFO stream buffer during playback) + ~85.5 KB nano statics + 2 KB `.dbg` page |
| SRAM 0x0E000000 32 KB | rendered utterance, 4-bit IMA-ADPCM codes (8.2 s cap) |

The linker script parks the runtime's file-scope statics into `.ewram`
(placed **before** `.bss`; crt0 zero-fills it with a second loop). Vectors
must live at exactly 0x03000000 (BIOS copies the ROM table there); since ROM
is 84 MB from IWRAM -- outside BL range -- every vector entry branches to an
IWRAM stub, and ROM→IWRAM calls from IWRAM code go through function
pointers, never bare `bl`.

## Audio chain (render-then-play -- and why)

E12-nano synthesizes ~180x slower than real time on every available GBA
core -- mCore (mGBA) has **no GBA JIT**, and there is no GBA JIT anywhere,
so "stream while the model runs" underruns the FIFO no matter the host.
The port therefore renders the whole utterance first and then plays it:

```
synth (24 kHz float) -> gain x2 -> FIR [1,2,1]/4 decimate to 8 kHz
    -> 4-bit IMA-ADPCM codes -> cart SRAM @ 0x0E000000  (render, minutes)

playback: nibbles -> DEC expand -> contiguous EWRAM stream (arena loaned
    while playing), staged ~10 K samples ahead of the pop clock,
    DMA1 armed ONCE for the whole stream (FIFO mode, 32-bit, repeat)

    two transports (see "Two transports" below):
    emulator default: four CONSECUTIVE signed bytes per FIFO word,
        timer0 reload 2097 -> 8000.58 Hz content clock in mCore
    -DSNT_GBA_HW_MODE:  one sample per word replicated cccc,
        timer0 reload 512  -> 8192 Hz content on retail drain (32768 B/s)
```

The hardware model is copied from pattch-openclaw/gba-sound-player,
whose clock ruling (SAMPLE-RATE.md) and measured clock profile `c32768`
(= 2^24/512, verified on two GBA units) state what the FIFO DAC does:
it consumes one byte every 512 cycles -- **32768 B/s, fixed, forever** --
and their GBA-side timer is reload `-512` (32768 Hz) to match. Facts,
including the wrong paths, which cost days:

- **Hardware consumes 32768 FIFO bytes/s regardless of any timer.** A
  word of four CONSECUTIVE samples therefore plays **4x fast-forward**
  on real hardware -- that was the "angry bees" the listener reported:
  chipmunk speed, not synth noise. The hardware-correct buffer
  replicates each pcm sample four times (word = `cccc`, GBATEK hold):
  content = 32768/4 = **8192 Hz**, the only rate below the DAC's native
  32768 the FIFO can honor. The rendered audio is authored at 8000 Hz
  (FIR 3:1 from 24k), so hardware plays it 1.024x fast, +41 cents --
  the GBA FIFO has exactly one clock per replication factor and 32768/4
  is the nearest. The reference repo's Q14 ruling treats the same math
  honestly; so do we.
- **Timer0 reload = 512 cycles (32768 Hz)** -- the DAC's own cadence,
  same as the reference player's `TM1_RELOAD = 0 - 512`. Its job is
  refill pacing (4 B/tick = 32768 B/s = drain); hardware flow control
  absorbs any excess via the FIFO's 16-entry depth.
- **mCore (mGBA) does not reproduce the hardware drain.** `timer.c` pops
  one FIFO entry per timer0 overflow into a small ring whose indexing
  depends on `SOUNDBIAS` bits 15:14 (`sampleInterval = 0x200 >> res`,
  `maxSample = 2 << res`). That ring, not any fixed byte rate, is what
  shaped the emulator transport: at the BIOS-default bias (res 2) mCore
  consumes exactly one FIFO BYTE per pop event and the content clock
  lands at 8000.58 Hz -- so the emulator build feeds it four CONSECUTIVE
  samples per word (real hardware would play that 4x fast, which is
  precisely why retail wants cccc replication). The earlier verdict
  "mCore dumps are unreachable for any FIFO ROM" was measured with a
  4x-replicated buffer through this ring: the lossy-ring symptoms were
  the replication model colliding with mCore's byte-at-a-time mixer.
  With the emulator-shaped transport the pushed byte stream is
  bit-identical to the golden mirror (ring-dump exactness 1.000000,
  single monotonic DMA, no replay).
- **SOUNDBIAS must stay at the BIOS default 0x8200.** Writing 0x0600
  zeroes bits 15:14, and mCore's ring collapses to 2 slots that FIFO
  pops never fully refresh (pops stamp the top slots; the mixer consumes
  slot 0 forever) -- half the output is stale, permanently. Retail
  games never touch SOUNDBIAS; neither should drivers.
- **DMA1 only** (SAD 0x040000BC / DAM 0x0C0 / CNT 0x040000C4). mGBA drops
  special-start DMAs on channel 0 ("Discarding invalid DMA0 scheduling")
  and channel 3 means display-notify -- "DMA3 is sound" is DS folklore.
  Playback is ONE monotonic DMA armed before the loop and killed after:
  mCore latches SAD at the enable edge, and count exhaustion under
  REPEAT reloads SAD (mCore AND retail), so any mid-stream re-arm is a
  replay window -- with per-half re-arms the FIFO re-trigger scheduler
  raced the repeat reload and re-played ~736 bytes (~90 ms stutter) at
  every swap. DMA IRQ is NOT used: mCore fires phantom chunk IRQs that
  race real service counts. Progress clock = timer0 ticks (reload 2097
  emu = 1 tick per content byte; 512 hw = 4 bytes per tick). The classic
  ping-pong halves remain as a fallback for streams that do not fit the
  16-bit DMA count field.
- `SOUNDCNT_H` bits that actually work on hardware cores (mGBA + tonc
  agree; several online tables don't): bits 0-1 master volume, bit 2
  A-50%, **bit 8 A-right, bit 9 A-left, bit 10 A-timer, bit 11 reset A
  FIFO** -- `0x0300` is the correct init value. There is no FIFO-enable
  bit: routing A to a speaker is what enables the pump. Power the audio
  block (`SOUNDCNT_X`) BEFORE writing SOUNDCNT_H or mGBA mangles bits.
- Menu silence: DMA idle, FIFO drains to the last popped 0x80 and holds.
- The 4-bit codec is companded (DEC table is the single source of truth,
  ENC built at init by nearest-center search): quiet speech lands on the
  dense low magnitudes. Raw 4-bit uniform puts quiet voices at 2-bit SNR
  -- which is, acoustically, bees at low volume.

## Two transports (and which one your core wants)

The FIFO is a byte queue with no clock of its own; what a "transport"
means is *how many content samples each drained byte represents, and who
counts the ticks*. There are two honest answers, one per core family:

| | emulator default | `-DSNT_GBA_HW_MODE` |
|---|---|---|
| FIFO word | 4 CONSECUTIVE signed samples (little-endian bytes) | 1 sample replicated `cccc` |
| content clock | mCore pops bytes at 8000.58 Hz -> 8000.58 Hz audio | drain 32768 B/s / 4 bytes -> 8192 Hz |
| timer0 reload | 2097 (progress tick == 1 content byte) | 512 (the DAC cadence; tick == 4 bytes) |
| FIFO byte domain | signed, center 0x00 | signed, center 0x00 |
| verified by | ring dump == golden mirror, exactness 1.000000 | reference-player clock profile `c32768` (measured on units) |

Why two: mCore consumes one byte per pop event, so a `cccc` word buys
nothing there -- it duplicates one sample where the emulator wants four.
On retail the opposite holds: the drain is a fixed 32768 B/s and four
consecutive samples play 4x fast ("angry bees"). Both builds share the
same staging code (`SAMPLE_TO_WORD` maps sample index -> word index per
mode) and the same single-arm monotonic DMA. The default build is what
ships as `sano_tts.gba`: the quick-play demo that sounds correct in
mGBA/mCore is the point; the HW replica exists for the flash cart.


## Render cost (measured, and what moved it)

The host renders the same row in 34 ms; the GBA needs minutes -- roughly
1000x realtime, so this is a machine problem, not an algorithm problem, and
the host stage profile confirms no stage dominates (head 23%, trunk 17%,
acoustic 17%, iFFT 14%). Row 0 on mCore, `dur=` from the ROM's own HUD:

| change | dur | x RT |
|---|---|---|
| baseline | 1016.5 s | 2302 |
| matvec kernels actually in IWRAM + cartridge prefetch on | 866.2 s | 1961 |
| soft-float helpers out of ROM | **453.8 s** | **1028** |

Both fixes were bugs wearing a disguise:

- **The IWRAM kernel lift never worked.** `gba.ld` matched only `.text`
  while the build is `-ffunction-sections` (every function lives in
  `.text.NAME`), *and* ld hands an input section to the FIRST output
  section whose pattern matches -- so a rule placed after the `.text`
  catch-all is dead code whatever it matches. The inner MAC loop fetched
  every instruction from cartridge ROM for the whole life of this port,
  under a comment claiming the lift was in place. Fix: `EXCLUDE_FILE` in
  the catch-all plus `.text.*` in the rule; verified with `nm`, not hope.
- **Prefetch was never enabled.** crt0 stored `0x4D00` next to a comment
  saying "prefetch on": bit 6 was clear, so sequential int8 weight rows
  paid a cartridge access per byte. Now `0x4F00`.
- **Every float operation paid a ROM prefetch miss.** 344 of the 405 call
  sites in the hot frame functions are `__aeabi_*` soft-float helpers, and
  libgcc was XIP. `Makefile.gba` now `ar x`-extracts the single-precision
  members and links them as plain objects (so ld never pulls the archive
  copies) and `gba.ld` parks them in IWRAM -- same machine code, so the
  rounding is bit-identical and the gate stays at `c=0.988`.

Corrected production-render profile (21.4k samples, `MCORE_PROF=2`, the
IRQ-entry sampling point excluded -- see `test/mcore_dump.c`): 62% model +
port code spread thin (`synthesize` 11.3%, `snt_matvec_s8` 11.2%,
`rb_conv0_range` 10.5%, LayerNorm 5.2%), **35.6% soft-float helpers and
long-branch veneers** (biggest single item: the int->float conversion core
at 13.6%), 2.4% libm `sin/cos` reached from the seeded noise generator.

What is left, and why it is not free:

- Lifting the runtime *code* out of ROM (would also kill the ~3% of
  long-branch veneers: ROM and IWRAM are 80 MB apart, outside ARM `BL`
  range, so ROM callers thunk through a veneer per helper call). Blocked
  on RAM: EWRAM ends at `0x0203F640` against the DBG window at
  `0x0203F800` -- 448 B free, the lift needs ~20 KB. The word-copy in
  crt0 and the `__ewram_code_*` symbols stay wired (empty section copies
  nothing) for the day the arena shrinks; peak is 171,008 B, pinned by
  the host bench (`snt_nano_bench` prints `arena=` per row).
- Replacing the int->float conversion core, or the `double`-interned
  `sinf/cosf` in `normal_fill_16`: both need a numerics decision, because
  the noise generator is validated against ATen's `torch.randn` stream and
  the golden gate is the contract.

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

**The halfword trap in the IF latch.** `crt0.S` latches the IF/EIF pair as
one 32-bit word at 0x04000200 -- GBATEK's layout, where 0x04000204 is IE
and a 32-bit store into 0x04000202 is harmless padding. mCore's IO map is
NOT GBATEK's: IE is 0x200, IF is 0x202, IME is 0x208, and 32-bit IO stores
truncate DOWN to 4-byte boundaries (`address & ~3`), so the latch landed
on IE and every IRQ entry overwrote IE with the IF value -- half the
timer0 IRQs silently dead, ~50 % drop rate, zero log lines. The latch is
now `ldrh/strh`: **every access to the 0x04000200-0x0400020A block is
halfword, always, on every core.**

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

- **Live HUD**: during the minutes-long render the screen shows
  `render <audio-s> of <total> <pct>%` plus a bar (row 12), refreshed
  every 0.2 s of audio from the sample callback; playback shows
  `play <s> of <s> <pct>%` per staged half. The bar is back-loaded --
  the acoustic front-end runs before any audio flows through the
  callback, so percent-of-audio sits near zero until the vocoder
  starts. IWRAM-resident code reaches these ROM painters through
  function pointers (BX, no BL range limit), same trick as the IRQ
  stubs.
- **Baked-audio quick play (R)**: golden row 0 is also rendered *into
  the ROM* at build time -- as **PCM8** (`data/quick_pcm.c`, produced by
  `tools/gba_bake_quick_pcm.py`, an offline mirror of the render chain
  whose nibble output is verified byte-exact against `quick_nibbles.c`).
  Quick play skips the mu-law codec entirely: the DMA streams pre-
  quantization signed bytes straight from ROM XIP (emu transport: the
  4-aligned padded array IS the word stream -- zero staging, zero SRAM).
  Why: this utterance peaks at 0.62 FS and 4-bit mu-law gives it
  **13.8 dB SNR** (measured) -- audible codec crunch on exactly the
  quiet speech people noticed as "compressed". PCM8 recovers 1.8 s of
  low-level content the quantizer had zeroed. The nibble path remains
  production's format -- runtime rendering needs 32 KiB to hold 8 s,
  which PCM8 (4.1 s) cannot. Press **R** at the menu and the phrase
  plays in about one second of device time: no synth, no waiting.
- **Real-time factor**: ~180x slower than real time under mCore on a
  desktop CPU -- and no GBA JIT exists anywhere, so that is the class of
  target, not a bug in this port. A 4.4 s utterance takes ~17 minutes to
  render, then plays back in real time. The same class the upstream repo
  assigns the ESP32-C3: near-real-time, offline. The ROM's own `rtf=`
  telemetry on the results screen is host-independent and honest.
- **Retail hardware**: untested (no flash cart in hand). Two BIOS
  dependencies to know: the Nintendo logo area is zero-filled, which a retail
  BIOS will reject unless the flash cart skips/patches the logo check (most
  do); and the retail BIOS dispatcher path through `[0x03000018]` is the
  least-exercised of the three conventions above. The audio buffer format
  itself is retail-correct in the `-DSNT_GBA_HW_MODE` build (one sample
  per FIFO word replicated cccc, timer at the DAC's 32768 Hz -- the
  reference player's measured configuration), and completion tracking is
  now timer-tick based (SAMPLE_TICKS per transport), not DMA-IRQ based,
  so the play-progress wait loop terminates on both cores. The DMA count
  field covers the whole stream (<= 65535 words), matching retail's
  entry-budget semantics; longer utterances than that fall back to the
  ping-pong path. The
  SRAM buffer needs a real save map:
  mCore auto-defects 32 KiB SRAM on first access, and the ROM carries an
  `SRAM PASSWORD` string because flash carts string-scan for exactly that.
- **4-bit audio (production path only)**: 8 kHz **IMA 4-bit ADPCM**
  (`ima4.h`, 23.4-24.2 dB SNR on the fixture rows -- measured by
  `tools/codec_snr_study.py`, pinned by the host test
  `tools/ima_roundtrip_test.c`). The previous codec, 4-bit mu-law,
  measured 13.8-14.1 dB and its step-edge distortion on loud samples is
  exactly what listeners called "clipped" (while the production float
  never clips: peak probe shows 0.85 FS after gain, `0.000%` clamp
  rate -- see `mcu/test/nano_prod_peak_main.c`). Hardware ADPCM was
  NOT used: the GBA decoder's `>>7` force-shift bug is a DC-drift saga.
  Quick play is PCM8 from ROM; production stays 4-bit because 8-bit
  would halve the 8.2 s utterance budget in the 32 KiB save. 16-bit
  would sound better and cannot fit 8 s in 32 KiB. GBA-class, labeled.
- The autotest ROM (`-DSNT_GBA_AUTOTEST`) is 1 MB and runs row 0 only --
  sized for CI wall-clock.
- `SOUNDBIAS`/`SOUNDCNT_H` readback quirks in mGBA 0.10.5 are ignored by the
  drivers (write-only semantics assumed, as GBATEK does).
- **mCore drains the FIFO one byte at a time -- shape the buffer to it.**
  The mixer consumes one FIFO byte per pop event, at 8000.58 Hz with the
  BIOS-default SOUNDBIAS (see the two-transports note above). Feeding it
  cccc-replicated words (the RETAIL shape) makes dumps comb-filter and
  drift: four identical bytes spread across mCore's tiny res ring do not
  refresh uniformly. That -- not an unreachable core -- was the historic
  "mCore correlation ceiling ~0.2": every layout ever measured used the
  retail buffer shape. The emulator-shaped transport (four CONSECUTIVE
  samples per word, single monotonic DMA over one contiguous EWRAM
  stream) pushes a byte stream that is bit-identical to the golden
  mirror: ring-dump exactness 1.000000, one onset hit, zero replay.
  The gate (`c=0.988`) plus the quick-play ring proof now cover what the
  removed on-ROM `dma=` checksum used to assert.
  any mCore dump correlation.
- Emulation speed observed ~9x realtime on the CI host (emulator wall
  clock); synthesis itself stays ~180x RT regardless of host.
