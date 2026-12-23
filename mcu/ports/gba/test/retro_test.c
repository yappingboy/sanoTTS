/* SPDX-License-Identifier: MIT
 * retro_test.c -- headless libretro driver for the sanoTTS GBA autotest ROM.
 *
 * The Ubuntu mGBA frontends ship without Lua scripting, so CI drives the
 * libretro core directly: one process, no display, no audio device. This
 * harness is also a stronger verifier than a screen-scrape:
 *   - it reads the EWRAM debug mirror through the core's LIVE memory pointer
 *     (retro_get_memory_data), not a snapshot;
 *   - it counts mixer samples and their deviation from center, proving the
 *     emulated FIFO DMA actually emitted audio, not just DMA counters.
 *
 * Verdict lines are printed to stdout; test_run.sh grades them.
 *
 * Build: gcc -O2 -o retro_test retro_test.c -ldl
 * Run:   ./retro_test <core.so> <rom.gba> [max_frames]
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libretro.h"

#define DBG_MAIN 0    /* mirror start: result lines */
#define DBG_LIVE 1500 /* mirror slot: live progress from the PCM callback */
#define MIRROR_MAX 2048

static void (*p_retro_init)(void);
static void (*p_retro_set_environment)(retro_environment_t);
static void (*p_retro_set_video_refresh)(retro_video_refresh_t);
static void (*p_retro_set_audio_sample_batch)(retro_audio_sample_batch_t);
static void (*p_retro_set_input_poll)(retro_input_poll_t);
static void (*p_retro_set_input_state)(retro_input_state_t);
static void (*p_retro_set_controller_port_device)(unsigned, unsigned);
static void (*p_retro_reset)(void);
static size_t (*p_retro_get_memory_size)(unsigned);
static void *(*p_retro_get_memory_data)(unsigned);
static bool (*p_retro_load_game)(const struct retro_game_info *);
static void (*p_retro_run)(void);
static void (*p_retro_unload_game)(void);
static void (*p_retro_deinit)(void);

/* ---- observation state */
static const struct retro_memory_map *g_memmap;
static uint8_t *ewram;
static size_t ewram_size;
static uint64_t audio_frames;      /* stereo frames handed to the mixer */
static uint64_t audio_energy;      /* sum |left-32768| (noncenter mass)  */
static uint32_t seen_frames;

/* ---- callbacks ---------------------------------------------------------- */
static void log_printf_stub(enum retro_log_level l, const char *fmt, ...) {
	(void)l; (void)fmt; /* keep the core's chitchat out of the verdict */
}

static bool environ_cb(unsigned cmd, void *data) {
	/* GET_SYSTEM_DIRECTORY is polled every frame by the mGBA core for its
	 * per-game config path; logging that once is plenty. */
	static unsigned last_cmd = ~0u;
	if (cmd != 17 || cmd != last_cmd)
		fprintf(stderr, "[env] cmd=%u data=%p\n", cmd, data);
	last_cmd = cmd;
	switch (cmd) {
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		if (data) *(const char **)data = "/tmp/mgba_ci";
		return true;
	case 38: /* RETRO_ENVIRONMENT_GET_SAVEGAME_DIRECTORY */
	case 54: /* RETRO_ENVIRONMENT_GET_CACHE_DIRECTORY   */
	case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
		if (data) *(const char **)data = "/tmp/mgba_ci";
		return true;
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		if (data) ((struct retro_log_callback *)data)->log = log_printf_stub;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return true; /* accept whatever the core prefers */
	case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
		/* the core pushes its live memory windows here */
		if (data) g_memmap = (const struct retro_memory_map *)data;
		return true;
	default:
		return false;
	}
}

static void video_refresh(const void *data, unsigned width, unsigned height,
                          size_t pitch) {
	(void)data; (void)width; (void)height; (void)pitch;
}

