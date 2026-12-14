/* Noise-squelch measurement for NFM (src/dsp.c): makes IQ with an NFM carrier
 * (speech-like audio, then a silent carrier, then the carrier gone) at several
 * strengths, demodulates it with the app's code and prints the audio's high-band
 * (> 4 kHz) level per 10 ms. That level is what the noise squelch looks at:
 * low while a carrier is there (even a weak one), loud hiss once it drops.
 *   nsq_test            table of levels (dBFS) per segment and carrier strength */
#include "../src/dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define RATE 2048000
#define OFF 100000.0

static unsigned rs = 12345;
static double gauss(void)
{
    double u, v, s;
    do {
        rs = rs * 1103515245u + 12345u; u = ((rs >> 8) & 0xFFFF) / 32768.0 - 1;
        rs = rs * 1103515245u + 12345u; v = ((rs >> 8) & 0xFFFF) / 32768.0 - 1;
        s = u * u + v * v;
    } while (s >= 1 || s == 0);
    return u * sqrt(-2 * log(s) / s);
}

/* 2nd-order high-pass (RBJ), the same one the app uses */
typedef struct { double b0, b1, b2, a1, a2, x1, x2, y1, y2; } bq;
static void hp_init(bq *f, double fc, double fs)
{
    double w = 2 * M_PI * fc / fs, c = cos(w), al = sin(w) / (2 * 0.7071);
    double a0 = 1 + al;
    f->b0 = (1 + c) / 2 / a0; f->b1 = -(1 + c) / a0; f->b2 = (1 + c) / 2 / a0;
    f->a1 = -2 * c / a0; f->a2 = (1 - al) / a0;
    f->x1 = f->x2 = f->y1 = f->y2 = 0;
}
static double bq_run(bq *f, double x)
{
    double y = f->b0 * x + f->b1 * f->x1 + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
    f->x2 = f->x1; f->x1 = x; f->y2 = f->y1; f->y1 = y;
    return y;
}

/* nsq_test FILE.cu8: writes 12 s of "radio traffic" at 2.048 MS/s, carrier 100 kHz
 * above the centre (CNR ~16 dB): 3 x [1.5 s talking, 0.7 s silent carrier, 1.8 s
 * nothing] - for playing through the app (SDR_RTL_FILE) to hear the squelch */
static int write_traffic(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 1; }
    const double A = 4.0, nsig = 6.0;
    double ph = 0, mph = 0;
    for (long k = 0; k < 12L * RATE; k++) {
        double t = (double)k / RATE, c = fmod(t, 4.0);
        int seg = c < 1.5 ? 0 : c < 2.2 ? 1 : 2;
        double dev = seg == 0 ? 2500 * (0.5 + 0.5 * sin(2 * M_PI * 4 * t)) *
                                    (0.5 * sin(2 * M_PI * 400 * t) + 0.3 * sin(2 * M_PI * 1100 * t + 1) + 0.2 * sin(2 * M_PI * 2600 * t + 2))
                              : 0;
        mph += 2 * M_PI * dev / RATE;
        ph += 2 * M_PI * OFF / RATE;
        double a = seg < 2 ? A : 0;
        double i = 127.4 + a * cos(ph + mph) + nsig * gauss(), q = 127.4 + a * sin(ph + mph) + nsig * gauss();
        fputc(i < 0 ? 0 : i > 255 ? 255 : (int)lrint(i), f);
        fputc(q < 0 ? 0 : q > 255 ? 255 : (int)lrint(q), f);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1) return write_traffic(argv[1]);
    /* carrier amplitude (u8 counts) vs noise sigma 6 counts (per I/Q, over 2.048 MHz) */
    const double amps[] = { 0.0, 0.3, 0.6, 1.0, 2.0, 4.0, 10.0, 30.0 };
    const double nsig = 6.0;
    printf("carrier | CNR in 12k (dB) | speech: HF dBFS (min/med/max) | silent carrier | no carrier\n");
    for (size_t ai = 0; ai < sizeof amps / sizeof amps[0]; ai++) {
        double A = amps[ai];
        rdsp *d = rdsp_create(RATE);
        rdsp_tune(d, OFF, RD_NFM, -6000, 6000);
        bq hp;
        hp_init(&hp, 4000, RDSP_AUDIO_RATE);
        const int blk = RATE / 100; /* 10 ms of IQ */
        uint8_t *iq = malloc(2 * blk);
        int16_t au[4096];
        double ph = 0, mph = 0;
        float lev[3][400];
        int nl[3] = { 0, 0, 0 };
        for (int b = 0; b < 300; b++) { /* 1 s speech, 1 s silent carrier, 1 s nothing */
            int seg = b / 100;
            for (int k = 0; k < blk; k++) {
                double t = (b * blk + k) / (double)RATE;
                double dev = 0;
                if (seg == 0) /* speech-like: a few tones 300..2800 Hz with a syllable envelope */
                    dev = 2500 * (0.5 + 0.5 * sin(2 * M_PI * 4 * t)) *
                          (0.5 * sin(2 * M_PI * 400 * t) + 0.3 * sin(2 * M_PI * 1100 * t + 1) + 0.2 * sin(2 * M_PI * 2600 * t + 2));
                mph += 2 * M_PI * dev / RATE;
                ph += 2 * M_PI * OFF / RATE;
                double a = seg < 2 ? A : 0;
                double i = 127.4 + a * cos(ph + mph) + nsig * gauss(), q = 127.4 + a * sin(ph + mph) + nsig * gauss();
                iq[2 * k] = i < 0 ? 0 : i > 255 ? 255 : (uint8_t)lrint(i);
                iq[2 * k + 1] = q < 0 ? 0 : q > 255 ? 255 : (uint8_t)lrint(q);
            }
            int n = rdsp_process(d, iq, blk, au, 4096);
            double e = 0;
            for (int k = 0; k < n; k++) { double y = bq_run(&hp, au[k] / 32768.0); e += y * y; }
            if (b % 100 < 20) continue; /* let filters settle after each change */
            lev[seg][nl[seg]++] = (float)(10 * log10(e / (n > 0 ? n : 1) + 1e-12));
        }
        /* CNR in the 12 kHz channel: carrier power vs noise power in 12k of 2.048M */
        double cnr = A > 0 ? 10 * log10((A * A) / (2 * nsig * nsig * 12000.0 / RATE)) : -99;
        printf("A=%5.1f | %6.1f |", A, cnr);
        for (int s = 0; s < 3; s++) {
            float *v = lev[s];
            int m = nl[s];
            for (int i = 1; i < m; i++) for (int j = i; j > 0 && v[j] < v[j - 1]; j--) { float x = v[j]; v[j] = v[j - 1]; v[j - 1] = x; }
            printf(" %6.1f %6.1f %6.1f |", v[0], v[m / 2], v[m - 1]);
        }
        printf("\n");
        rdsp_destroy(d);
        free(iq);
    }
    return 0;
}
