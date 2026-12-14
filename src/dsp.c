/* Radio DSP for a local RTL-SDR (see dsp.h). Plain C, no dependencies. */
#include "dsp.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CHUNK 16384          /* input pairs handled per inner pass */
#define MID_RATE 256000      /* after the halfband cascade */
#define AUD_RATE RDSP_AUDIO_RATE
#define MAX_HB 4
#define NARROW_TAPS 128      /* 256k -> 32k lowpass (pass +-12 kHz, stop >= 20 kHz) */
#define CHAN_TAPS 255        /* channel filter at 32 kHz */
#define WFM_TAPS 96          /* 256k -> 32k audio lowpass (15 kHz) */

typedef struct { float i, q; } cf;

/* ---------------- filter design ---------------- */

static double bessel_i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 40; k++) {
        t *= (x / (2 * k)) * (x / (2 * k));
        s += t;
        if (t < s * 1e-12) break;
    }
    return s;
}

/* windowed-sinc lowpass, cutoff fc in cycles/sample, unity DC gain */
static void design_lp(float *h, int n, double fc, double beta)
{
    double sum = 0, c = (n - 1) / 2.0, i0b = bessel_i0(beta);
    double *t = malloc(sizeof(double) * n);
    for (int k = 0; k < n; k++) {
        double m = k - c;
        double v = fabs(m) < 1e-9 ? 2 * fc : sin(2 * M_PI * fc * m) / (M_PI * m);
        double r = n > 1 ? 2.0 * k / (n - 1) - 1 : 0;
        v *= bessel_i0(beta * sqrt(fmax(0, 1 - r * r))) / i0b;
        t[k] = v;
        sum += v;
    }
    for (int k = 0; k < n; k++) h[k] = (float)(t[k] / sum);
    free(t);
}

/* ---------------- halfband decimator (/2) ---------------- */

typedef struct {
    int L, m;          /* taps = 4m - 1 */
    float h[16];       /* coefficient for offsets +-1, +-3, ... */
    cf *dl;            /* 2L delay line (written twice so a window is contiguous) */
    int pos, ph;
} hb;

static void hb_init(hb *f, int L)
{
    float *t = malloc(sizeof(float) * L);
    f->L = L;
    f->m = (L + 1) / 4;
    design_lp(t, L, 0.25, 7.0);
    int c = L / 2;
    /* force the exact halfband shape: centre 0.5, even offsets 0 */
    double s = 0;
    for (int k = 0; k < f->m; k++) s += 2 * t[c + 2 * k + 1];
    for (int k = 0; k < f->m; k++) f->h[k] = (float)(t[c + 2 * k + 1] * 0.5 / s);
    free(t);
    f->dl = calloc(2 * L, sizeof(cf));
    f->pos = f->ph = 0;
}

static int hb_run(hb *f, const cf *in, int n, cf *out)
{
    int L = f->L, c = L / 2, no = 0;
    for (int k = 0; k < n; k++) {
        f->dl[f->pos] = f->dl[f->pos + L] = in[k];
        if (++f->pos == L) f->pos = 0;
        if (++f->ph & 1) continue;
        const cf *w = f->dl + f->pos; /* oldest .. newest */
        float yi = 0.5f * w[c].i, yq = 0.5f * w[c].q;
        for (int j = 0; j < f->m; j++) {
            int o = 2 * j + 1;
            yi += f->h[j] * (w[c - o].i + w[c + o].i);
            yq += f->h[j] * (w[c - o].q + w[c + o].q);
        }
        out[no].i = yi;
        out[no].q = yq;
        no++;
    }
    return no;
}

/* ---------------- FIR decimators ---------------- */

typedef struct { int L, D, ph, pos; float *h; cf *dl; } cdec;   /* complex in, real taps */
typedef struct { int L, D, ph, pos; float *h; float *dl; } rdec; /* real in, real taps */

static void cdec_init(cdec *f, int L, int D, double fc, double beta)
{
    f->L = L; f->D = D; f->ph = f->pos = 0;
    f->h = malloc(sizeof(float) * L);
    design_lp(f->h, L, fc, beta);
    f->dl = calloc(2 * L, sizeof(cf));
}

