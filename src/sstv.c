#include "sstv.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ modes */

typedef enum { F_MARTIN, F_SCOTTIE, F_ROBOT36, F_ROBOT72, F_PD } family;

typedef struct {
    const char *name;
    int vis;
    family fam;
    int w, h;
    double scan_ms; /* one colour / luminance scan */
} mode_def;

static const mode_def MODES[] = {
    { "MARTIN M1", 44, F_MARTIN, 320, 256, 146.432 },
    { "MARTIN M2", 40, F_MARTIN, 320, 256, 73.216 },
    { "SCOTTIE S1", 60, F_SCOTTIE, 320, 256, 138.240 },
    { "SCOTTIE S2", 56, F_SCOTTIE, 320, 256, 88.064 },
    { "SCOTTIE DX", 76, F_SCOTTIE, 320, 256, 345.600 },
    { "ROBOT 36", 8, F_ROBOT36, 320, 240, 88.0 },
    { "ROBOT 72", 12, F_ROBOT72, 320, 240, 138.0 },
    { "PD 50", 93, F_PD, 320, 256, 91.520 },
    { "PD 90", 99, F_PD, 320, 256, 170.240 },
    { "PD 120", 95, F_PD, 640, 496, 121.600 },
    { "PD 160", 98, F_PD, 512, 400, 195.584 },
    { "PD 180", 96, F_PD, 640, 496, 183.040 },
    { "PD 240", 97, F_PD, 640, 496, 244.480 },
    { "PD 290", 94, F_PD, 800, 616, 228.800 },
};
#define NMODES (int)(sizeof MODES / sizeof MODES[0])

/* Line layout of a mode, all in ms from the start of a line (or PD packet). */
typedef struct {
    double line_ms;
    double sync_off, sync_ms;
    double ch_off[4]; /* channel scan start offsets */
    double ch_ms[4];  /* channel scan durations */
    int nch;
    int rows_per_line; /* 2 for PD (one packet carries two picture lines) */
    double first_delay_ms; /* extra time between VIS end and the first line */
} layout;

static void make_layout(const mode_def *m, layout *L)
{
    double s = m->scan_ms;
    memset(L, 0, sizeof *L);
    L->rows_per_line = 1;
    switch (m->fam) {
    case F_MARTIN: /* sync 4.862, porch .572, G, sep, B, sep, R, sep */
        L->sync_off = 0; L->sync_ms = 4.862;
        L->ch_off[0] = 5.434; L->ch_off[1] = 5.434 + s + 0.572; L->ch_off[2] = L->ch_off[1] + s + 0.572;
        L->ch_ms[0] = L->ch_ms[1] = L->ch_ms[2] = s;
        L->nch = 3;
        L->line_ms = 4.862 + 4 * 0.572 + 3 * s;
        break;
    case F_SCOTTIE: /* sep 1.5, G, sep 1.5, B, sync 9, porch 1.5, R */
        L->ch_off[0] = 1.5; L->ch_off[1] = 3.0 + s; L->sync_off = 3.0 + 2 * s; L->sync_ms = 9.0;
        L->ch_off[2] = 13.5 + 2 * s;
        L->ch_ms[0] = L->ch_ms[1] = L->ch_ms[2] = s;
        L->nch = 3;
        L->line_ms = 13.5 + 3 * s;
        L->first_delay_ms = 9.0; /* a lone sync pulse precedes the first line */
        break;
    case F_ROBOT36: /* sync 9, porch 3, Y 88, sep 4.5, porch 1.5, chroma 44 */
        L->sync_ms = 9.0;
        L->ch_off[0] = 12.0; L->ch_ms[0] = 88.0;
        L->ch_off[1] = 106.0; L->ch_ms[1] = 44.0;
        L->ch_off[2] = 100.0; L->ch_ms[2] = 4.5; /* separator: tells R-Y (1500) from B-Y (2300) */
        L->nch = 3;
        L->line_ms = 150.0;
        break;
    case F_ROBOT72: /* sync 9, porch 3, Y 138, sep+porch 6, R-Y 69, sep+porch 6, B-Y 69 */
        L->sync_ms = 9.0;
        L->ch_off[0] = 12.0; L->ch_ms[0] = 138.0;
        L->ch_off[1] = 156.0; L->ch_ms[1] = 69.0;
        L->ch_off[2] = 231.0; L->ch_ms[2] = 69.0;
        L->nch = 3;
        L->line_ms = 300.0;
        break;
    case F_PD: /* sync 20, porch 2.08, Y0, R-Y, B-Y, Y1 */
        L->sync_ms = 20.0;
        for (int i = 0; i < 4; i++) { L->ch_off[i] = 22.08 + i * s; L->ch_ms[i] = s; }
        L->nch = 4;
        L->line_ms = 22.08 + 4 * s;
        L->rows_per_line = 2;
        break;
    }
}

