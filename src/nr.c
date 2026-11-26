/* Noise filter: spectral noise reduction (see nr.h).
 *
 * Frames of N samples overlap by half (sqrt-Hann window on both the analysis
 * and the synthesis side, so the overlapped windows add up to exactly 1).
 * Per frequency bin:
 *   - the noise floor is learned from the smoothed bin power: it follows the
 *     power down quickly and creeps up slowly (about 3 dB/s), so speech and
 *     tones (which come and go) don't count as noise, but a rising band noise
 *     is learned within a few seconds;
 *   - the gain is a Wiener gain with "decision-directed" SNR smoothing, which
 *     keeps the leftover noise smooth instead of twittery ("musical noise");
 *   - the level sets how hard the noise is pushed down: how much the learned
 *     noise is over-estimated (beta) and the lowest gain allowed (floor).
 * Level 0 = off. */
#include "nr.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NMAX 1024

/* level:            off  1     2     3     4     5 */
static const float beta_tab[NR_LEVELS] = { 0, 1.0f, 1.4f, 2.0f, 2.8f, 4.0f };
static const float floor_tab[NR_LEVELS] = { 1, 0.40f, 0.25f, 0.16f, 0.10f, 0.06f }; /* -8 .. -24 dB */
static const char *name_tab[NR_LEVELS] = { "off", "light", "light+", "medium", "strong", "very strong" };

struct nr {
    int n, hop;      /* frame length, hop (= n/2); 0 = not set up yet */
    double rate;
    long frames;     /* frames since reset */
    int pos;         /* position inside the current hop */
    volatile int reset_req;
    float win[NMAX];
    float in[NMAX];   /* last n input samples */
    float inq[NMAX];  /* new input for the current hop */
    float outq[NMAX]; /* output for the current hop */
    float ola[NMAX];  /* overlap-add accumulator */
    float re[NMAX], im[NMAX];
    float cosv[NMAX / 2], sinv[NMAX / 2];
    float ps[NMAX / 2 + 1];    /* smoothed bin power */
    float noise[NMAX / 2 + 1]; /* learned noise power */
    float gprev[NMAX / 2 + 1], pprev[NMAX / 2 + 1];
    float g[NMAX / 2 + 1];
};

nr *nr_new(void) { return calloc(1, sizeof(nr)); }
void nr_free(nr *z) { free(z); }
void nr_reset(nr *z) { if (z) z->reset_req = 1; }

const char *nr_level_name(int level)
{
    if (level < 0 || level >= NR_LEVELS) return "";
    return name_tab[level];
}

static void clear_state(nr *z)
{
    z->frames = 0;
    z->pos = 0;
    memset(z->in, 0, sizeof z->in);
    memset(z->inq, 0, sizeof z->inq);
    memset(z->outq, 0, sizeof z->outq);
    memset(z->ola, 0, sizeof z->ola);
    memset(z->ps, 0, sizeof z->ps);
    memset(z->noise, 0, sizeof z->noise);
    memset(z->gprev, 0, sizeof z->gprev);
    memset(z->pprev, 0, sizeof z->pprev);
}

static void setup(nr *z, double rate)
{
    /* about 21 ms frames at any rate: 256 @ 12 kHz, 512 @ 24 kHz, 1024 @ 48 kHz */
    int n = rate <= 16000 ? 256 : rate <= 32000 ? 512 : 1024;
    z->n = n;
    z->hop = n / 2;
    z->rate = rate;
    for (int i = 0; i < n; i++) z->win[i] = (float)sqrt(0.5 - 0.5 * cos(2 * M_PI * i / n));
    for (int i = 0; i < n / 2; i++) {
        z->cosv[i] = (float)cos(2 * M_PI * i / n);
        z->sinv[i] = (float)sin(2 * M_PI * i / n);
    }
    clear_state(z);
}