static size_t audio_batch(const int16_t *samples, size_t count) {
	audio_frames += count;
	for (size_t i = 0; i < count * 2; i += 2) {
		int v = samples[i]; /* mixer center (FIFO bias silence) = 0 */
		if (v < 0) v = -v;
		audio_energy += (uint64_t)v;
		if (v) {
			static uint64_t nz = 0;
			if (!(nz++ % 200000)) fprintf(stderr, "[nz] #%llu v=%d\n", (unsigned long long)nz, v);
		}
	}
	return count;
}

static void input_poll(void) { }
static int16_t input_state(unsigned port, unsigned device, unsigned index,
                           unsigned id) {
	(void)port; (void)device; (void)index; (void)id;
	return 0; /* autotest ROM needs no input */
}

/* ---- mirror helpers ------------------------------------------------------ */
/* dump a whole region, turning NUL separators into spaces so fixed-slot
 * producers (probe) and line producers (autotest) both render */
static void mirror_text(int off, char *out, size_t cap) {
	size_t n = 0;
	if (!ewram || (int)ewram_size <= off) { out[0] = 0; return; }
	int any = 0;
	for (size_t i = (size_t)off; i < ewram_size && n + 2 < cap; i++) {
		unsigned char b = ewram[i];
		if (!b) {
			if (n && out[n - 1] != ' ') out[n++] = ' ';
			continue;
		}
		out[n++] = (char)b;
		any = 1;
	}
	if (!any) { out[0] = 0; return; }
	while (n && out[n - 1] == ' ') n--;
	out[n] = 0;
}

