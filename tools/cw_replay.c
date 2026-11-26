/* Replays real CW through the app's Morse decoder.
 *
 * Input: a wide USB recording (s16 mono raw, e.g. from `rg35xx-sdr --rec ... usb`).
 * Finds the steady tones in it, and for each one does what the app does in CW
 * mode: shifts the tone to 500 Hz, keeps a 500 Hz wide passband (250..750 Hz),
 * then feeds the result to the decoder. Each filtered signal is also written to
 * <out_prefix>_<hz>.raw (12 kHz) so another decoder can be compared.
 *
 * Build: gcc -O2 -I src -o build/cw_replay tools/cw_replay.c src/morse.c -lm -lpthread
 * Use:   build/cw_replay wide.raw 12000 out_prefix [tone_hz ...] */
#include "morse.h"

#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void fft(double complex *a, int n, int inv)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { double complex t = a[i]; a[i] = a[j]; a[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = 2 * M_PI / len * (inv ? 1 : -1);
        double complex wl = cexp(I * ang);
        for (int i = 0; i < n; i += len) {
            double complex w = 1;
            for (int j = 0; j < len / 2; j++) {
                double complex u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wl;
            }
        }
    }
    if (inv)
        for (int i = 0; i < n; i++) a[i] /= n;
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "use: cw_replay wide.raw rate out_prefix [tone_hz ...]\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    double rate = atof(argv[2]);
    fseek(f, 0, SEEK_END);
    long ns = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    int16_t *x = malloc(sizeof *x * (size_t)ns);
    if (fread(x, 2, (size_t)ns, f) != (size_t)ns) return 1;
    fclose(f);
    int n = 1;
    while (n < ns) n <<= 1;
    double complex *X = calloc((size_t)n, sizeof *X), *Y = malloc(sizeof *Y * (size_t)n);
    for (long i = 0; i < ns; i++) X[i] = x[i];
    fft(X, n, 0);
    double df = rate / n;

    double tones[64];
    int nt = 0;
    for (int i = 4; i < argc && nt < 64; i++) tones[nt++] = atof(argv[i]);
    if (!nt) {
        /* steady tones: power in 10 Hz slots, peaks well above the median */
        int nslot = (int)(rate / 2 / 10);
        double *p = calloc((size_t)nslot, sizeof *p), *srt = malloc(sizeof *srt * (size_t)nslot);
        for (int i = 0; i < n / 2; i++) {
            int s = (int)(i * df / 10);
            if (s < nslot) p[s] += creal(X[i]) * creal(X[i]) + cimag(X[i]) * cimag(X[i]);
        }
        memcpy(srt, p, sizeof *p * (size_t)nslot);
        for (int i = 0; i < nslot; i++) for (int j = i + 1; j < nslot; j++) if (srt[j] < srt[i]) { double t = srt[i]; srt[i] = srt[j]; srt[j] = t; }
        double med = srt[nslot / 2];
        for (int pass = 0; pass < 12; pass++) {
            int best = -1;
            for (int s = 30; s < nslot - 30; s++) { /* 300 Hz .. top-300 */
                int near = 0;
                for (int t = 0; t < nt; t++) if (fabs(tones[t] - (s * 10 + 5)) < 150) near = 1;
                if (!near && p[s] > med * (getenv("MINX") ? atof(getenv("MINX")) : 20) && (best < 0 || p[s] > p[best])) best = s;
            }
            if (best < 0) break;
            tones[nt++] = best * 10 + 5;
            printf("tone %5.0f Hz  %.1f dB over median\n", best * 10 + 5.0, 10 * log10(p[best] / med));
        }
        free(p);
        free(srt);
    }

    for (int t = 0; t < nt; t++) {
        double ft = tones[t];
        /* analytic signal of the band ft-250..ft+250, moved so ft lands on 500 Hz */
        for (int i = 0; i < n; i++) Y[i] = 0;
        int shift = (int)lround((ft - 500) / df);
        for (int i = 1; i < n / 2; i++) {
            double fr = i * df;
            if (fr < ft - 250 || fr > ft + 250) continue;
            /* soft edges, like a real filter (50 Hz raised cosine) */
            double d = fmin(fr - (ft - 250), (ft + 250) - fr), g = d >= 50 ? 1 : 0.5 - 0.5 * cos(M_PI * d / 50);
            int j = i - shift;
            if (j > 0 && j < n / 2) Y[j] = 2 * X[i] * g;
        }
        fft(Y, n, 1);
        int16_t *y = malloc(sizeof *y * (size_t)ns);
        double pk = 0;
        for (long i = 0; i < ns; i++) if (fabs(creal(Y[i])) > pk) pk = fabs(creal(Y[i]));
        double sc = pk > 0 ? 20000 / pk : 1; /* like the receiver's AGC: use the full range */
        for (long i = 0; i < ns; i++) y[i] = (int16_t)lround(creal(Y[i]) * sc);
        char path[512];
        snprintf(path, sizeof path, "%s_%.0f.raw", argv[3], ft);
        FILE *o = fopen(path, "wb");
        if (o) { fwrite(y, 2, (size_t)ns, o); fclose(o); }

        morse *m = morse_create();
        if (!getenv("FULLRANGE")) morse_set_range(m, 300, 750); /* as the app does in CW mode */
        for (long i = 0; i < ns; i += 480) morse_feed(m, y + i, (int)(ns - i < 480 ? ns - i : 480), rate);
        static char out[8192];
        morse_get_text(m, out, sizeof out);
        morse_status st;
        morse_get_status(m, &st);
        printf("== %5.0f Hz: est %4.1f wpm, snr %2.0f dB\n   ours: %s\n", ft, st.wpm, st.snr_db, out);
        free(y);
    }
    return 0;
}
