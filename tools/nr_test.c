/* Offline test of the noise filter (src/nr.c).
 *   gcc -O2 -Isrc -o build/nr_test tools/nr_test.c src/nr.c -lm
 *   ./build/nr_test                 synthetic: tone bursts + white noise, every level
 *   ./build/nr_test in.raw out.raw L   filter a 12 kHz s16 mono recording at level L
 * Synthetic report per level: noise left in the gaps (dB vs. off) and how much
 * of the tone survives (dB) - a good filter removes lots of noise and keeps
 * the tone near 0 dB. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "nr.h"

#define RATE 12000.0

static double urand(unsigned *s) { *s = *s * 1103515245u + 12345u; return ((*s >> 8) & 0xFFFF) / 65536.0; }

int main(int argc, char **argv)
{
    if (argc == 4) {
        FILE *fi = fopen(argv[1], "rb"), *fo = fopen(argv[2], "wb");
        if (!fi || !fo) { perror("open"); return 1; }
        nr *z = nr_new();
        int16_t b[512];
        size_t n;
        while ((n = fread(b, 2, 512, fi)) > 0) {
            nr_process(z, b, (int)n, RATE, atoi(argv[3]));
            fwrite(b, 2, n, fo);
        }
        fclose(fi); fclose(fo);
        return 0;
    }
    /* 8 s: 1 kHz tone (amplitude 3000) on for 1 s / off for 1 s, noise rms ~1500 */
    int N = (int)(RATE * 8);
    int16_t *clean = malloc(sizeof(int16_t) * N), *noisy = malloc(sizeof(int16_t) * N), *buf = malloc(sizeof(int16_t) * N);
    unsigned seed = 1;
    for (int i = 0; i < N; i++) {
        int on = ((int)(i / RATE)) % 2 == 1;
        double tone = on ? 3000 * sin(2 * M_PI * 1000 * i / RATE) : 0;
        double nz = 0;
        for (int k = 0; k < 12; k++) nz += urand(&seed);
        nz = (nz - 6) * 1500;
        clean[i] = (int16_t)tone;
        noisy[i] = (int16_t)fmax(-32768, fmin(32767, tone + nz));
    }
    double base_gap = 0;
    for (int L = 0; L < NR_LEVELS; L++) {
        nr *z = nr_new();
        for (int i = 0; i < N; i++) buf[i] = noisy[i];
        for (int i = 0; i < N; i += 256) nr_process(z, buf + i, (N - i) < 256 ? N - i : 256, RATE, L);
        /* filter delay: find best lag 0..400 by correlation with the clean tone */
        int lag = 0;
        double best = -1;
        for (int d = 0; d <= 400; d++) {
            double c = 0;
            for (int i = (int)(RATE * 3); i < (int)(RATE * 4); i++) c += (double)clean[i] * buf[i + d];
            if (c > best) { best = c; lag = d; }
        }
        /* skip the first 2 s (learning); gaps = even seconds, tone = odd seconds (middle 0.8 s) */
        double gap = 0, tonep = 0, err = 0;
        int ng = 0, nt = 0;
        for (int s = 2; s < 8; s++) {
            int a = (int)(RATE * (s + 0.1)), b = (int)(RATE * (s + 0.9));
            for (int i = a; i < b && i + lag < N; i++) {
                double y = buf[i + lag];
                if (s % 2) {
                    /* tone part: project onto the clean tone */
                    tonep += y * clean[i];
                    err += (double)clean[i] * clean[i];
                    nt++;
                } else {
                    gap += y * y;
                    ng++;
                }
            }
        }
        double gap_db = 10 * log10(gap / ng);
        if (L == 0) base_gap = gap_db;
        printf("NR %d (%-11s) lag %3d  noise in gaps %6.1f dB   tone kept %5.1f dB\n", L, nr_level_name(L), lag,
               gap_db - base_gap, 20 * log10(tonep / err));
        nr_free(z);
        (void)nt;
    }
    return 0;
}