/* ------------------------------------------------------------------ state */

#define FIR_N 33
#define MIX_HZ 1700.0

struct sstv {
    pthread_mutex_t m;

    /* demodulator */
    double fs;
    double fir[FIR_N];
    double hi[FIR_N], hq[FIR_N];
    int hpos;
    double ph;
    double pi_prev, pq_prev;

    /* tone history: f[i] is the tone of absolute sample base+i; ps = prefix sums */
    float *f;
    double *ps;
    long len, cap, base;

    /* VIS search */
    long vis_best_t;
    double vis_best_err;
    int vis_best_code;
    long vis_deadline;

    /* picture */
    int receiving;
    const mode_def *mode;
    layout L;
    int line, lines;
    double next_start; /* absolute sample index of the next line */
    int w, h;
    uint32_t *img;
    uint8_t ry[SSTV_MAX_W], by[SSTV_MAX_W]; /* latest chroma (Robot 36) */
    int finished;
    int gen;
    char name[16];
    int hunt; /* started by hand: the first line searches a whole line for the sync */
};

static double ms2s(sstv *s, double ms) { return ms * s->fs / 1000.0; }

static void design_fir(sstv *s)
{
    double fc = 950.0 / s->fs, sum = 0;
    for (int i = 0; i < FIR_N; i++) {
        double k = i - (FIR_N - 1) / 2.0;
        double sinc = k == 0 ? 2 * fc : sin(2 * M_PI * fc * k) / (M_PI * k);
        double w = 0.54 - 0.46 * cos(2 * M_PI * i / (FIR_N - 1));
        s->fir[i] = sinc * w;
        sum += s->fir[i];
    }
    for (int i = 0; i < FIR_N; i++) s->fir[i] /= sum;
}

sstv *sstv_create(void)
{
    sstv *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, NULL);
    s->img = calloc((size_t)SSTV_MAX_W * SSTV_MAX_H, sizeof *s->img);
    s->fs = 12000;
    s->vis_best_t = -1; /* no VIS candidate yet */
    design_fir(s);
    return s;
}

void sstv_destroy(sstv *s)
{
    if (!s) return;
    free(s->f);
    free(s->ps);
    free(s->img);
    pthread_mutex_destroy(&s->m);
    free(s);
}

void sstv_reset(sstv *s)
{
    pthread_mutex_lock(&s->m);
    s->len = 0;
    s->base = 0;
    s->receiving = 0;
    s->vis_best_t = -1;
    s->line = 0;
    pthread_mutex_unlock(&s->m);
}

/* mean tone over absolute sample range [a, b) */
static double mean(sstv *s, double a, double b)
{
    long i = (long)(a - s->base), j = (long)(b - s->base);
    if (i < 0) i = 0;
    if (j > s->len) j = s->len;
    if (j <= i) return 0;
    return (s->ps[j] - s->ps[i]) / (double)(j - i);
}

static void push(sstv *s, float v)
{
    if (s->len + 1 >= s->cap) {
        s->cap = s->cap ? s->cap * 2 : 1 << 16;
        s->f = realloc(s->f, (size_t)s->cap * sizeof *s->f);
        s->ps = realloc(s->ps, (size_t)(s->cap + 1) * sizeof *s->ps);
        if (s->len == 0) s->ps[0] = 0;
    }
    if (s->len == 0) s->ps[0] = 0;
    s->f[s->len] = v;
    s->ps[s->len + 1] = s->ps[s->len] + v;
    s->len++;
}

