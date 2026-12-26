/* mcore_dump.c -- headless mCore oracle for the sanoTTS GBA ROM. Boots the
 * ROM through mGBA's engine (HLE BIOS, exact ARM7TDMI + PPU + audio),
 * drains the blip buffers for the audio-energy gate, and scrapes the ROM's
 * EWRAM .dbg text windows (0x0203F800) for the verdict protocol.
 *
 * usage: mcore_dump rom.gba [maxFrames] [keys|quick|shot] [shot.bmp ...]
 *   default mode  : autotest ROM; exits when the verdict window says SNTDONE
 *   "keys" mode   : interactive ROM; scripts D-pad/START/SELECT through the
 *                   menu -- RIGHT, LEFT, START (golden gate run), then
 *                   SELECT (production run) and confirms audio streaming.
 *   "quick" mode  : shipped ROM, press R -> baked-audio playback, exit on
 *                   QUICKDONE. One-minute end-to-end audio-chain proof.
 *   "shot" mode   : run to frame N and dump a 2x BMP of the video buffer.
 *
 * Key injection: mGBA exposes the keypad via GBA.keysActive (set bits =
 * pressed; REG_KEYINPUT is read as 0x3FF ^ keysActive in io.c). With no
 * keyCallback registered the value is used verbatim, so the harness writes
 * it directly. Bit map: A=0 B=1 Select=2 Start=3 Right=4 Left=5 Up=6 Down=7.
 *
 * Optional env: MCORE_PCM / MCORE_PCMR -- append the left (resp. right)
 * resampled stream as int16 at 32768 Hz; pure blip-buffer output, no core
 * patching required.
 *
 * Optional env: MCORE_PROF=1 -- poor-man's GBA-side profiler. Samples the
 * ARM core's PC once per emulated frame into 16-byte buckets and prints
 * `[prof] <region> <pc> <count>` lines at exit; resolve with nm offline.
 * Interpreter sampling counts INSTRUCTIONS-IN-FLIGHT, not cycles, so treat
 * it as an instruction-mix share (ROM wait-state cost sits on top of it).
 * Two measurement traps, both hit for real on this port:
 *   1. mCore returns from runFrame right after servicing a pending IRQ, so
 *      the PC at the sampling instant lands in the ROM's IRQ ENTRY STUB far
 *      more often than its runtime share (20.9% of samples here, all inside
 *      ~76 unsized bytes at 0x03000690). Drop that range and renormalize --
 *      those samples belong to whatever the IRQ interrupted.
 *   2. Profile the path you SHIP: the autotest/golden variants accumulate
 *      the correlation gate in double per sample, which first appeared as
 *      "pcm_cb is 31% of the render". MCORE_PROF=2 samples the production
 *      render only.
 * Used to find out where 1000x-realtime render time actually goes -- the
 * host stage profile cannot answer that: the host has a hardware FPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mgba/core/core.h>
#include <mgba/core/blip_buf.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/video.h>
#include <mgba/internal/arm/arm.h>

#define SAMPLE_RATE 32768

#define K_R      0x100
#define K_SELECT 0x004
#define K_START  0x008
#define K_RIGHT  0x010
#define K_LEFT   0x020

static unsigned long long energy, nz, framesOut;
static int maxabs;
static int16_t sbuf[0x4000];
static FILE* pcmDump = NULL;  /* MCORE_PCM:  left-channel int16 stream */
static FILE* pcmDumpR = NULL; /* MCORE_PCMR: right-channel twin */
/* MCORE_PROF: PC histogram in 512 B buckets, one range per GBA bus region.
 * Separate arrays on purpose: a shared (addr & mask) index aliases ROM with
 * EWRAM/IWRAM (they all have zero bits 22:0), and the first attempt walked
 * off the end of a single flat array and smashed the heap. */
static unsigned* g_hist;            /* ROM: 0x08000000 + 16 MB, 16 B buckets */
static unsigned g_ramHist[2][2048]; /* [0] EWRAM 32 KB, [1] IWRAM 32 KB, 16 B */
static unsigned long g_histN, g_histOther;
static int profPhase2;

static void profSample(unsigned pc) {
	++g_histN;
	if (pc - 0x08000000u < 0x01000000u) g_hist[(pc - 0x08000000u) >> 4]++;
	else if (pc - 0x02000000u < 0x00008000u) g_ramHist[0][(pc - 0x02000000u) >> 4]++;
	else if (pc - 0x03000000u < 0x00008000u) g_ramHist[1][(pc - 0x03000000u) >> 4]++;
	else ++g_histOther; /* HLE BIOS, VRAM code, or an illegal fetch */
}