/* In-place radix-2 complex FFT; inverse = 1 for the inverse (unscaled). */
static void fft(nr *z, float *re, float *im, int inverse)
{
    int n = z->n;
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1, stride = n / len;
        for (int i = 0; i < n; i += len) {
            for (int k = 0; k < half; k++) {
                float wr = z->cosv[k * stride], wi = inverse ? z->sinv[k * stride] : -z->sinv[k * stride];
                int a = i + k, b = a + half;
                float xr = re[b] * wr - im[b] * wi;
                float xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
            }
        }
    }
}

static void process_frame(nr *z, int level)
{
    int n = z->n, hop = z->hop, nb = n / 2 + 1;
    memmove(z->in, z->in + hop, sizeof(float) * (size_t)(n - hop));
    memcpy(z->in + n - hop, z->inq, sizeof(float) * (size_t)hop);
    for (int i = 0; i < n; i++) {
        z->re[i] = z->in[i] * z->win[i];
        z->im[i] = 0;
    }
    fft(z, z->re, z->im, 0);

    float dt = (float)(hop / z->rate);
    float rise = powf(10.0f, 0.3f * dt); /* noise estimate may rise ~3 dB/s */
    float beta = beta_tab[level], gmin = floor_tab[level];
    for (int k = 0; k < nb; k++) {
        float p = z->re[k] * z->re[k] + z->im[k] * z->im[k];
        z->ps[k] = z->frames ? 0.7f * z->ps[k] + 0.3f * p : p;
        float ps = z->ps[k];
        if (z->frames < 20) /* start: average the first ~0.2 s */
            z->noise[k] += (ps - z->noise[k]) / (float)(z->frames + 1);
        else if (ps < z->noise[k])
            z->noise[k] = 0.85f * z->noise[k] + 0.15f * ps;
        else
            z->noise[k] *= rise;
        float nz = beta * z->noise[k] + 1e-3f;
        float post = p / nz;
        float prior = 0.98f * z->gprev[k] * z->gprev[k] * z->pprev[k] / nz +
                      0.02f * (post > 1 ? post - 1 : 0);
        float g = prior / (1 + prior);
        if (g < gmin) g = gmin;
        z->g[k] = g;
        z->gprev[k] = g;
        z->pprev[k] = p;
    }
    /* a little smoothing across frequency also tames isolated noise blips */
    for (int k = 0; k < nb; k++) {
        float a = z->g[k > 0 ? k - 1 : k], b = z->g[k], c = z->g[k < nb - 1 ? k + 1 : k];
        float g = 0.25f * a + 0.5f * b + 0.25f * c;
        if (g < b && b > 0.5f) g = b; /* never blur a strong bin down */
        z->re[k] *= g; z->im[k] *= g;
        if (k > 0 && k < n / 2) { z->re[n - k] *= g; z->im[n - k] *= g; }
    }
    z->frames++;

    fft(z, z->re, z->im, 1);
    float sc = 1.0f / n;
    for (int i = 0; i < n; i++) z->ola[i] += z->re[i] * sc * z->win[i];
    memcpy(z->outq, z->ola, sizeof(float) * (size_t)hop);
    memmove(z->ola, z->ola + hop, sizeof(float) * (size_t)(n - hop));
    memset(z->ola + n - hop, 0, sizeof(float) * (size_t)hop);
}

void nr_process(nr *z, int16_t *s, int n, double rate, int level)
{
    if (!z) return;
    if (level <= 0 || level >= NR_LEVELS) {
        z->n = 0; /* start fresh when switched on again */
        return;
    }
    if (!z->n || fabs(rate - z->rate) > 1 || rate <= 0) {
        if (rate <= 0) return;
        setup(z, rate);
    }
    if (z->reset_req) {
        z->reset_req = 0;
        z->frames = 0; /* keep the audio flowing, just relearn the noise */
    }
    for (int i = 0; i < n; i++) {
        float x = s[i];
        float y = z->outq[z->pos];
        z->inq[z->pos] = x;
        if (y > 32767) y = 32767;
        if (y < -32768) y = -32768;
        s[i] = (int16_t)lrintf(y);
        if (++z->pos == z->hop) {
            process_frame(z, level);
            z->pos = 0;
        }
    }
}