/* While waiting for a picture only the last few seconds are needed. */
static void trim(sstv *s)
{
    long keep = (long)(3 * s->fs);
    if (s->receiving || s->len < 2 * keep) return;
    long drop = s->len - keep;
    memmove(s->f, s->f + drop, (size_t)keep * sizeof *s->f);
    s->base += drop;
    s->len = keep;
    s->ps[0] = 0;
    for (long i = 0; i < keep; i++) s->ps[i + 1] = s->ps[i] + s->f[i];
}

/* ------------------------------------------------------------------ VIS */

/* Checks for a VIS header ending at absolute sample t (end of the stop bit).
 * Returns the code (0..127) or -1, and a fit error. */
static int vis_at(sstv *s, long t, double *err)
{
    double b = ms2s(s, 30), e = ms2s(s, 5);
    double stop0 = t - b;
    double start0 = stop0 - 8 * b - b;
    double lead0 = start0 - ms2s(s, 200);
    if (lead0 - s->base < 0) return -1;
    double tot = 0, v;

    v = mean(s, stop0 + e, stop0 + b - e);
    if (fabs(v - 1200) > 80) return -1;
    tot += fabs(v - 1200);
    v = mean(s, start0 + e, start0 + b - e);
    if (fabs(v - 1200) > 80) return -1;
    tot += fabs(v - 1200);
    double l1 = mean(s, lead0, lead0 + ms2s(s, 95)), l2 = mean(s, lead0 + ms2s(s, 105), start0 - e);
    if (fabs(l1 - 1900) > 90 || fabs(l2 - 1900) > 90) return -1;

    int code = 0, ones = 0;
    for (int k = 0; k < 8; k++) {
        double a = start0 + b + k * b;
        v = mean(s, a + e, a + b - e);
        int bit;
        if (fabs(v - 1100) < 80) bit = 1;
        else if (fabs(v - 1300) < 80) bit = 0;
        else return -1;
        tot += fmin(fabs(v - 1100), fabs(v - 1300));
        ones += bit;
        if (k < 7) code |= bit << k;
    }
    if (ones & 1) return -1; /* even parity */
    *err = tot;
    return code;
}

static const mode_def *mode_for_vis(int code)
{
    for (int i = 0; i < NMODES; i++)
        if (MODES[i].vis == code) return &MODES[i];
    return NULL;
}

static void start_picture(sstv *s, const mode_def *m, long vis_end)
{
    s->mode = m;
    make_layout(m, &s->L);
    s->w = m->w;
    s->h = m->h;
    s->lines = m->h / s->L.rows_per_line;
    s->line = 0;
    s->next_start = vis_end + ms2s(s, s->L.first_delay_ms);
    s->receiving = 1;
    s->gen++;
    snprintf(s->name, sizeof s->name, "%s", m->name);
    for (int i = 0; i < SSTV_MAX_W * SSTV_MAX_H; i++) s->img[i] = 0x101010;
    memset(s->ry, 128, sizeof s->ry);
    memset(s->by, 128, sizeof s->by);
}

static void vis_search(sstv *s)
{
    long t = s->base + s->len;
    double err;
    int code = vis_at(s, t, &err);
    if (code >= 0 && mode_for_vis(code)) {
        if (s->vis_best_t < 0) s->vis_deadline = t + (long)ms2s(s, 15);
        if (s->vis_best_t < 0 || err < s->vis_best_err) {
            s->vis_best_t = t;
            s->vis_best_err = err;
            s->vis_best_code = code;
        }
    }
    if (s->vis_best_t >= 0 && t >= s->vis_deadline) {
        start_picture(s, mode_for_vis(s->vis_best_code), s->vis_best_t);
        s->vis_best_t = -1;
    }
}

/* ------------------------------------------------------------------ lines */

