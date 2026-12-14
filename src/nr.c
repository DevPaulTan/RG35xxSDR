/* Noise filter: spectral noise reduction (see nr.h).
 *
 * Frames of N samples (~43 ms) overlap by 75 % (sqrt-Hann window on both the
 * analysis and the synthesis side; four overlapped windows add up to 2, so the
 * output is scaled by 1/2). Per frequency bin:
 *   - the noise is learned with the "speech presence probability" method
 *     (Gerkmann & Hendriks 2012): each frame, how likely the bin holds a
 *     signal decides how much of it counts as noise. It needs no bias fixes and
 *     follows falling noise at once. Rising noise is learned at up to 6 dB/s,
 *     so a held music note or a steady tone (AM music, carriers) is not taken
 *     as noise within a few seconds;
 *   - the gain is the log-spectral amplitude estimator (Ephraim & Malah 1985)
 *     with "decision-directed" SNR smoothing: it leaves the remaining noise
 *     smooth and steady instead of twittery or robotic ("musical noise");
 *   - the level sets how far noise is turned down (-6 .. -18 dB). The floor is
 *     kept moderate on purpose: cutting deeper carves the gaps between voice
 *     harmonics out and makes voices sound robotic.
 * Level 0 = off. */
#include "nr.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NMAX 2048
#define INIT_FRAMES 8 /* ~85 ms: first noise estimate */

/* level:                      off  1      2      3      4      5 */
static const float floor_db[NR_LEVELS] = { 0, -6.0f, -9.0f, -12.0f, -15.0f, -18.0f };
static const float over_tab[NR_LEVELS] = { 1, 1.00f, 1.00f, 1.10f, 1.25f, 1.40f }; /* noise over-estimate in the gain */
static const char *name_tab[NR_LEVELS] = { "off", "light", "light+", "medium", "strong", "very strong" };

struct nr {
    int n, hop;      /* frame length, hop (= n/4); 0 = not set up yet */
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
    float noise[NMAX / 2 + 1]; /* learned noise power */
    float pbar[NMAX / 2 + 1];  /* smoothed signal presence probability */
    float gprev[NMAX / 2 + 1], pprev[NMAX / 2 + 1];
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
    memset(z->noise, 0, sizeof z->noise);
    memset(z->pbar, 0, sizeof z->pbar);
    memset(z->gprev, 0, sizeof z->gprev);
    memset(z->pprev, 0, sizeof z->pprev);
}

static void setup(nr *z, double rate)
{
    /* about 43 ms frames at any rate: 512 @ 12 kHz, 1024 @ 24 kHz, 2048 @ 48 kHz */
    int n = rate <= 16000 ? 512 : rate <= 32000 ? 1024 : 2048;
    z->n = n;
    z->hop = n / 4;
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

/* exponential integral E1(x), x > 0 (Abramowitz & Stegun 5.1.11 / 5.1.56) */
static float expint1(float x)
{
    if (x < 1e-7f) x = 1e-7f;
    if (x < 1.0f)
        return -0.5772157f - logf(x) + x * (1.0f - x * (0.25f - x * (1.0f / 18.0f - x * (1.0f / 96.0f - x / 600.0f))));
    float num = x * x + 2.334733f * x + 0.250621f;
    float den = x * x + 3.330657f * x + 1.681534f;
    return expf(-x) / x * num / den;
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
    float rise = powf(10.0f, 0.6f * dt);           /* learned noise rises at most 6 dB/s */
    float gmin = powf(10.0f, floor_db[level] / 20.0f);
    float over = over_tab[level];
    const float xi_h1 = 31.62f;                     /* SPP: typical SNR of a signal, 15 dB */
    const float c1 = 1.0f + xi_h1, c2 = xi_h1 / (1.0f + xi_h1);
    const float alpha = 0.98f, xi_min = 0.003162f;  /* decision-directed smoothing, -25 dB */
    const float tiny = 1e-3f;
    for (int k = 0; k < nb; k++) {
        float p = z->re[k] * z->re[k] + z->im[k] * z->im[k];
        float g = 1.0f;
        if (z->frames < INIT_FRAMES) { /* start: average the first frames as noise, pass the audio */
            z->noise[k] += (p - z->noise[k]) / (float)(z->frames + 1);
            z->pbar[k] = 0;
        } else {
            /* noise: speech presence probability */
            float lam = z->noise[k] + tiny;
            float e = p / lam * c2;
            if (e > 60.0f) e = 60.0f;
            float P = 1.0f / (1.0f + c1 * expf(-e));
            z->pbar[k] = 0.9f * z->pbar[k] + 0.1f * P;
            /* a bin that has held a signal for a while: either the noise really
             * went up, or it is a held note / steady tone. Let the noise follow
             * it, but slowly (6 dB/s), so music isn't learned as noise. */
            int held = z->pbar[k] > 0.99f && P > 0.99f;
            if (held) P = 0.99f;
            float nl = 0.8f * z->noise[k] + 0.2f * ((1.0f - P) * p + P * z->noise[k]);
            if (held && nl > z->noise[k] * rise) nl = z->noise[k] * rise;
            if (nl < 1.0f) nl = 1.0f; /* never collapse to zero (digital silence) */
            z->noise[k] = nl;

            /* gain: log-spectral amplitude estimator */
            float lg = over * z->noise[k] + tiny;
            float post = p / lg;
            float prior = alpha * z->gprev[k] * z->gprev[k] * z->pprev[k] / lg +
                          (1.0f - alpha) * (post > 1.0f ? post - 1.0f : 0.0f);
            if (prior < xi_min) prior = xi_min;
            float r = prior / (1.0f + prior);
            g = r * expf(0.5f * expint1(r * post));
            if (g > 1.0f) g = 1.0f;
            if (g < gmin) g = gmin;
        }
        z->gprev[k] = g;
        z->pprev[k] = p;
        z->re[k] *= g; z->im[k] *= g;
        if (k > 0 && k < n / 2) { z->re[n - k] *= g; z->im[n - k] *= g; }
    }
    z->frames++;

    fft(z, z->re, z->im, 1);
    float sc = 0.5f / n; /* 1/n for the FFT, 1/2 for the 75 % window overlap */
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
