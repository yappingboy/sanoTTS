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
#include <mgba/internal/gba/video.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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
#define K_R      0x100
#define K_START  0x008
#define K_RIGHT  0x010
#define K_LEFT   0x020

static unsigned long long energy, nz, framesOut;
static int maxabs;
static int16_t sbuf[0x4000];
static FILE* pcmDump = NULL; /* MCORE_PCM env: append left-channel int16 stream */

static void drain(struct mCore* core) {
	int avail = blip_samples_avail(core->getAudioChannel(core, 0));
	while (avail > 0) {
		int n = avail > 4096 ? 4096 : avail;
		int produced = blip_read_samples(core->getAudioChannel(core, 0), sbuf, n, true);
		blip_read_samples(core->getAudioChannel(core, 1), sbuf + 1, n, true);
		for (int i = 0; i < produced; ++i) {
			int v = sbuf[i * 2];
			if (pcmDump) { int16_t s = (int16_t)v; fwrite(&s, 2, 1, pcmDump); }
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
	{
		const char* pd = getenv("MCORE_PCM");
		if (pd && pd[0]) pcmDump = fopen(pd, "wb");
	}
	int keys = argc > 3 && !strcmp(argv[3], "keys");
	/* "quick" mode: shipped ROM, press R -> baked-audio playback,
	 * exit on QUICKDONE. One-minute end-to-end audio-chain proof. */
	int quick = argc > 3 && !strcmp(argv[3], "quick");
	if (quick) keys = 1;
	const char* shot = NULL;
	unsigned long shotFrame = 300;
	if (argc > 3 && !strcmp(argv[3], "keys") && argc > 4) { shot = argv[4]; shotFrame = ~0ul; }
	/* keys mode extra: `keys <bmp> <midframe> <midshot.bmp>` writes a
	 * screenshot mid-run without disturbing the state machine */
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

		/* MCORE_AUD=<path>: FIFO ground truth. Per frame with movement:
		 * f32 fW32 fR32 then (fW - lastFW) entry low bytes (DMA pushes).
		 * Entries are the cccc words the ROM wrote: byte-exact view of
		 * what the DAC receives, immune to mixer resampling. */
		{
			static FILE* aud = NULL;
			static int lastFW = -1, lastFR = -1;
			if (!aud && getenv("MCORE_AUD")) {
				aud = fopen(getenv("MCORE_AUD"), "wb");
				lastFW = gba->audio.chA.fifoWrite;
				lastFR = gba->audio.chA.fifoRead;
			}
			if (aud) {
				int fw = gba->audio.chA.fifoWrite, fr = gba->audio.chA.fifoRead;
				if (fw != lastFW || fr != lastFR) {
					int n = (fw - lastFW) & 15;
					unsigned hdr[5] = { f, (unsigned)fw, (unsigned)fr,
					                    (unsigned)((fw - lastFW) & 15), 0 };
					hdr[4] = 0;
					fwrite(hdr, 4, 5, aud);
					for (int i = 1; i <= n; ++i) {
						uint32_t e = gba->audio.chA.fifo[(lastFW + i) & 15];
						fwrite(&e, 4, 1, aud);
					}
				}
				lastFW = fw;
				lastFR = fr;
			}
		}

		if ((f % 600) == 0) {
			{
				unsigned char* dl = (unsigned char*) gba->memory.wram + 0x3F800;
				const uint16_t* io16 = (const uint16_t*) gba->memory.io;
				if (dl[1500] || io16[0x0BA/2])
					fprintf(stderr, "[live600] f=%lu %.40s | DMA1 SAD=%08x LEN=%04x CNT=%04x TIM0CNT=%04x\n",
					        f, dl + 1500, io16[0x0B0/2] | (io16[0x0B2/2] << 16),
					        io16[0x0B4/2] | (io16[0x0B6/2] << 16), io16[0x0BA/2], io16[0x082/2]);
			}
			char mm[1501];
			memcpy(mm, (uint8_t*) gba->memory.wram + 0x3F800, 1500);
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
			struct GBA* gv = (struct GBA*) core->board;
			FILE* fp = fopen(shot, "wb");
			if (fp) {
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
				{
					int nz = 0; uint32_t first = 0;
					for (int i = 0; i < 240 * 160; ++i)
						if (vbuf[i]) { if (!nz) first = vbuf[i]; ++nz; }
					fprintf(stderr, "[vbuf] nonzero=%d first=%08x row0=%08x %08x\n",
						nz, first, vbuf[0], vbuf[1]);
				}
{
					int hist[6]; uint32_t uniq[6]; int un = 0;
					for (int i = 0; i < 240*160; ++i) {
						uint32_t v = (uint32_t) vbuf[i];
						int found = 0;
						for (int u = 0; u < un; ++u) if (uniq[u] == v) { ++hist[u]; found = 1; break; }
						if (!found && un < 6) { uniq[un] = v; hist[un] = 1; ++un; }
					}
					{
						unsigned long w0=0,w1=0;
						for (int x=0;x<240;++x){ if(vbuf[0*240+x]!=0xFC000000u) ++w0; if(vbuf[16*240+x]!=0xFC000000u) ++w1; }
						fprintf(stderr, "\n[row0 ink=%lu row16 ink=%lu] r0:", w0, w1);
						for (int x=0;x<16;++x) fprintf(stderr, " %08x", (uint32_t)vbuf[x]);
						fprintf(stderr, "\n[r16]");
						for (int x=0;x<16;++x) fprintf(stderr, " %08x", (uint32_t)vbuf[16*240+x]);
						fprintf(stderr, "\n");
					}
					{ uint16_t* pl = gv->video.palette;
						fprintf(stderr, "[pal-live] %04x %04x %04x | vbuf[240*4]=%08x\n",
							pl[0], pl[1], pl[2], vbuf[240*4]); }
					fprintf(stderr, "[hist]");
					for (int u = 0; u < un; ++u) fprintf(stderr, " %08x:%d", uniq[u], hist[u]);
					fprintf(stderr, "\n");
					uint16_t* vr2 = gv->video.vram;
					fprintf(stderr, "[tile115] ");
					for (int i = 0; i < 32; ++i) fprintf(stderr, "%02x", ((uint8_t*)vr2)[115*32+i]);
					fprintf(stderr, "\n");
				}
				fprintf(stderr, "[shot] wrote %s @f=%lu\n", shot, f);
				fprintf(stderr, "[io] DISPCNT=%04x BG0CNT=%04x\n",
					gv->memory.io[REG_DISPCNT >> 1], gv->memory.io[REG_BG0CNT >> 1]);
fprintf(stderr, "[pal] %04x %04x %04x\n", gv->video.palette[0],
					gv->video.palette[1], gv->video.palette[2]);
				uint16_t* vr = gv->video.vram;
				fprintf(stderr, "[map] %04x %04x %04x | [tile0] %04x %04x | [tile1] %04x %04x\n",
					vr[0x4000/2], vr[0x4000/2+1], vr[0x4000/2+2],
					vr[0], vr[1], vr[0x20/2], vr[0x20/2+1]);
				done = 1;
			}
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
	fflush(stdout);
	fflush(stderr);
	/* mCore 0.10.5 teardown faults after a mid-run shot on this build;
	 * nothing here needs destructors -- the OS reclaims the lot. */
	_exit(done == 1 || done == 2 ? 0 : 1);
}
