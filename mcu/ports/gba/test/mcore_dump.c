/* audump.c (repo name: test/mcore_dump.c) -- headless mCore oracle for the
 * sanoTTS GBA ROM. Boots the ROM through mGBA's engine (HLE BIOS, exact
 * ARM7TDMI + PPU + audio), drains the sound-A blip buffer for an audio
 * gate, and scrapes the ROM's EWRAM .dbg text windows (0x0203F800) for the
 * verdict protocol.
 *
 * usage: mcore_dump rom.gba [maxFrames] [keys]
 *   default mode  : autotest ROM; exits when the verdict window says SNTDONE
 *   "keys" mode   : interactive ROM; scripts D-pad/START/SELECT through the
 *                   menu -- RIGHT, LEFT, START (golden gate run), then
 *                   SELECT (production run) and confirms audio streaming.
 *
 * Key injection: mGBA exposes the keypad via GBA.keysActive (set bits =
 * pressed; REG_KEYINPUT is read as 0x3FF ^ keysActive in io.c). With no
 * keyCallback registered the value is used verbatim, so the harness writes
 * it directly. Bit map: A=0 B=1 Select=2 Start=3 Right=4 Left=5 Up=6 Down=7.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mgba/core/core.h>
#include <mgba/core/blip_buf.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/audio.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/arm/arm.h>

#define SAMPLE_RATE 32768

#define K_A      0x001
#define K_B      0x002
#define K_SELECT 0x004
#define K_START  0x008
#define K_RIGHT  0x010
#define K_LEFT   0x020

static unsigned long long energy, nz, framesOut;
static int maxabs;
static int16_t sbuf[0x4000];

static void drain(struct mCore* core) {
	int avail = blip_samples_avail(core->getAudioChannel(core, 0));
	while (avail > 0) {
		int n = avail > 4096 ? 4096 : avail;
		int produced = blip_read_samples(core->getAudioChannel(core, 0), sbuf, n, true);
		blip_read_samples(core->getAudioChannel(core, 1), sbuf + 1, n, true);
		for (int i = 0; i < produced; ++i) {
			int v = sbuf[i * 2];
			int a = v < 0 ? -v : v;
			if (a > maxabs) maxabs = a;
			if (v) ++nz;
			energy += a;
		}
		framesOut += produced;
		avail -= n;
	}
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s rom.gba [frames] [keys]\n", argv[0]);
		return 2;
	}
	unsigned long maxFrames = argc > 2 ? strtoul(argv[2], 0, 10) : 900;
	int keys = argc > 3 && !strcmp(argv[3], "keys");

	struct VFile* rom = VFileOpen(argv[1], O_RDONLY);
	if (!rom) { fprintf(stderr, "no rom\n"); return 2; }

	struct mCore* core = mCoreFindVF(rom);
	if (!core) { fprintf(stderr, "not a recognized ROM\n"); return 2; }
	mCoreInitConfig(core, NULL);
	core->init(core);

	static int16_t vbuf[241 * 161 * 3];
	core->setVideoBuffer(core, (void*) vbuf, 240);
	core->setAudioBufferSize(core, 4096);
	blip_set_rates(core->getAudioChannel(core, 0), core->frequency(core), SAMPLE_RATE);
	blip_set_rates(core->getAudioChannel(core, 1), core->frequency(core), SAMPLE_RATE);
	core->loadROM(core, rom);
	core->reset(core);

	int done = 0;
	unsigned long f;
	struct GBA* gba = (struct GBA*) core->board;
	/* keys-mode state machine */
	int phase = 0;                 /* 0 menu, 1 golden, 2 production */
	unsigned long prodStart = 0;
	int prodSawClear = 0;          /* window blanked => production really started */
	for (f = 0; f < maxFrames; ++f) {
		if (keys) {
			uint16_t k = 0;
			if (f >= 60 && f < 75) k = K_RIGHT;
			else if (f >= 90 && f < 105) k = K_LEFT;
			else if (f >= 120 && f < 135) k = K_START;
			else if (phase == 2 && prodStart && f >= prodStart && f < prodStart + 15) k = K_SELECT;
			gba->keysActive = k;
			if (f == 135) phase = 1; /* START consumed; golden run underway */
		}
		core->runFrame(core);

		if ((f % 600) == 0) {
			char mm[1501];
			memcpy(mm, (uint8_t*) gba->memory.wram + 0x3F800, 1500);
			mm[1500] = 0;
			if (mm[0]) {
				fprintf(stderr, "[gba] %s\n", mm);
				int hasDone = strstr(mm, "SNTDONE") != NULL;
				if (!keys && hasDone) {
					done = 1;
				} else if (keys && phase == 1 && hasDone) {
					fprintf(stderr, "[phase] golden verdict @f=%lu -> %s\n", f, mm);
					prodStart = f + 90;   /* give the UI a beat, then SELECT */
					phase = 2;
				} else if (keys && phase == 2 && hasDone && prodSawClear) {
					fprintf(stderr, "[phase] production verdict @f=%lu -> %s\n", f, mm);
					done = (strstr(mm, "SNTDONE") && !strstr(mm, "err=")) ? 4 : 3;
				}
			} else {
				/* verdict window blanked: run_row() reset it -> production live */
				if (keys && phase == 2) {
					prodSawClear = 1;
					if (f > prodStart + 400000) {
						fprintf(stderr, "[phase] production watchdog fired @f=%lu\n", f);
						done = 3;
					}
				}
			}
		}
		if (done) break;
		drain(core);
	}
	{
		unsigned char* d = (unsigned char*) gba->memory.wram + 0x3F800;
		fprintf(stderr, "[dbg] %.80s | live: %.40s\n", (char*) d, (char*) d + 1500);
	}
	printf("AUDUMP frames=%lu out=%llu energy=%llu nz=%llu maxabs=%d done=%d\n",
	       f, framesOut, energy, nz, maxabs, done);

	core->unloadROM(core);
	core->deinit(core);
	mCoreConfigDeinit(&core->config);
	return done == 1 || done == 2 ? 0 : 1;
}