static int cdec_run(cdec *f, const cf *in, int n, cf *out)
{
    int L = f->L, no = 0;
    for (int k = 0; k < n; k++) {
        f->dl[f->pos] = f->dl[f->pos + L] = in[k];
        if (++f->pos == L) f->pos = 0;
        if (++f->ph < f->D) continue;
        f->ph = 0;
        const cf *w = f->dl + f->pos;
        float yi = 0, yq = 0;
        for (int j = 0; j < L; j++) { yi += f->h[j] * w[j].i; yq += f->h[j] * w[j].q; }
        out[no].i = yi;
        out[no].q = yq;
        no++;
    }
    return no;
}

static void rdec_init(rdec *f, int L, int D, double fc, double beta)
{
    f->L = L; f->D = D; f->ph = f->pos = 0;
    f->h = malloc(sizeof(float) * L);
    design_lp(f->h, L, fc, beta);
    f->dl = calloc(2 * L, sizeof(float));
}

static int rdec_run(rdec *f, const float *in, int n, float *out)
{
    int L = f->L, no = 0;
    for (int k = 0; k < n; k++) {
        f->dl[f->pos] = f->dl[f->pos + L] = in[k];
        if (++f->pos == L) f->pos = 0;
        if (++f->ph < f->D) continue;
        f->ph = 0;
        const float *w = f->dl + f->pos;
        float y = 0;
        for (int j = 0; j < L; j++) y += f->h[j] * w[j];
        out[no++] = y;
    }
    return no;
}

/* ---------------- fractional resampler (any rate -> MID_RATE) ----------------
 * polyphase: a long lowpass prototype at P times the input rate, of which each output
 * sample uses the RS_N taps of the nearest phase. Used after the halfbands when the
 * dongle's rate is not 256k * 2^k (0.25 / 1.536 / 1.792 / 1.92 / 2.16 / 2.4 MHz). */
#define RS_P 128
#define RS_N 24

typedef struct {
    int on;
    double step;       /* input samples per output sample */
    double t;          /* position of the next output, in input samples past the window start */
    float *h;          /* RS_P phases x RS_N taps */
    cf dl[2 * RS_N];   /* the last RS_N inputs, written twice */
    int pos;
} rsmp;

static void rs_init(rsmp *f, double in_rate, double out_rate)
{
    f->on = fabs(in_rate - out_rate) > 0.5;
    if (!f->on) return;
    f->step = in_rate / out_rate;
    f->t = 0;
    f->pos = 0;
    int L = RS_P * RS_N;
    float *p = malloc(sizeof(float) * L);
    /* passes +-115 kHz (WFM's +-100 kHz) and stops by the 128 kHz output Nyquist */
    double fc = fmin(115000.0, 0.46 * fmin(in_rate, out_rate)) / (in_rate * RS_P);
    design_lp(p, L, fc, 7.0);
    f->h = malloc(sizeof(float) * L);
    /* phase ph, tap j = prototype[j * P + ph] (scaled back to unity gain per phase) */
    for (int ph = 0; ph < RS_P; ph++)
        for (int j = 0; j < RS_N; j++) f->h[ph * RS_N + j] = p[j * RS_P + (RS_P - 1 - ph)] * RS_P;
    free(p);
}

static int rs_run(rsmp *f, const cf *in, int n, cf *out)
{
    int no = 0;
    for (int k = 0; k < n; k++) {
        f->dl[f->pos] = f->dl[f->pos + RS_N] = in[k];
        if (++f->pos == RS_N) f->pos = 0;
        f->t -= 1.0; /* the window moved one input on */
        while (f->t < 0) {
            /* output lies between the newest input and the one before: fraction 0..1 */
            double fr = f->t + 1.0;
            int ph = (int)(fr * RS_P);
            if (ph >= RS_P) ph = RS_P - 1;
            const float *h = f->h + ph * RS_N;
            const cf *w = f->dl + f->pos; /* oldest .. newest */
            float yi = 0, yq = 0;
            for (int j = 0; j < RS_N; j++) { yi += h[j] * w[j].i; yq += h[j] * w[j].q; }
            out[no].i = yi;
            out[no].q = yq;
            no++;
            f->t += f->step;
        }
    }
    return no;
}

/* ---------------- FFT (radix 2, in place) ---------------- */

typedef struct { int n; int *rev; cf *tw; } fftp;

static void fft_init(fftp *p, int n)
{
    p->n = n;
    p->rev = malloc(sizeof(int) * n);
    p->tw = malloc(sizeof(cf) * n / 2);
    int bits = 0;
    while ((1 << bits) < n) bits++;
    for (int i = 0; i < n; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        p->rev[i] = r;
    }
    for (int i = 0; i < n / 2; i++) {
        p->tw[i].i = (float)cos(-2 * M_PI * i / n);
        p->tw[i].q = (float)sin(-2 * M_PI * i / n);
    }
}

