/* FM stereo decoder check (dsp.c): a synthetic stereo station, 1 kHz on the LEFT only
 * (plus 400 Hz on the right in the second test), FM-modulated at 2.048 MS/s 8-bit I/Q,
 * through rdsp_process with stereo wanted. Prints pilot lock and per-channel tone levels.
 *   gcc -O2 -I../src stereo_test.c ../src/dsp.c -lm -lpthread -o stereo_test */
#include "dsp.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS 2048000
#define SECS 3

static double tone_level(const float *x, int n, double f, double fs)
{
    double si = 0, sq = 0;
    for (int k = 0; k < n; k++) { si += x[k] * cos(2 * M_PI * f * k / fs); sq += x[k] * sin(2 * M_PI * f * k / fs); }
    return 2 * sqrt(si * si + sq * sq) / n;
}

static void run(const char *name, double fl, double fr, int pilot_on, double noise)
{
    int n = FS * SECS;
    uint8_t *iq = malloc(2 * (size_t)n);
    double ph = 0;
    srand(1);
    for (int k = 0; k < n; k++) {
        double t = (double)k / FS;
        double L = fl > 0 ? sin(2 * M_PI * fl * t) : 0, R = fr > 0 ? sin(2 * M_PI * fr * t) : 0;
        double pt = 2 * M_PI * 19000 * t;
        double m = 0.45 * (L + R) + (pilot_on ? 0.45 * (L - R) * sin(2 * pt) + 0.1 * sin(pt) : 0);
        ph += 2 * M_PI * 75000 * m / FS;
        double amp = fl < 0 ? 0 : 1; /* fl < 0: no station at all, only static */
        double i = amp * cos(ph), q = amp * sin(ph);
        if (noise > 0) { i += noise * ((rand() / (double)RAND_MAX) - 0.5); q += noise * ((rand() / (double)RAND_MAX) - 0.5); }
        int vi = (int)lrint(127.4 + 100 * i), vq = (int)lrint(127.4 + 100 * q);
        iq[2 * k] = vi < 0 ? 0 : vi > 255 ? 255 : vi;
        iq[2 * k + 1] = vq < 0 ? 0 : vq > 255 ? 255 : vq;
    }
    if (getenv("STEREO_CU8") && fl > 0 && fr > 0 && pilot_on && noise == 0) { /* for the app: SDR_RTL_FILE */
        FILE *f = fopen(getenv("STEREO_CU8"), "wb");
        if (f) { fwrite(iq, 2, (size_t)n, f); fclose(f); }
    }
    rdsp *d = rdsp_create(FS);
    rdsp_tune(d, 0, RD_WFM, -100000, 100000);
    rdsp_set_stereo(d, 1);
    int cap = n / 32;
    int16_t *out = malloc(sizeof(int16_t) * (size_t)cap * 2 + 8192);
    float *l = malloc(sizeof(float) * cap), *r = malloc(sizeof(float) * cap);
    int nl = 0, lr_calls = 0, calls = 0;
    for (int off = 0; off < n; off += 32768) {
        int m = n - off < 32768 ? n - off : 32768;
        int got = rdsp_process(d, iq + 2 * off, m, out, 8192);
        calls++;
        if (rdsp_out_lr(d)) {
            lr_calls++;
            for (int k = 0; k + 1 < got && nl < cap; k += 2) { l[nl] = out[k] / 32768.0f; r[nl] = out[k + 1] / 32768.0f; nl++; }
        } else
            for (int k = 0; k < got && nl < cap; k++) { l[nl] = r[nl] = out[k] / 32768.0f; nl++; }
    }
    int skip = nl / 2; /* the second half: settled */
    double a = 1e-9, b = 1e-9;
    printf("%-34s pilot %d  stereo calls %d/%d", name, rdsp_pilot(d), lr_calls, calls);
    if (fl > 0) {
        a = tone_level(l + skip, nl - skip, fl, RDSP_AUDIO_RATE) + 1e-9;
        b = tone_level(r + skip, nl - skip, fl, RDSP_AUDIO_RATE) + 1e-9;
        printf("  %.0f Hz: L %.3f R %.3f (separation %.1f dB)", fl, a, b, 20 * log10(a / b));
    }
    if (fr > 0) {
        double c = tone_level(l + skip, nl - skip, fr, RDSP_AUDIO_RATE) + 1e-9;
        double e = tone_level(r + skip, nl - skip, fr, RDSP_AUDIO_RATE) + 1e-9;
        printf("  %.0f Hz: L %.3f R %.3f (separation %.1f dB)", fr, c, e, 20 * log10(e / c));
    }
    double p13 = tone_level(l + skip, nl - skip, 13000, RDSP_AUDIO_RATE);
    printf("  13k (pilot alias) %.5f\n", p13);
    rdsp_destroy(d);
    free(iq); free(out); free(l); free(r);
}

int main(void)
{
    run("stereo: 1k left only", 1000, 0, 1, 0);
    run("stereo: 1k left, 400 right", 1000, 400, 1, 0);
    run("mono station (no pilot): 1k", 1000, 0, 0, 0);
    run("stereo, noisy signal", 1000, 0, 1, 1.2);
    run("silent carrier", 0, 0, 0, 0);
    run("no station (static only)", -1, 0, 0, 1.0);
    run("weak stereo station in static", 1000, 0, 1, 3.0);
    return 0;
}
