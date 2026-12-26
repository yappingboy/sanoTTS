/* nano_prod_peak_main.c -- production-mode peak/clip probe for E12-nano.
 *
 * Renders every row of a fixture directory twice -- golden (fixture
 * durations) and PRODUCTION (dur_override = NULL, the int8 duration
 * student) -- and reports what the GBA gain staging sees:
 *
 *   v = (int)(f * 65534.0f) then hard clamp to s16 (snd_render_write),
 *   i.e. the signal starts CLIPPING at |f| > 0.5 with the x2 gain.
 *
 * Prints per row: samples, peak |f|, fraction of samples past 0.5,
 * and a rough "clip seconds" so a human can hear how bad it must be.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snt_nano.h"

typedef struct {
    long samples;
    double peak;
    long over;      /* |f| > 0.5  (post-gain clip threshold)      */
    long over_hard; /* |f| > 1.0  (would clip even at unity gain) */
} Probe;

static int probe_cb(const float *pcm, int n, void *user) {
    Probe *p = (Probe *)user;
    for (int i = 0; i < n; i++) {
        double a = pcm[i] < 0 ? -(double)pcm[i] : (double)pcm[i];
        if (a > p->peak) p->peak = a;
        if (a > 0.5) p->over++;
        if (a > 1.0) p->over_hard++;
    }
    p->samples += n;
    return 0;
}

static void *xload(const char *dir, const char *name, size_t *bytes) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fh = fopen(path, "rb");
    if (!fh) { fprintf(stderr, "FATAL: cannot open %s\n", path); exit(2); }
    if (fseek(fh, 0, SEEK_END) != 0) exit(2);
    long sz = ftell(fh);
    rewind(fh);
    void *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, fh) != (size_t)sz) {
        fprintf(stderr, "FATAL: read fail %s\n", path); exit(2);
    }
    fclose(fh);
    if (bytes) *bytes = (size_t)sz;
    return buf;
}

static unsigned char arena[768 * 1024] __attribute__((aligned(16)));

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "test/fixtures/en_us_e12nano";
    void *front = xload(dir, "front_q8.bin", NULL);
    void *model = xload(dir, "model_q8.bin", NULL);

    char rows_path[512];
    snprintf(rows_path, sizeof rows_path, "%s/rows.txt", dir);
    FILE *rf = fopen(rows_path, "r");
    if (!rf) { fprintf(stderr, "FATAL: no %s\n", rows_path); return 2; }

    char id[128];
    int tokens, frames, samples;
    unsigned long long seed;
    int idx = 0;
    printf("# row mode        samples   peak|x2FS   clip>x2pct clip>x1pct\n");
    while (fscanf(rf, "%127s %d %d %d %llu", id, &tokens, &frames, &samples,
                  &seed) == 5) {
        char name[64];
        size_t nb;
        snprintf(name, sizeof name, "r%02d_ids.bin", idx);
        int32_t *ids = (int32_t *)xload(dir, name, &nb);
        int n_ids = (int)(nb / sizeof(int32_t));
        snprintf(name, sizeof name, "r%02d_durs.bin", idx);
        int32_t *durs = (int32_t *)xload(dir, name, NULL);

        for (int mode = 0; mode < 2; mode++) { /* 0 golden, 1 production */
            snt_nano_config cfg;
            cfg.front_blob = front;
            cfg.dec_blob = model;
            cfg.arena = arena;
            cfg.arena_size = sizeof arena;
            cfg.dur_override = mode ? (const int32_t *)0 : durs;
            cfg.noise_seed = (uint64_t)seed;
            snt_nano_stats st;
            memset(&st, 0, sizeof st);
            Probe p = {0, 0.0, 0, 0};
            int rc = snt_nano_synthesize(&cfg, ids, n_ids, probe_cb, &p, &st);
            if (rc != 0) { fprintf(stderr, "row %d mode %d rc=%d\n", idx, mode, rc); }
            printf("r%02d %-11s %8d   %6.3f     %6.3f    %6.3f\n",
                   idx, mode ? "production" : "golden", (int)p.samples,
                   p.peak * 2.0,                    /* full-scale fraction at x2 */
                   100.0 * (double)p.over / (double)(p.samples ? p.samples : 1),
                   100.0 * (double)p.over_hard / (double)(p.samples ? p.samples : 1));
            fflush(stdout);
        }
        idx++;
    }
    fclose(rf);
    return 0;
}