static void fft_free(fftp *p) { free(p->rev); free(p->tw); p->rev = NULL; p->tw = NULL; }

static void fft_run(fftp *p, cf *x)
{
    int n = p->n;
    for (int i = 0; i < n; i++) {
        int r = p->rev[i];
        if (r > i) { cf t = x[i]; x[i] = x[r]; x[r] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int half = len / 2, step = n / len;
        for (int s = 0; s < n; s += len) {
            for (int k = 0; k < half; k++) {
                cf w = p->tw[k * step], *a = &x[s + k], *b = &x[s + k + half];
                float ti = b->i * w.i - b->q * w.q, tq = b->i * w.q + b->q * w.i;
                b->i = a->i - ti; b->q = a->q - tq;
                a->i += ti; a->q += tq;
            }
        }
    }
}

/* ---------------- the engine ---------------- */

struct rdsp {
    int in_rate, nhb;
    float lut[256];
    float dc_i, dc_q;

    pthread_mutex_t mu;
    /* settings (written under mu by rdsp_tune, picked up by rdsp_process) */
    int gen, seen_gen;
    double offset_hz;
    rd_mode mode;
    int lo, hi, deemph_us;
    rd_mode run_mode;         /* copies used by the processing thread */
    int run_lo, run_hi;
    double wf_seen_lps;

    /* NCO */
    cf osc, rot;
    int osc_n;

    hb hbs[MAX_HB];
    rsmp rs;                  /* after the halfbands, when their output is not 256k */
    cdec narrow;             /* 256k -> 32k complex */
    rdec wfm_audio;           /* 256k -> 32k real */
    cf *chan_h;               /* channel filter taps at 32 kHz (complex) */
    cf *chan_dl;
    int chan_pos;

    /* FM stereo: 19 kHz pilot PLL at 256 kHz, L-R on 38 kHz (= twice the pilot phase) */
    rdec wfm_diff;            /* 256k -> 32k, the L-R channel (same filter as wfm_audio: same delay) */
    float *db;                /* L-R audio at 32k */
    double pll_ph, pll_w;     /* pilot phase / step (rad per 256k sample) */
    float pll_pd;             /* smoothed phase error */
    float pil_i, pil_q;       /* pilot amplitude estimate (in phase / quadrature) */
    int pil_cnt;              /* samples the lock condition has held (or failed) in a row */
    volatile int pilot;       /* 1 = locked to a stereo pilot */
    volatile int want_lr;     /* the app wants L,R output when there is a pilot */
    volatile int last_lr;     /* the last rdsp_process call wrote L,R frames */
    float deemph_y2;

    /* demod state */
    cf prev;                  /* discriminator */
    float deemph_y, deemph_a;
    float dcb_x, dcb_y;       /* AM DC block */
    float env, hang, agc_dec; /* AGC */
    float nfm_lp;
    double pow_acc;
    long pow_n;
    float level_db;

    /* buffers */
    cf *b1, *b2;
    float *rb;
    float *ab;

    /* waterfall */
    int wf_n, wf_fill, wf_skip, wf_hop, wf_avg, wf_cnt, wf_new;
    int wf_want_n;
    double wf_lps;
    fftp fft;
    float *wf_win, *wf_acc, *wf_line;
    cf *wf_buf;
    double wf_norm;
};

int rdsp_in_rate(rdsp *d) { return d->in_rate; }

static void chan_design(rdsp *d)
{
    /* complex band-pass lo..hi at 32 kHz: lowpass of half the width shifted to the centre */
    int lo = d->run_lo, hi = d->run_hi;
    if (hi <= lo) { lo = -3000; hi = 3000; }
    double bw = hi - lo, fc = (lo + hi) / 2.0;
    float lp[CHAN_TAPS];
    design_lp(lp, CHAN_TAPS, (bw / 2) / AUD_RATE, 6.0);
    int c = CHAN_TAPS / 2;
    /* the window runs oldest .. newest, so taps are time-reversed: g[j] = h[L-1-j] */
    for (int j = 0; j < CHAN_TAPS; j++) {
        double a = -2 * M_PI * fc / AUD_RATE * (j - c);
        d->chan_h[j].i = (float)(lp[j] * cos(a));
        d->chan_h[j].q = (float)(lp[j] * sin(a));
    }
}

static void wf_setup(rdsp *d)
{
    int n = d->wf_want_n;
    if (n != d->wf_n) {
        if (d->wf_n) fft_free(&d->fft);
        free(d->wf_win); free(d->wf_acc); free(d->wf_buf);
        fft_init(&d->fft, n);
        d->wf_win = malloc(sizeof(float) * n);
        d->wf_acc = calloc(n, sizeof(float));
        d->wf_buf = malloc(sizeof(cf) * n);
        pthread_mutex_lock(&d->mu);
        free(d->wf_line);
        d->wf_line = calloc(n, sizeof(float));
        d->wf_n = n;
        pthread_mutex_unlock(&d->mu);
        /* Blackman-Harris */
        double s = 0;
        for (int k = 0; k < n; k++) {
            double x = 2 * M_PI * k / (n - 1);
            d->wf_win[k] = (float)(0.35875 - 0.48829 * cos(x) + 0.14128 * cos(2 * x) - 0.01168 * cos(3 * x));
            s += d->wf_win[k];
        }
        d->wf_norm = s * s;
    }
    d->wf_avg = 4;
    double per_line = d->in_rate / (d->wf_lps > 0 ? d->wf_lps : 20);
    d->wf_hop = (int)(per_line / d->wf_avg);
    if (d->wf_hop < n) { d->wf_hop = n; d->wf_avg = (int)(per_line / n); if (d->wf_avg < 1) d->wf_avg = 1; }
    d->wf_fill = d->wf_cnt = 0;
    d->wf_skip = 0;
    memset(d->wf_acc, 0, sizeof(float) * n);
}

rdsp *rdsp_create(int in_rate)
{
    /* (from 32 kHz: a narrow SpyServer stream is resampled up to MID_RATE; rdsp_process then
     * takes smaller pieces so the 2 * CHUNK buffers hold the result. Below ~200 kHz WFM loses
     * its outer edges, below ~130 kHz WFM does not work) */
    if (in_rate < 32000 || in_rate > 3200000) return NULL;
    /* halve while the result stays >= 256k, then resample the rest of the way (if any) */
    int k = 0;
    while (k < MAX_HB && in_rate / (2 << k) >= MID_RATE) k++;
    rdsp *d = calloc(1, sizeof *d);
    d->in_rate = in_rate;
    d->nhb = k;
    pthread_mutex_init(&d->mu, NULL);
    for (int i = 0; i < 256; i++) d->lut[i] = (i - 127.4f) / 128.0f;
    /* the last halfband (-> 256k or a bit more) protects +-90 kHz for WFM: 31 taps; earlier ones 15 */
    for (int i = 0; i < k; i++) hb_init(&d->hbs[i], i == k - 1 ? 31 : 15);
    rs_init(&d->rs, (double)in_rate / (1 << k), MID_RATE);
    cdec_init(&d->narrow, NARROW_TAPS, MID_RATE / AUD_RATE, 16000.0 / MID_RATE, 6.0);
    rdec_init(&d->wfm_audio, WFM_TAPS, MID_RATE / AUD_RATE, 15500.0 / MID_RATE, 6.0);
    rdec_init(&d->wfm_diff, WFM_TAPS, MID_RATE / AUD_RATE, 15500.0 / MID_RATE, 6.0);
    d->db = malloc(sizeof(float) * CHUNK);
    d->pll_w = 2 * M_PI * 19000.0 / MID_RATE;
    d->chan_h = calloc(CHAN_TAPS, sizeof(cf));
    d->chan_dl = calloc(2 * CHAN_TAPS, sizeof(cf));
    /* twice CHUNK: the resampler adds a few % when it upsamples (0.25 MHz) */
    d->b1 = malloc(sizeof(cf) * 2 * CHUNK);
    d->b2 = malloc(sizeof(cf) * 2 * CHUNK);
    /* fm + the stereo L-R channel; each up to 2 * CHUNK (the 0.25 MHz resampler makes a
     * little more than it takes - the old CHUNK-sized rb could overrun there) */
    d->rb = malloc(sizeof(float) * 4 * CHUNK);
    d->ab = malloc(sizeof(float) * CHUNK);
    d->mode = RD_AM;
    d->lo = -4900;
    d->hi = 4900;
    d->deemph_us = 75;
    d->gen = 1;
    d->osc.i = 1;
    d->rot.i = 1;
    d->level_db = -120;
    d->agc_dec = expf(-1.0f / (AUD_RATE * 0.4f));
    d->wf_want_n = 2048;
    d->wf_lps = 20;
    wf_setup(d);
    return d;
}

void rdsp_destroy(rdsp *d)
{
    if (!d) return;
    for (int i = 0; i < d->nhb; i++) free(d->hbs[i].dl);
    if (d->rs.on) free(d->rs.h);
    free(d->narrow.h); free(d->narrow.dl);
    free(d->wfm_audio.h); free(d->wfm_audio.dl);
    free(d->wfm_diff.h); free(d->wfm_diff.dl); free(d->db);
    free(d->chan_h); free(d->chan_dl);
    free(d->b1); free(d->b2); free(d->rb); free(d->ab);
    if (d->wf_n) fft_free(&d->fft);
    free(d->wf_win); free(d->wf_acc); free(d->wf_buf); free(d->wf_line);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

void rdsp_tune(rdsp *d, double offset_hz, rd_mode mode, int lo, int hi)
{
    pthread_mutex_lock(&d->mu);
    if (offset_hz != d->offset_hz || mode != d->mode || lo != d->lo || hi != d->hi) {
        d->offset_hz = offset_hz;
        d->mode = mode;
        d->lo = lo;
        d->hi = hi;
        d->gen++;
    }
    pthread_mutex_unlock(&d->mu);
}

void rdsp_set_deemph(rdsp *d, int usec)
{
    pthread_mutex_lock(&d->mu);
    if (usec != d->deemph_us) { d->deemph_us = usec; d->gen++; }
    pthread_mutex_unlock(&d->mu);
}

void rdsp_wf_config(rdsp *d, int nfft, double lines_per_sec)
{
    if (nfft < 256) nfft = 256;
    if (nfft > 8192) nfft = 8192;
    int p = 256;
    while (p < nfft) p <<= 1;
    pthread_mutex_lock(&d->mu);
    d->wf_want_n = p;
    d->wf_lps = lines_per_sec;
    d->gen++;
    pthread_mutex_unlock(&d->mu);
}

int rdsp_wf_get(rdsp *d, float *db, int nfft)
{
    int r = 0;
    pthread_mutex_lock(&d->mu);
    if (d->wf_line && nfft == d->wf_n) {
        memcpy(db, d->wf_line, sizeof(float) * nfft);
        r = d->wf_new;
        d->wf_new = 0;
    }
    pthread_mutex_unlock(&d->mu);
    return r;
}

float rdsp_level_db(rdsp *d) { return d->level_db; }

void rdsp_spectrum(const uint8_t *iq, int pairs, int nfft, float *db)
{
    int nb = pairs / nfft;
    if (nb < 1) { for (int j = 0; j < nfft; j++) db[j] = -150; return; }
    fftp p;
    fft_init(&p, nfft);
    float *win = malloc(sizeof(float) * nfft), *acc = calloc(nfft, sizeof(float));
    cf *x = malloc(sizeof(cf) * nfft);
    double ws = 0;
    for (int k = 0; k < nfft; k++) {
        double a = 2 * M_PI * k / (nfft - 1);
        win[k] = (float)(0.35875 - 0.48829 * cos(a) + 0.14128 * cos(2 * a) - 0.01168 * cos(3 * a));
        ws += win[k];
    }
    double mi = 0, mq = 0; /* DC of the whole capture */
    for (int k = 0; k < nb * nfft; k++) { mi += iq[2 * k]; mq += iq[2 * k + 1]; }
    mi /= nb * nfft;
    mq /= nb * nfft;
    for (int b = 0; b < nb; b++) {
        const uint8_t *s = iq + 2 * (size_t)b * nfft;
        for (int k = 0; k < nfft; k++) {
            x[k].i = (float)((s[2 * k] - mi) / 128.0) * win[k];
            x[k].q = (float)((s[2 * k + 1] - mq) / 128.0) * win[k];
        }
        fft_run(&p, x);
        for (int k = 0; k < nfft; k++) acc[k] += x[k].i * x[k].i + x[k].q * x[k].q;
    }
    double sc = 1.0 / (ws * ws * nb);
    for (int j = 0; j < nfft; j++) db[j] = 10.0f * log10f((float)(acc[(j + nfft / 2) & (nfft - 1)] * sc) + 1e-20f);
    fft_free(&p);
    free(win); free(acc); free(x);
}

static void apply_settings(rdsp *d)
{
    pthread_mutex_lock(&d->mu);
    int g = d->gen;
    double off = d->offset_hz;
    int wf_change = d->wf_want_n != d->wf_n || d->wf_lps != d->wf_seen_lps;
    d->run_mode = d->mode;
    d->run_lo = d->lo;
    d->run_hi = d->hi;
    int us = d->deemph_us;
    d->wf_seen_lps = d->wf_lps;
    pthread_mutex_unlock(&d->mu);
    if (g == d->seen_gen) return;
    d->seen_gen = g;
    double w = -2 * M_PI * off / d->in_rate;
    d->rot.i = (float)cos(w);
    d->rot.q = (float)sin(w);
    chan_design(d);
    d->deemph_a = 1.0f - expf(-1.0f / (AUD_RATE * us * 1e-6f));
    if (wf_change) wf_setup(d); /* only then: retuning must not restart the line average */
}

static void wf_feed(rdsp *d, const cf *x, int n)
{
    int i = 0, N = d->wf_n;
    while (i < n) {
        if (d->wf_skip > 0) {
            int k = n - i < d->wf_skip ? n - i : d->wf_skip;
            d->wf_skip -= k;
            i += k;
            continue;
        }
        int k = N - d->wf_fill;
        if (k > n - i) k = n - i;
        memcpy(d->wf_buf + d->wf_fill, x + i, sizeof(cf) * k);
        d->wf_fill += k;
        i += k;
        if (d->wf_fill < N) break;
        d->wf_fill = 0;
        d->wf_skip = d->wf_hop - N;
        for (int j = 0; j < N; j++) { d->wf_buf[j].i *= d->wf_win[j]; d->wf_buf[j].q *= d->wf_win[j]; }
        fft_run(&d->fft, d->wf_buf);
        for (int j = 0; j < N; j++) d->wf_acc[j] += d->wf_buf[j].i * d->wf_buf[j].i + d->wf_buf[j].q * d->wf_buf[j].q;
        if (++d->wf_cnt < d->wf_avg) continue;
        double sc = 1.0 / (d->wf_norm * d->wf_cnt);
        pthread_mutex_lock(&d->mu);
        for (int j = 0; j < N; j++) {
            float p = d->wf_acc[(j + N / 2) & (N - 1)];
            d->wf_line[j] = 10.0f * log10f((float)(p * sc) + 1e-20f);
        }
        d->wf_new = 1;
        pthread_mutex_unlock(&d->mu);
        memset(d->wf_acc, 0, sizeof(float) * N);
        d->wf_cnt = 0;
    }
}

static inline float agc_step(rdsp *d, float x)
{
    float a = fabsf(x);
    if (a > d->env) { d->env += (a - d->env) * 0.02f; d->hang = AUD_RATE * 0.3f; }
    else if (d->hang > 0) d->hang--;
    else d->env *= d->agc_dec;
    float e = d->env > 1e-4f ? d->env : 1e-4f; /* caps the gain at 80 dB */
    return x * (0.35f / e);
}

static int to_s16(const float *a, int n, int16_t *out, int max_out)
{
    if (n > max_out) n = max_out;
    for (int k = 0; k < n; k++) {
        float v = a[k] * 32767.0f;
        out[k] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
    }
    return n;
}

void rdsp_set_stereo(rdsp *d, int want) { d->want_lr = want; }
int rdsp_pilot(rdsp *d) { return d->pilot && d->run_mode == RD_WFM; }
int rdsp_out_lr(rdsp *d) { return d->last_lr; }

int rdsp_process(rdsp *d, const uint8_t *iq, int n, int16_t *out, int max_out)
{
    int nout = 0;
    /* one layout for the whole call: L,R frames only in WFM, when wanted, with a pilot */
    apply_settings(d);
    int lr = d->want_lr && d->pilot && d->run_mode == RD_WFM;
    d->last_lr = lr;
    /* upsampling (< MID_RATE in): fewer inputs per pass, so no stage makes more than CHUNK */
    int mmax = d->in_rate >= MID_RATE ? CHUNK : (int)((long long)CHUNK * d->in_rate / MID_RATE * 9 / 10);
    while (n > 0) {
        int m = n > mmax ? mmax : n;
        apply_settings(d);
        rd_mode mode = d->run_mode;

        /* u8 -> float, DC removal */
        cf *x = d->b1;
        float di = d->dc_i, dq = d->dc_q;
        for (int k = 0; k < m; k++) {
            float i = d->lut[iq[2 * k]], q = d->lut[iq[2 * k + 1]];
            di += (i - di) * 2e-5f;
            dq += (q - dq) * 2e-5f;
            x[k].i = i - di;
            x[k].q = q - dq;
        }
        d->dc_i = di; d->dc_q = dq;
        iq += 2 * m;
        n -= m;

        wf_feed(d, x, m);

        /* shift the channel to 0 Hz */
        cf o = d->osc, r = d->rot;
        for (int k = 0; k < m; k++) {
            float xi = x[k].i * o.i - x[k].q * o.q, xq = x[k].i * o.q + x[k].q * o.i;
            x[k].i = xi; x[k].q = xq;
            float ni = o.i * r.i - o.q * r.q, nq = o.i * r.q + o.q * r.i;
            o.i = ni; o.q = nq;
        }
        float mag = 1.0f / sqrtf(o.i * o.i + o.q * o.q);
        o.i *= mag; o.q *= mag;
        d->osc = o;

        /* halfband cascade down to 256 kHz */
        cf *a = d->b1, *b = d->b2;
        int len = m;
        for (int s = 0; s < d->nhb; s++) {
            len = hb_run(&d->hbs[s], a, len, b);
            cf *t = a; a = b; b = t;
        }
        if (d->rs.on) {
            len = rs_run(&d->rs, a, len, b);
            cf *t = a; a = b; b = t;
        }

        float *au = d->ab;
        int na = 0;
        if (mode == RD_WFM) {
            /* discriminator: +-75 kHz deviation -> +-1 */
            float *fm = d->rb, sc = (float)(MID_RATE / (2 * M_PI * 75000.0));
            cf p = d->prev;
            double pw = 0;
            for (int k = 0; k < len; k++) {
                float re = a[k].i * p.i + a[k].q * p.q, im = a[k].q * p.i - a[k].i * p.q;
                fm[k] = atan2f(im, re) * sc;
                pw += a[k].i * a[k].i + a[k].q * a[k].q;
                p = a[k];
            }
            d->prev = p;
            d->pow_acc += pw;
            d->pow_n += len;
            /* Stereo. The composite is (L+R) + pilot sin(t) + (L-R) sin(2t) (both x ~0.9/2).
             * A PLL follows the pilot; locked, the pilot is taken out of the audio and
             * fm * 2 sin(2t) brings L-R down to audio. Runs on every WFM station (cheap)
             * so STR can show the pilot even while playing mono. */
            float *dif = d->rb + 2 * CHUNK; /* (rb holds 4 * CHUNK: fm, then L-R) */
            {
                double ph = d->pll_ph, w = d->pll_w;
                const double w0 = 2 * M_PI * 19000.0 / MID_RATE, wmax = 2 * M_PI * 60.0 / MID_RATE;
                /* loop ~30 Hz, damping 0.7, for a typical pilot (phase detector gain ~0.045) */
                const float kp = 0.023f, ki = 1.2e-5f, pda = 0.03f, ea = 1.0f / (MID_RATE * 0.05f);
                float pd = d->pll_pd, pi_ = d->pil_i, pq = d->pil_q;
                int locked = d->pilot;
                for (int k = 0; k < len; k++) {
                    float s = sinf((float)ph), c = cosf((float)ph);
                    float v = fm[k];
                    pi_ += (v * s - pi_) * ea;           /* pilot amplitude / 2 when locked */
                    pq += (v * c - pq) * ea;
                    pd += (v * c - pd) * pda;            /* phase error (sin(pilot - nco) * A/2) */
                    w += ki * pd;
                    if (w > w0 + wmax) w = w0 + wmax;
                    if (w < w0 - wmax) w = w0 - wmax;
                    ph += w + kp * pd;
                    if (ph > M_PI) ph -= 2 * M_PI;
                    if (locked) v -= 2 * pi_ * s;        /* no 19 kHz in the audio */
                    fm[k] = v;
                    dif[k] = v * 4 * s * c;              /* x 2 sin(2t) */
                }
                d->pll_ph = ph; d->pll_w = w; d->pll_pd = pd; d->pil_i = pi_; d->pil_q = pq;
                /* lock: a clear in-phase pilot (> ~3% deviation) and little quadrature, held 0.2 s */
                int ok = pi_ > (locked ? 0.010f : 0.015f) && fabsf(pq) < 0.5f * pi_;
                if (ok != locked) {
                    d->pil_cnt += len;
                    if (d->pil_cnt > MID_RATE / 5) { d->pilot = ok; d->pil_cnt = 0; }
                } else d->pil_cnt = 0;
            }
            na = rdec_run(&d->wfm_audio, fm, len, au);
            int nd = rdec_run(&d->wfm_diff, dif, len, d->db);
            float y = d->deemph_y, y2 = d->deemph_y2, da = d->deemph_a;
            for (int k = 0; k < na; k++) { y += da * (au[k] - y); au[k] = y * 0.6f; }
            for (int k = 0; k < nd; k++) { y2 += da * (d->db[k] - y2); d->db[k] = y2 * 0.6f; }
            d->deemph_y = y;
            d->deemph_y2 = y2;
            if (lr && nd == na) { /* interleaved L,R */
                int room = (max_out - nout) / 2;
                if (na > room) na = room;
                for (int k = 0; k < na; k++) {
                    float l = au[k] + d->db[k], r = au[k] - d->db[k];
                    l *= 32767.0f; r *= 32767.0f;
                    out[nout++] = l > 32767 ? 32767 : l < -32768 ? -32768 : (int16_t)lrintf(l);
                    out[nout++] = r > 32767 ? 32767 : r < -32768 ? -32768 : (int16_t)lrintf(r);
                }
                na = 0; /* written */
            }
        } else {
            /* 256k -> 32k, then the channel filter */
            int nc = cdec_run(&d->narrow, a, len, b);
            cf *ch = a;
            for (int k = 0; k < nc; k++) {
                d->chan_dl[d->chan_pos] = d->chan_dl[d->chan_pos + CHAN_TAPS] = b[k];
                if (++d->chan_pos == CHAN_TAPS) d->chan_pos = 0;
                const cf *w = d->chan_dl + d->chan_pos;
                float yi = 0, yq = 0;
                for (int j = 0; j < CHAN_TAPS; j++) {
                    yi += d->chan_h[j].i * w[j].i - d->chan_h[j].q * w[j].q;
                    yq += d->chan_h[j].i * w[j].q + d->chan_h[j].q * w[j].i;
                }
                ch[k].i = yi;
                ch[k].q = yq;
            }
            double pw = 0;
            for (int k = 0; k < nc; k++) pw += ch[k].i * ch[k].i + ch[k].q * ch[k].q;
            d->pow_acc += pw;
            d->pow_n += nc;
            na = nc;
            switch (mode) {
            case RD_AM:
            case RD_SAM:
                for (int k = 0; k < nc; k++) {
                    float v = sqrtf(ch[k].i * ch[k].i + ch[k].q * ch[k].q);
                    /* DC block ~20 Hz */
                    float y = v - d->dcb_x + 0.996f * d->dcb_y;
                    d->dcb_x = v;
                    d->dcb_y = y;
                    au[k] = agc_step(d, y);
                }
                break;
            case RD_NFM: {
                cf p = d->prev;
                float sc = (float)(AUD_RATE / (2 * M_PI * 5000.0)), lp = d->nfm_lp;
                for (int k = 0; k < nc; k++) {
                    float re = ch[k].i * p.i + ch[k].q * p.q, im = ch[k].q * p.i - ch[k].i * p.q;
                    float v = atan2f(im, re) * sc;
                    p = ch[k];
                    lp += 0.45f * (v - lp); /* gentle top cut (~3.5 kHz) */
                    au[k] = lp * 0.5f;
                }
                d->prev = p;
                d->nfm_lp = lp;
                break;
            }
            default: /* LSB, USB, CW: the passband already sits at audio frequencies */
                for (int k = 0; k < nc; k++) au[k] = agc_step(d, ch[k].i);
                break;
            }
        }
        if (lr) { /* this call writes L,R frames: mono (mode changed mid-call) as L = R */
            int room = (max_out - nout) / 2;
            if (na > room) na = room;
            for (int k = 0; k < na; k++) {
                float m = au[k] * 32767.0f;
                int16_t v = m > 32767 ? 32767 : m < -32768 ? -32768 : (int16_t)lrintf(m);
                out[nout++] = v;
                out[nout++] = v;
            }
        } else nout += to_s16(au, na, out + nout, max_out - nout);

        if (d->pow_n >= AUD_RATE / 10) {
            float db = 10.0f * log10f((float)(d->pow_acc / d->pow_n) + 1e-20f);
            d->level_db += (db - d->level_db) * 0.5f;
            d->pow_acc = 0;
            d->pow_n = 0;
        }
    }
    return nout;
}
