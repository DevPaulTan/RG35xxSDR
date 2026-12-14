/* Offline test of src/dsp.c with a recorded .cu8 file (rtl_sdr format).
 *   iq_test file.cu8 rate offset_hz mode out.wav [wf.bmp] [lo hi]
 * mode: am sam lsb usb cw nfm wfm. Prints CPU time per second of signal (the device
 * build of this tool is the CPU budget test). */
#include "../src/dsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void put32(FILE *f, unsigned v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, unsigned v) { fputc(v, f); fputc(v >> 8, f); }

static void wav_header(FILE *f, int rate, unsigned samples)
{
    fwrite("RIFF", 1, 4, f); put32(f, 36 + samples * 2); fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16); put16(f, 1); put16(f, 1); put32(f, rate); put32(f, rate * 2); put16(f, 2); put16(f, 16);
    fwrite("data", 1, 4, f); put32(f, samples * 2);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr, "usage: %s file.cu8 rate offset_hz mode out.wav [wf.bmp] [lo hi]\n", argv[0]);
        return 1;
    }
    const char *names[] = { "am", "sam", "lsb", "usb", "cw", "nfm", "wfm" };
    int defs[][2] = { { -4900, 4900 }, { -4900, 4900 }, { -2700, -300 }, { 300, 2700 }, { 250, 750 }, { -6000, 6000 }, { -100000, 100000 } };
    int rate = atoi(argv[2]), mode = -1;
    double off = atof(argv[3]);
    for (int i = 0; i < 7; i++) if (!strcmp(argv[4], names[i])) mode = i;
    if (mode < 0) { fprintf(stderr, "bad mode\n"); return 1; }
    int lo = defs[mode][0], hi = defs[mode][1];
    if (argc >= 9) { lo = atoi(argv[7]); hi = atoi(argv[8]); }
    /* "noise:SECONDS" instead of a file = random samples (CPU benchmark without a recording) */
    int noise_secs = !strncmp(argv[1], "noise:", 6) ? atoi(argv[1] + 6) : 0;
    FILE *in = noise_secs ? NULL : fopen(argv[1], "rb");
    FILE *out = fopen(argv[5], "wb");
    if ((!in && !noise_secs) || !out) { perror("open"); return 1; }
    rdsp *d = rdsp_create(rate);
    if (!d) { fprintf(stderr, "rate must be 256k * 2^k\n"); return 1; }
    const int NFFT = 1024;
    rdsp_wf_config(d, NFFT, 25);
    rdsp_tune(d, off, (rd_mode)mode, lo, hi);
    wav_header(out, RDSP_AUDIO_RATE, 0);

    int blk = rate / 50; /* 20 ms, like a USB transfer */
    uint8_t *buf = malloc(blk * 2);
    int16_t *au = malloc(sizeof(int16_t) * blk);
    float *line = malloc(sizeof(float) * NFFT);
    int maxl = 4000, nl = 0;
    float *wf = malloc(sizeof(float) * NFFT * maxl);
    unsigned total = 0;
    long pairs = 0;
    double cpu = 0, lvl_sum = 0, lvl_max = -200;
    int lvl_n = 0;
    size_t got;
    unsigned rs = 12345;
    for (;;) {
        if (noise_secs) {
            if (pairs >= (long)noise_secs * rate) break;
            for (int i = 0; i < blk * 2; i++) { rs = rs * 1103515245u + 12345u; buf[i] = (uint8_t)(112 + ((rs >> 16) & 31)); }
            got = blk;
        } else if ((got = fread(buf, 2, blk, in)) == 0) break;
        double t0 = now();
        int n = rdsp_process(d, buf, (int)got, au, blk);
        int newl = rdsp_wf_get(d, line, NFFT);
        cpu += now() - t0;
        fwrite(au, 2, n, out);
        total += n;
        pairs += got;
        if (newl && nl < maxl) memcpy(wf + (size_t)nl++ * NFFT, line, sizeof(float) * NFFT);
        float lv = rdsp_level_db(d);
        lvl_sum += lv; lvl_n++;
        if (lv > lvl_max) lvl_max = lv;
    }
    fseek(out, 0, SEEK_SET);
    wav_header(out, RDSP_AUDIO_RATE, total);
    fclose(out);
    double secs = (double)pairs / rate;
    printf("signal %.1f s, audio %u samples (%.1f s), cpu %.3f s = %.1f%% of one core\n",
           secs, total, total / (double)RDSP_AUDIO_RATE, cpu, 100 * cpu / secs);
    printf("channel level avg %.1f dBFS, max %.1f dBFS; waterfall lines %d\n", lvl_sum / lvl_n, lvl_max, nl);

    if (argc >= 7 && nl > 0) {
        /* waterfall image: one row per line, colour = dB over [floor, floor+50] */
        float *srt = malloc(sizeof(float) * NFFT);
        memcpy(srt, wf, sizeof(float) * NFFT);
        double fl = 0;
        for (int i = 0; i < NFFT; i++) fl += srt[i];
        fl /= NFFT;
        free(srt);
        int W = NFFT, H = nl, stride = (W * 3 + 3) & ~3;
        FILE *b = fopen(argv[6], "wb");
        fwrite("BM", 1, 2, b); put32(b, 54 + stride * H); put32(b, 0); put32(b, 54);
        put32(b, 40); put32(b, W); put32(b, -H); put16(b, 1); put16(b, 24); put32(b, 0);
        put32(b, stride * H); put32(b, 2835); put32(b, 2835); put32(b, 0); put32(b, 0);
        unsigned char *row = calloc(stride, 1);
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                float v = (wf[(size_t)y * NFFT + x] - (float)fl + 5) / 45.0f;
                if (v < 0) v = 0;
                if (v > 1) v = 1;
                unsigned char r = (unsigned char)(255 * (v > 0.5f ? 1 : v * 2)), g = (unsigned char)(255 * (v > 0.5f ? (v - 0.5f) * 2 : 0)),
                              bl = (unsigned char)(255 * (v < 0.5f ? 0.3f + v : 1 - v));
                row[x * 3] = bl; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
            }
            fwrite(row, 1, stride, b);
        }
        fclose(b);
        printf("waterfall mean %.1f dBFS -> %s (%dx%d)\n", fl, argv[6], W, H);
    }
    rdsp_destroy(d);
    return 0;
}