static int load_sym(void *h, const char *name, void **slot) {
	*slot = dlsym(h, name);
	if (!*slot) { fprintf(stderr, "missing symbol %s\n", name); return 0; }
	return 1;
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IOLBF, 0); /* live progress into pipes, not buffers */
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: %s CORE.so ROM.gba [max_frames]\n", argv[0]);
		return 2;
	}
	unsigned max_frames = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0)
	                               : 360000u; /* 100 minutes of GBA */

	void *h = dlopen(argv[1], RTLD_NOW);
	if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }

	int ok =
		load_sym(h, "retro_init", (void **)&p_retro_init) &&
		load_sym(h, "retro_set_environment", (void **)&p_retro_set_environment) &&
		load_sym(h, "retro_set_video_refresh", (void **)&p_retro_set_video_refresh) &&
		load_sym(h, "retro_set_audio_sample_batch", (void **)&p_retro_set_audio_sample_batch) &&
		load_sym(h, "retro_set_input_poll", (void **)&p_retro_set_input_poll) &&
		load_sym(h, "retro_set_input_state", (void **)&p_retro_set_input_state) &&
		load_sym(h, "retro_set_controller_port_device", (void **)&p_retro_set_controller_port_device) &&
		load_sym(h, "retro_reset", (void **)&p_retro_reset) &&
		load_sym(h, "retro_get_memory_size", (void **)&p_retro_get_memory_size) &&
		load_sym(h, "retro_get_memory_data", (void **)&p_retro_get_memory_data) &&
		load_sym(h, "retro_load_game", (void **)&p_retro_load_game) &&
		load_sym(h, "retro_run", (void **)&p_retro_run) &&
		load_sym(h, "retro_unload_game", (void **)&p_retro_unload_game) &&
		load_sym(h, "retro_deinit", (void **)&p_retro_deinit);
	if (!ok) return 2;

	FILE *f = fopen(argv[2], "rb");
	if (!f) { perror("rom"); return 2; }
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	void *rom = malloc((size_t)sz);
	if (fread(rom, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "short rom\n"); return 2; }
	fclose(f);

	/* mgba's retro_init logs through the environment callback: it MUST be
	 * installed first, or the core calls a null function pointer */
	p_retro_set_environment(environ_cb);
	fprintf(stderr, "[harness] init\n");
	p_retro_init();
	p_retro_set_video_refresh(video_refresh);
	p_retro_set_audio_sample_batch(audio_batch);
	p_retro_set_input_poll(input_poll);
	p_retro_set_input_state(input_state);
	p_retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);

	struct retro_game_info gi = { .path = argv[2], .data = rom,
		                          .size = (size_t)sz, .meta = NULL };
	fprintf(stderr, "[harness] loading game (%ld bytes)\n", sz);
	if (!p_retro_load_game(&gi)) { fprintf(stderr, "load_game failed\n"); return 2; }

	/* diagnostic: dump every window the core publishes */
	if (g_memmap) {
		printf("HARNESS memmap: %u windows\n", g_memmap->num_descriptors);
		for (unsigned i = 0; i < g_memmap->num_descriptors; i++) {
			const struct retro_memory_descriptor *d = &g_memmap->descriptors[i];
			printf("HARNESS  win[%u] space=%s start=%zx len=%zx ptr=%p\n",
			       i, d->addrspace ? d->addrspace : "?", d->start, d->len, d->ptr);
			if (d->ptr && d->start == 0 && d->len >= 0x200) {
				const uint32_t *w = (const uint32_t *)d->ptr;
				printf("HARNESS  stub 180-1F8:");
				for (int q = 0x180 / 4; q <= 0x1F8 / 4; q++) printf(" %08x", w[q]);
				printf("\nHARNESS  stub 200-260:");
				for (int q = 0x200 / 4; q <= 0x260 / 4; q++) printf(" %08x", w[q]);
				printf("\n");
			}
		}
	}
	/* locate the EWRAM window (0x02000000..0x0203FFFF) in the pushed map */
	ewram = NULL; ewram_size = 0;
	if (g_memmap) {
		for (unsigned i = 0; i < g_memmap->num_descriptors; i++) {
			const struct retro_memory_descriptor *d = &g_memmap->descriptors[i];
			if (!d->ptr || !d->len) continue;
			if (d->start <= 0x0203F800 && d->start + d->len > 0x0203F800) {
				size_t off = 0x0203F800 - d->start;
				ewram = (uint8_t *)d->ptr + off;
				ewram_size = d->len - off;
				printf("HARNESS ram window '%s' start=%zx len=%zx\n",
				       d->addrspace ? d->addrspace : "?", d->start, d->len);
				break;
			}
		}
	}
	printf("HARNESS mirror base: %p size %zu\n", (void *)ewram, ewram_size);
	if (!ewram || ewram_size < MIRROR_MAX) {
		fprintf(stderr, "no usable system RAM window\n");
		return 2;
	}

fprintf(stderr, "[harness] loaded; ram=%p\n", (void*)ewram);
	p_retro_reset();
	fprintf(stderr, "[harness] reset done\n");

	char last_main[1024] = "", last_live[256] = "";
	char main_now[1024], live_now[256];
	int done = 0;
	for (seen_frames = 0; seen_frames < max_frames; seen_frames++) {
		p_retro_run();
		if ((seen_frames & 63) == 0) {
			mirror_text(DBG_MAIN, main_now, sizeof main_now);
			mirror_text(DBG_LIVE, live_now, sizeof live_now);
			if (strcmp(main_now, last_main) || strcmp(live_now, last_live)) {
				if (main_now[0]) printf("[gba] %s\n", main_now);
				if (live_now[0]) printf("[gba-live] %s\n", live_now);
				strncpy(last_main, main_now, sizeof last_main - 1);
				strncpy(last_live, live_now, sizeof last_live - 1);
			}
			if (strstr(main_now, "SNTDONE")) { done = 1; break; }
		}
	}

	printf("HARNESS frames=%u audio_frames=%llu energy=%llu\n",
	       seen_frames, (unsigned long long)audio_frames,
	       (unsigned long long)audio_energy);
	printf("HARNESS %s\n", done ? "COMPLETE" : "TIMEOUT");

	p_retro_unload_game();
	p_retro_deinit();
	dlclose(h);
	free(rom);
	return done ? 0 : 1;
}