static void drain(struct mCore* core) {
	int avail = blip_samples_avail(core->getAudioChannel(core, 0));
	while (avail > 0) {
		int n = avail > 4096 ? 4096 : avail;
		int produced = blip_read_samples(core->getAudioChannel(core, 0), sbuf, n, true);
		blip_read_samples(core->getAudioChannel(core, 1), sbuf + 1, n, true);
		for (int i = 0; i < produced; ++i) {
			int v = sbuf[i * 2];
			if (pcmDump) { int16_t s = (int16_t)v; fwrite(&s, 2, 1, pcmDump); }
			if (pcmDumpR) { int16_t s = sbuf[i * 2 + 1]; fwrite(&s, 2, 1, pcmDumpR); }
			int a = v < 0 ? -v : v;
			if (a > maxabs) maxabs = a;
			if (v) ++nz;
			energy += a;
		}
		framesOut += produced;
		avail -= n;
	}
}

static void writeShot(struct mCore* core, const uint32_t* vbuf, const char* path) {
	FILE* fp = fopen(path, "wb");
	if (!fp) return;
	/* 2x-nearest 24-bit BMP (no deps): header + bottom-up BGR rows */
	int W = 480, H = 160, pitch = W * 3;
	unsigned char hdr[54]; memset(hdr, 0, 54);
	hdr[0]='B'; hdr[1]='M';
	unsigned sz = 54 + (unsigned)pitch * H;
	hdr[2]=sz; hdr[3]=sz>>8; hdr[4]=sz>>16; hdr[5]=sz>>24;
	hdr[10]=54; hdr[14]=40;
	hdr[18]=W; hdr[19]=W>>8; hdr[20]=W>>16; hdr[21]=W>>24;
	hdr[22]=H; hdr[23]=H>>8; hdr[24]=H>>16; hdr[25]=H>>24;
	hdr[26]=1; hdr[28]=24;
	fwrite(hdr, 1, 54, fp);
	for (int y = 159; y >= 0; --y) {
		unsigned char row[480*3];
		for (int x = 0; x < 240; ++x) {
			uint16_t c = (uint16_t) vbuf[y * 240 + x];
			unsigned char b = (unsigned char)(((c >> 10) & 31) << 3);
			unsigned char g = (unsigned char)(((c >> 5) & 31) << 3);
			unsigned char r = (unsigned char)(((c) & 31) << 3);
			row[x*6+0]=r; row[x*6+1]=g; row[x*6+2]=b;
			row[x*6+3]=r; row[x*6+4]=g; row[x*6+5]=b;
		}
		fwrite(row, 1, pitch, fp);
	}
	fclose(fp);
	fprintf(stderr, "[shot] wrote %s\n", path);
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s rom.gba [frames] [keys|quick|shot]\n", argv[0]);
		return 2;
	}
	unsigned long maxFrames = argc > 2 ? strtoul(argv[2], 0, 10) : 900;
	{
		const char* pd = getenv("MCORE_PCM");
		if (pd && pd[0]) pcmDump = fopen(pd, "wb");
		const char* pd2 = getenv("MCORE_PCMR");
		if (pd2 && pd2[0]) pcmDumpR = fopen(pd2, "wb");
		const char* pf = getenv("MCORE_PROF");
		if (pf && pf[0]) { g_hist = calloc(1u << 20, sizeof *g_hist);
			profPhase2 = (pf[0] == '2'); }
	}
	int keys = argc > 3 && !strcmp(argv[3], "keys");
	int quick = argc > 3 && !strcmp(argv[3], "quick");
	if (quick) keys = 1;
	/* keys mode extra: `keys <bmp> <midframe> <midshot.bmp>` writes a
	 * screenshot mid-run without disturbing the state machine */
	const char* shot = NULL;
	unsigned long shotFrame = ~0ul;
	if (argc > 3 && !strcmp(argv[3], "keys") && argc > 4) { shot = argv[4]; shotFrame = ~0ul; }
	const char* midPath = NULL;
	unsigned long midFrame = ~0ul;
	if (argc > 3 && !strcmp(argv[3], "keys") && argc > 6) {
		midFrame = strtoul(argv[5], 0, 10); midPath = argv[6];
	}
	int midPend = 0; const char* shotSave = NULL; unsigned long sfSave = ~0ul;
	if (argc > 3 && !strncmp(argv[3], "shot", 4)) {
		shot = argc > 4 ? argv[4] : "shot.ppm";
		shotFrame = argc > 5 ? strtoul(argv[5], 0, 10) : 300;
	}

	struct VFile* rom = VFileOpen(argv[1], O_RDONLY);
	if (!rom) { fprintf(stderr, "no rom\n"); return 2; }

	struct mCore* core = mCoreFindVF(rom);
	if (!core) { fprintf(stderr, "not a recognized ROM\n"); return 2; }
	mCoreInitConfig(core, NULL);
	core->opts.useBios = 0; /* HLE boot: no firmware present; sane header not required */
	core->init(core);

	static uint32_t vbuf[241 * 161];
	core->setVideoBuffer(core, vbuf, 240);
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
	unsigned long doneShot = 0;
	int prodSawClear = 0;          /* window blanked => production really started */
	for (f = 0; f < maxFrames; ++f) {
		if (keys) {
			uint16_t k = 0;
			if (quick) {
				if (f >= 40 && f < 55) k = K_R;
			} else
			if (f >= 60 && f < 75) k = K_RIGHT;
			else if (f >= 90 && f < 105) k = K_LEFT;
			else if (f >= 120 && f < 135) k = K_START;
			else if (phase == 2 && prodStart && !prodSawClear && f >= prodStart
			         && (f - prodStart) % 60 < 20) k = K_SELECT; /* burst until the window blanks: a single 15-frame poke races the ROM's key-release loop */
			gba->keysActive = k;
			if (f == 135 && !quick) phase = 1; /* START consumed; golden run underway */
		}
		core->runFrame(core);
		/* mask+shift must stay inside the arrays -- see profSample */
		/* MCORE_PROF=2 restricts sampling to phase 2 (the production
		 * render): the autotest/golden paths accumulate the correlation
		 * gate in DOUBLE math per sample, and that instrumentation --
		 * not the model -- showed up as 31% of the render. */
		if (g_hist && (!profPhase2 || (phase == 2 && !done)))
			profSample((unsigned) gba->cpu->gprs[15]);

		if ((f % 600) == 0) {
			unsigned char* dl = (unsigned char*) gba->memory.wram + 0x3F800;
			if (dl[1500])
				fprintf(stderr, "[live600] f=%lu %.40s\n", f, dl + 1500);
			char mm[1501];
			memcpy(mm, dl, 1500);
			mm[1500] = 0;
			if (mm[0]) {
				fprintf(stderr, "[gba] %s\n", mm);
				int hasDone = strstr(mm, "SNTDONE") != NULL;
				if (quick && strstr(mm, "QUICKDONE")) {
					fprintf(stderr, "[phase] quick verdict @f=%lu -> %s\n", f, mm);
					done = 1;
				} else if (!keys && hasDone) {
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
		if (midPath && f == midFrame) {
			shotSave = shot; sfSave = shotFrame;
			shot = midPath; shotFrame = f; midPend = 1;
		}
		if (shot && f >= shotFrame) { /* >=: the doneShot handoff lands one frame before this check */
			writeShot(core, vbuf, shot);
			if (!midPend) done = 1;
		}
		if (midPend) { /* mid-run shot done: restore and keep walking */
			shot = shotSave; shotFrame = sfSave; done = 0; midPend = 0;
			fprintf(stderr, "[midshot] wrote @f=%lu, continuing\n", f);
		}
		if (keys && doneShot && f >= doneShot) { shotFrame = f; done = 0; doneShot = 0; keys = 0; }
		if (done) {
			if (shot && keys && !doneShot && f + 45 <= maxFrames) { doneShot = f + 45; }
			else if (!doneShot) { break; } /* keep coasting while the shot is pending */
		}
		drain(core);
	}
	{
		unsigned char* d = (unsigned char*) gba->memory.wram + 0x3F800;
		fprintf(stderr, "[dbg] %.80s | live: %.40s\n", (char*) d, (char*) d + 1500);
	}
	printf("AUDUMP frames=%lu out=%llu energy=%llu nz=%llu maxabs=%d done=%d\n",
	       f, framesOut, energy, nz, maxabs, done);
	if (g_hist) {
		fprintf(stderr, "[prof] samples=%lu other=%lu\n", g_histN, g_histOther);
		for (unsigned i = 0; i < (1u << 20); ++i)
			if (g_hist[i]) fprintf(stderr, "[prof] rom %08x %u\n", 0x08000000u + (i << 4), g_hist[i]);
		for (int r = 0; r < 2; ++r)
			for (unsigned i = 0; i < 2048; ++i)
				if (g_ramHist[r][i])
					fprintf(stderr, "[prof] %s %08x %u\n", r ? "iwram" : "ewram",
					        (r ? 0x03000000u : 0x02000000u) + (i << 4), g_ramHist[r][i]);
	}
	fflush(stdout);
	fflush(stderr);
	/* mCore 0.10.5 teardown faults after a mid-run shot on this build;
	 * nothing here needs destructors -- the OS reclaims the lot. */
	_exit(done == 1 || done == 2 || done == 4 ? 0 : 1);
}