static inline int lum(double f)
{
    int v = (int)((f - 1500.0) / 800.0 * 255.0 + 0.5);
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static inline uint32_t yuv(int y, int ry, int by)
{
    double r = y + 1.402 * (ry - 128), g = y - 0.344 * (by - 128) - 0.714 * (ry - 128), b = y + 1.772 * (by - 128);
    int R = r < 0 ? 0 : r > 255 ? 255 : (int)r, G = g < 0 ? 0 : g > 255 ? 255 : (int)g, B = b < 0 ? 0 : b > 255 ? 255 : (int)b;
    return ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
}

static void scan(sstv *s, double start, int ch, uint8_t *out)
{
    double t0 = start + ms2s(s, s->L.ch_off[ch]), dur = ms2s(s, s->L.ch_ms[ch]);
    for (int x = 0; x < s->w; x++) {
        double a = t0 + dur * x / s->w, b = t0 + dur * (x + 1) / s->w;
        out[x] = (uint8_t)lum(mean(s, a, b + 0.5));
    }
}

/* Finds the sync pulse near where it is expected and returns the corrected line start. */
static double find_sync(sstv *s, double expected)
{
    double want = expected + ms2s(s, s->L.sync_off), sl = ms2s(s, s->L.sync_ms);
    double win = s->hunt ? ms2s(s, s->L.line_ms / 2) : ms2s(s, 10), best = 1e9, bestp = want;
    for (double p = want - win; p <= want + win; p += 1.0) {
        double v = mean(s, p, p + sl);
        if (v > 0 && v < best) { best = v; bestp = p; }
    }
    if (best > 1350) return expected; /* no clear sync: keep the timing */
    double found = bestp - ms2s(s, s->L.sync_off);
    double alpha = s->line < 3 ? 1.0 : 0.3;
    return expected + alpha * (found - expected);
}

static void decode_lines(sstv *s)
{
    while (s->receiving) {
        double need = s->next_start + ms2s(s, s->L.line_ms + 12);
        if (s->base + s->len < need) return;
        double start = find_sync(s, s->next_start);
        s->hunt = 0;
        uint8_t c[4][SSTV_MAX_W];
        for (int ch = 0; ch < s->L.nch; ch++) scan(s, start, ch, c[ch]);

        int row = s->line * s->L.rows_per_line;
        uint32_t *p = s->img + (size_t)row * SSTV_MAX_W;
        switch (s->mode->fam) {
        case F_MARTIN:
        case F_SCOTTIE: /* channels G, B, R */
            for (int x = 0; x < s->w; x++)
                p[x] = ((uint32_t)c[2][x] << 16) | ((uint32_t)c[0][x] << 8) | c[1][x];
            break;
        case F_ROBOT36: {
            int is_by = c[2][0] > 128 || mean(s, start + ms2s(s, 100), start + ms2s(s, 104.5)) > 1900;
            memcpy(is_by ? s->by : s->ry, c[1], (size_t)s->w);
            for (int x = 0; x < s->w; x++) p[x] = yuv(c[0][x], s->ry[x], s->by[x]);
            break;
        }
        case F_ROBOT72:
            for (int x = 0; x < s->w; x++) p[x] = yuv(c[0][x], c[1][x], c[2][x]);
            break;
        case F_PD:
            for (int x = 0; x < s->w; x++) {
                p[x] = yuv(c[0][x], c[1][x], c[2][x]);
                if (row + 1 < s->h) p[SSTV_MAX_W + x] = yuv(c[3][x], c[1][x], c[2][x]);
            }
            break;
        }

        s->next_start = start + ms2s(s, s->L.line_ms);
        if (++s->line >= s->lines) {
            s->receiving = 0;
            s->finished = 1;
        }
    }
}

/* ------------------------------------------------------------------ feed */

void sstv_feed(sstv *s, const int16_t *x, int n, double rate)
{
    pthread_mutex_lock(&s->m);
    if (rate > 1000 && fabs(rate - s->fs) > 1.0) {
        s->fs = rate;
        design_fir(s);
        s->len = 0;
        s->base = 0;
        s->receiving = 0;
    }
    double dph = 2 * M_PI * MIX_HZ / s->fs;
    for (int k = 0; k < n; k++) {
        double v = x[k] / 32768.0;
        s->hi[s->hpos] = v * cos(s->ph);
        s->hq[s->hpos] = -v * sin(s->ph);
        s->ph += dph;
        if (s->ph > 2 * M_PI) s->ph -= 2 * M_PI;
        double i = 0, q = 0;
        for (int t = 0, j = s->hpos; t < FIR_N; t++) {
            i += s->fir[t] * s->hi[j];
            q += s->fir[t] * s->hq[j];
            if (--j < 0) j = FIR_N - 1;
        }
        s->hpos = (s->hpos + 1) % FIR_N;
        /* phase step between samples -> instantaneous frequency */
        double re = i * s->pi_prev + q * s->pq_prev, im = q * s->pi_prev - i * s->pq_prev;
        s->pi_prev = i;
        s->pq_prev = q;
        double f = MIX_HZ + atan2(im, re) * s->fs / (2 * M_PI);
        if (f < 900) f = 900;
        if (f > 2500) f = 2500;
        push(s, (float)f);
        if (!s->receiving && (s->len & 7) == 0) vis_search(s); /* every 8 samples is plenty */
    }
    decode_lines(s);
    trim(s);
    pthread_mutex_unlock(&s->m);
}

/* ------------------------------------------------------------------ UI access */

void sstv_get_status(sstv *s, sstv_status *st)
{
    pthread_mutex_lock(&s->m);
    st->receiving = s->receiving;
    snprintf(st->mode, sizeof st->mode, "%s", s->name);
    st->line = s->line;
    st->lines = s->lines;
    st->w = s->w;
    st->h = s->h;
    st->tone_hz = s->len > (long)ms2s(s, 60) ? (float)mean(s, s->base + s->len - ms2s(s, 50), s->base + s->len) : 0;
    st->image_gen = s->gen;
    pthread_mutex_unlock(&s->m);
}

void sstv_copy_image(sstv *s, uint32_t *dst, int *w, int *h)
{
    pthread_mutex_lock(&s->m);
    memcpy(dst, s->img, (size_t)SSTV_MAX_W * SSTV_MAX_H * sizeof *dst);
    *w = s->w;
    *h = s->h;
    pthread_mutex_unlock(&s->m);
}

int sstv_mode_count(void) { return NMODES; }

const char *sstv_mode_name(int i) { return i >= 0 && i < NMODES ? MODES[i].name : "?"; }

int sstv_last_mode(sstv *s)
{
    pthread_mutex_lock(&s->m);
    int i = s->mode ? (int)(s->mode - MODES) : -1;
    pthread_mutex_unlock(&s->m);
    return i;
}

void sstv_start_now(sstv *s, int i)
{
    if (i < 0 || i >= NMODES) return;
    pthread_mutex_lock(&s->m);
    long now = s->base + s->len;
    start_picture(s, &MODES[i], now);
    /* begin one line back, in audio already heard (up to 3 s is kept) */
    double back = ms2s(s, s->L.line_ms);
    if (now - back > s->base) s->next_start = now - back;
    s->hunt = 1;
    s->vis_best_t = -1;
    pthread_mutex_unlock(&s->m);
}

void sstv_clear(sstv *s)
{
    pthread_mutex_lock(&s->m);
    s->receiving = 0;
    s->finished = 0;
    s->vis_best_t = -1;
    s->line = s->lines = 0;
    s->w = s->h = 0;
    s->name[0] = 0;
    s->hunt = 0;
    s->gen++;
    for (int i = 0; i < SSTV_MAX_W * SSTV_MAX_H; i++) s->img[i] = 0;
    pthread_mutex_unlock(&s->m);
}

int sstv_take_finished(sstv *s)
{
    pthread_mutex_lock(&s->m);
    int f = s->finished;
    s->finished = 0;
    pthread_mutex_unlock(&s->m);
    return f;
}
