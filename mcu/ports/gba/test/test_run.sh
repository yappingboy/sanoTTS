#!/usr/bin/env bash
# test_run.sh -- run the autotest ROM headless and grade its output.
#
# Runner: test/retro_test, a small libretro harness around the mGBA core.
# (Ubuntu's mgba binary has no --script/--fast headless path, and the distro
# libmgba ships without usable headers -- so we drive the CORE directly.
# The harness loads the .so, runs frames as fast as the host allows, scrapes
# the ROM's .dbg text windows out of emulated EWRAM, and counts audio output
# samples + energy at the libretro callback.)
#
# Verdict rules:
#   FAIL if SNTDONE never appears (hang/crash/timeout),
#   FAIL if any line contains "err=" (synth error code),
#   FAIL if snd=0 (the DMA audio engine never consumed a sample),
#   FAIL if energy=0 (core produced no audio at all),
#   FAIL if c= is missing or below the 0.98 correlation gate.
# Usage: test_run.sh [ROM] ; env: CORE=/path/mgba_libretro.so TIMEOUT=2400
#                        MCORE=/path/mcore_dump (preferred runner) FRAMES=360000
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
ROM="${1:-$DIR/build/sano_tts.gba}"
CORE="${CORE:-/usr/lib/x86_64-linux-gnu/libretro/mgba_libretro.so}"
HARNESS="$DIR/test/retro_test"

[ -f "$ROM" ] || { echo "no ROM at $ROM (make -f Makefile.gba CFLAGS_EXTRA=-DSNT_GBA_AUTOTEST)"; exit 2; }
[ -f "$CORE" ] || { echo "no mGBA libretro core at $CORE (apt install libretro-mgba)"; exit 2; }
if [ ! -x "$HARNESS" ]; then
	echo "building harness..."
	cc -O2 -o "$HARNESS" "$DIR/test/retro_test.c" -ldl
fi

OUT="$(mktemp)"
trap 'rm -f "$OUT"' EXIT

# Prefer the direct mCore runner (source at test/mcore_dump.c, links a
# locally built libmgba -- same engine as the libretro core, plus core-
# internal logging). Fall back to the libretro harness.
MCORE="${MCORE:-$DIR/test/mcore_dump}"
if [ -x "$MCORE" ]; then
	timeout "${TIMEOUT:-2400}" "$MCORE" "$ROM" "${FRAMES:-360000}" >"$OUT" 2>&1 || true
else
	timeout "${TIMEOUT:-2400}" "$HARNESS" "$CORE" "$ROM" >"$OUT" 2>&1 || true
fi
cat "$OUT"

grep -q "SNTDONE" "$OUT"        && : || { echo "VERDICT: NO SNTDONE (hang/crash?)"; exit 1; }
grep -q "err=" "$OUT"           && { echo "VERDICT: SYNTH ERROR"; exit 1; }
grep -q "HARNESS TIMEOUT\|done=0" "$OUT" && { echo "VERDICT: TIMEOUT"; exit 1; }
grep -q "snd=0" "$OUT"          && { echo "VERDICT: AUDIO DMA NEVER RAN"; exit 1; }
grep -qE "energy=[1-9]" "$OUT"  || { echo "VERDICT: ZERO AUDIO ENERGY"; exit 1; }

C="$(grep -oE 'c=[0-9]+\.[0-9]{3}' "$OUT" | tail -1 | cut -d= -f2)"
[ -n "$C" ] || { echo "VERDICT: NO CORRELATION LINE"; exit 1; }
awk -v c="$C" 'BEGIN { exit !(c >= 0.98) }' \
	|| { echo "VERDICT: CORRELATION GATE FAIL (c=$C < 0.98)"; exit 1; }

echo "VERDICT: PASS (corr=$C)"
