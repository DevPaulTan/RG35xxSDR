/* Morse (CW) decoder.
 *
 * The audio is cut into 8 ms blocks. For each block a bank of Goertzel filters
 * (300-1200 Hz, 50 Hz apart) measures the tone energy; the strongest tone over
 * the last fraction of a second is followed. Its level is compared with an
 * adaptive threshold halfway between the signal peak and the noise floor, which
 * gives key-down / key-up. Mark lengths are sorted into dots and dashes by two
 * running averages (so the speed follows the sender), and gaps of about 3 dots
 * end a character, 7 dots a word. */

#include "morse.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define F_LO 300
#define F_STEP 50
#define NB 19 /* 300 .. 1200 Hz */
#define BLOCK_S 0.008
#define TEXT_MAX 4096
#define NHIST 24 /* marks remembered for the speed estimate */
#define NGAP 16  /* gaps between characters remembered for the word spacing */
#ifndef MARK_SNR
#define MARK_SNR 2.5f /* a mark's average level must beat the noise by this (8 dB) */
#endif
#ifndef NARROW
#define NARROW 4.0f /* tone power vs. strongest of +-100/150 Hz (6 dB) */
#endif

struct morse {
    pthread_mutex_t m;
    double rate;
    int blk, pos;
    double coef[NB], q1[NB], q2[NB];
    float avg[NB]; /* smoothed energy per tone, for following the strongest */
    float ps[NB];  /* lightly smoothed energy per tone, for the narrowness check */
    int cur;       /* followed tone (bin) */
    float env, sig, noise;
    int key, run, pend;
    float dit_ms, dah_ms;
    float hist[NHIST]; /* recent mark lengths, for the speed */
    int nhist, hpos, nblip;
    float cmark[12]; /* mark lengths of the character being received */
    int nsym, overflow, word_done;
    int blo, bhi;              /* bins the followed tone may use */
    float msum;                /* envelope summed over the current mark... */
    int mcnt;                  /* ...and its block count, for the mark's SNR */
    float gaps[NGAP];          /* recent gaps after a character (letter or word gaps) */
    int ngap, gpos;
    float word_ms;             /* gap that ends a word, learned from gaps[] */
    int char_in_gap;           /* a character ended during the current gap */
    /* settings */
    float mark_snr;            /* a mark's level must beat the noise by this */
    float strong_k;            /* signal peak must beat the noise by this to decode */
    int fixed_wpm;             /* 0 = auto */
    int auto_spacing;
    char text[TEXT_MAX];
    int tlen;
    morse_status st;
};

static const struct { const char *code, *txt; } table[] = {
    { ".-", "A" },     { "-...", "B" },   { "-.-.", "C" },   { "-..", "D" },    { ".", "E" },
    { "..-.", "F" },   { "--.", "G" },    { "....", "H" },   { "..", "I" },     { ".---", "J" },
    { "-.-", "K" },    { ".-..", "L" },   { "--", "M" },     { "-.", "N" },     { "---", "O" },
    { ".--.", "P" },   { "--.-", "Q" },   { ".-.", "R" },    { "...", "S" },    { "-", "T" },
    { "..-", "U" },    { "...-", "V" },   { ".--", "W" },    { "-..-", "X" },   { "-.--", "Y" },
    { "--..", "Z" },   { "-----", "0" },  { ".----", "1" },  { "..---", "2" },  { "...--", "3" },
    { "....-", "4" },  { ".....", "5" },  { "-....", "6" },  { "--...", "7" },  { "---..", "8" },
    { "----.", "9" },  { ".-.-.-", "." }, { "--..--", "," }, { "..--..", "?" }, { "-..-.", "/" },
    { "-...-", "=" },  { ".-.-.", "+" },  { "-....-", "-" }, { "-.--.", "(" },  { "-.--.-", ")" },
    { "---...", ":" }, { ".----.", "'" }, { ".--.-.", "@" }, { "-.-.--", "!" },
    { "...-.-", "<SK>" }, { "-.-.-", "<KA>" }, { "........", "<ERR>" }, { ".-...", "<AS>" },
};

morse *morse_create(void)
{
    morse *m = calloc(1, sizeof *m);
    pthread_mutex_init(&m->m, NULL);
    m->blo = 0;
    m->bhi = NB - 1;
    m->mark_snr = MARK_SNR;
    m->strong_k = 3.2f;
    m->auto_spacing = 1;
    morse_reset(m);
    return m;
}

void morse_reset(morse *m)
{
    pthread_mutex_lock(&m->m);
    m->rate = 0; /* recompute filters on the next audio */
    m->pos = 0;
    memset(m->avg, 0, sizeof m->avg);
    memset(m->ps, 0, sizeof m->ps);
    m->cur = (500 - F_LO) / F_STEP; /* CW mode puts the signal near 500 Hz */
    m->env = m->sig = m->noise = 0;
    m->key = m->run = m->pend = 0;
    m->dit_ms = m->fixed_wpm ? 1200.0f / m->fixed_wpm : 60; /* 20 WPM to start with */
    m->dah_ms = m->dit_ms * 3;
    m->nhist = m->hpos = m->nblip = 0;
    m->nsym = m->overflow = 0;
    m->word_done = 1;
    m->msum = 0;
    m->mcnt = 0;
    m->ngap = m->gpos = 0;
    m->word_ms = 0;
    m->char_in_gap = 0;
    if (m->cur < m->blo) m->cur = m->blo;
    if (m->cur > m->bhi) m->cur = m->bhi;
    m->tlen = 0;
    m->text[0] = 0;
    memset(&m->st, 0, sizeof m->st);
    m->st.pitch_hz = 500;
    m->st.wpm = 20;
    pthread_mutex_unlock(&m->m);
}

void morse_set_range(morse *m, float lo_hz, float hi_hz)
{
    int lo = (int)ceilf((lo_hz - F_LO) / F_STEP), hi = (int)floorf((hi_hz - F_LO) / F_STEP);
    if (lo < 0) lo = 0;
    if (hi > NB - 1) hi = NB - 1;
    if (hi < lo) { lo = 0; hi = NB - 1; }
    pthread_mutex_lock(&m->m);
    if (lo != m->blo || hi != m->bhi) {
        m->blo = lo;
        m->bhi = hi;
        if (m->cur < lo || m->cur > hi) m->cur = lo + (hi - lo) / 2;
    }
    pthread_mutex_unlock(&m->m);
}

void morse_set_sensitivity(morse *m, int level)
{
    pthread_mutex_lock(&m->m);
    if (level == MORSE_SENS_LOW) { m->mark_snr = 3.5f; m->strong_k = 4.5f; }      /* 11 / 13 dB */
    else if (level == MORSE_SENS_HIGH) { m->mark_snr = 1.8f; m->strong_k = 2.4f; } /* 5 / 7.6 dB */
    else { m->mark_snr = MARK_SNR; m->strong_k = 3.2f; }                        /* 8 / 10 dB */
    pthread_mutex_unlock(&m->m);
}

void morse_set_wpm(morse *m, int wpm)
{
    pthread_mutex_lock(&m->m);
    if (wpm < 0) wpm = 0;
    if (wpm > 60) wpm = 60;
    m->fixed_wpm = wpm;
    if (wpm) {
        m->dit_ms = 1200.0f / wpm;
        m->dah_ms = m->dit_ms * 3;
        m->st.wpm = (float)wpm;
    }
    pthread_mutex_unlock(&m->m);
}

void morse_set_auto_spacing(morse *m, int on)
{
    pthread_mutex_lock(&m->m);
    m->auto_spacing = on != 0;
    pthread_mutex_unlock(&m->m);
}

void morse_clear_text(morse *m)
{
    pthread_mutex_lock(&m->m);
    m->tlen = 0;
    m->text[0] = 0;
    pthread_mutex_unlock(&m->m);
}

static void put_text(morse *m, const char *s)
{
    size_t l = strlen(s);
    if (m->tlen + (int)l >= TEXT_MAX - 1) { /* keep the newer half */
        int drop = TEXT_MAX / 2;
        memmove(m->text, m->text + drop, (size_t)(m->tlen - drop));
        m->tlen -= drop;
    }
    memcpy(m->text + m->tlen, s, l);
    m->tlen += (int)l;
    m->text[m->tlen] = 0;
}

/* Dots and dashes are told apart only when the character ends, using the
 * speed learned from all marks so far (including this character's). */
static void end_char(morse *m)
{
    if (!m->nsym) return;
    char sym[12];
    float split = sqrtf(m->dit_ms * m->dah_ms); /* halfway between, on a log scale */
    for (int i = 0; i < m->nsym; i++) sym[i] = m->cmark[i] > split ? '-' : '.';
    sym[m->nsym] = 0;
    const char *t = NULL;
    if (!m->overflow)
        for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++)
            if (!strcmp(table[i].code, sym)) { t = table[i].txt; break; }
    put_text(m, t ? t : "_"); /* "_" = not a Morse character (noise or a mistake) */
    m->nsym = m->overflow = 0;
    m->word_done = 0;
    m->char_in_gap = 1;
}

static float unit_ms(const morse *m) { return (m->dit_ms + m->dah_ms / 3) / 2; }

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* Learns the speed from the recent marks: they fall into two groups (dots and
 * dashes, ideally 1:3). If they don't split, they are all one kind; which one is
 * whichever the current estimate is nearer to. */
static void update_speed(morse *m)
{
    float h[NHIST], lg[NHIST];
    int n = m->nhist;
    memcpy(h, m->hist, (size_t)n * sizeof *h);
    qsort(h, (size_t)n, sizeof *h, cmp_float);
    for (int i = 0; i < n; i++) lg[i] = logf(h[i]);
    /* Best split into two groups (Otsu's method on log lengths): weighs whole
     * groups, so a few noise blips or broken dashes don't pull it off. */
    int cut = -1;
    float best = 0, tot = 0;
    for (int i = 0; i < n; i++) tot += lg[i];
    float s0 = 0;
    for (int i = 0; i + 1 < n; i++) {
        s0 += lg[i];
        int n0 = i + 1, n1 = n - n0;
        float d = s0 / n0 - (tot - s0) / n1;
        float score = (float)n0 * n1 * d * d;
        if (score > best) best = score, cut = i;
    }
    float a = 0, b = 0;
    if (cut >= 0) {
        for (int i = 0; i <= cut; i++) a += h[i];
        for (int i = cut + 1; i < n; i++) b += h[i];
        a /= cut + 1;
        b /= n - cut - 1;
    }
    if (cut >= 0 && b / a >= 2.0f) { /* real dots and dashes (ideally 1:3) */
        m->dit_ms = a;
        m->dah_ms = b;
    } else if (n >= 3) { /* one or two marks alone say too little about the speed */
        float v = 0;
        for (int i = 0; i < n; i++) v += h[i];
        v /= n;
        if (fabsf(logf(v / m->dit_ms)) < fabsf(logf(v / m->dah_ms))) m->dit_ms = v, m->dah_ms = 3 * v;
        else m->dah_ms = v, m->dit_ms = v / 3;
    }
    /* keep inside 5 .. 60 WPM with a sane ratio */
    if (m->dit_ms < 20) m->dit_ms = 20;
    if (m->dit_ms > 240) m->dit_ms = 240;
    if (m->dah_ms < m->dit_ms * 2) m->dah_ms = m->dit_ms * 2;
    if (m->dah_ms > m->dit_ms * 5) m->dah_ms = m->dit_ms * 5;
}

/* Word spacing, learned like the speed. Gaps after a character are letter gaps
 * (3 dots by the book) or word gaps (7). Many senders stretch letter gaps to 5-6
 * dots, so a fixed limit splits their words ("PO TA"); instead the recent gaps
 * are split into two groups and the limit put between them. */
static void update_word(morse *m)
{
    int n = m->ngap;
    if (n < 6) { m->word_ms = 0; return; } /* not enough yet: the book value */
    float g[NGAP], lg[NGAP];
    memcpy(g, m->gaps, (size_t)n * sizeof *g);
    qsort(g, (size_t)n, sizeof *g, cmp_float);
    for (int i = 0; i < n; i++) lg[i] = logf(g[i]);
    int cut = -1;
    float best = 0, tot = 0, s0 = 0;
    for (int i = 0; i < n; i++) tot += lg[i];
    for (int i = 0; i + 1 < n; i++) {
        s0 += lg[i];
        int n0 = i + 1, n1 = n - n0;
        float d = s0 / n0 - (tot - s0) / n1;
        float score = (float)n0 * n1 * d * d;
        if (score > best) best = score, cut = i;
    }
    float u = unit_ms(m), thr;
    float a = 0, b = 0;
    if (cut >= 1 && cut <= n - 3) { /* at least 2 in each group */
        for (int i = 0; i <= cut; i++) a += g[i];
        for (int i = cut + 1; i < n; i++) b += g[i];
        a /= cut + 1;
        b /= n - cut - 1;
    }
    if (a > 0 && b / a >= 1.4f) thr = sqrtf(a * b);     /* letter and word gaps both seen */
    else {                                               /* one kind only: say which by size */
        float v = 0;
        for (int i = 0; i < n; i++) v += g[i];
        v /= n;
        thr = v < 6.5f * u ? v * 1.45f : v * 0.8f;
    }
    if (thr < 4.5f * u) thr = 4.5f * u;
    if (thr > 10.0f * u) thr = 10.0f * u;
    m->word_ms = thr;
}

static float word_gap_ms(const morse *m)
{
#ifdef NO_WORDLEARN
    return unit_ms(m) * 5.0f;
#endif
    return m->auto_spacing && m->word_ms > 0 ? m->word_ms : unit_ms(m) * 5.0f;
}

static void gap_done(morse *m, float ms)
{
    /* only gaps that ended a character, and not long pauses */
    int ended = m->char_in_gap;
    m->char_in_gap = 0;
    if (!ended || ms > unit_ms(m) * 20) return;
    m->gaps[m->gpos] = ms;
    m->gpos = (m->gpos + 1) % NGAP;
    if (m->ngap < NGAP) m->ngap++;
    update_word(m);
}

static void mark_done(morse *m, float ms, float level)
{
    /* Too weak against the noise: a noise peak, not a real mark. */
    if (level < m->noise * m->mark_snr) return;
    /* Much shorter than a dot is a noise blip. If many come in a row the sender
     * has really sped up, so take them after all. */
    if (ms < m->dit_ms * 0.4f && ++m->nblip < 6) return;
    m->nblip = 0;
    m->hist[m->hpos] = ms;
    m->hpos = (m->hpos + 1) % NHIST;
    if (m->nhist < NHIST) m->nhist++;
    if (!m->fixed_wpm) update_speed(m);
    if (m->nsym < (int)(sizeof m->cmark / sizeof m->cmark[0]) - 1) m->cmark[m->nsym++] = ms;
    else m->overflow = 1;
}

static void block_done(morse *m)
{
    float p[NB];
    float n2 = (float)m->blk * m->blk;
    for (int i = 0; i < NB; i++) {
        double e = m->q1[i] * m->q1[i] + m->q2[i] * m->q2[i] - m->coef[i] * m->q1[i] * m->q2[i];
        p[i] = (float)(e > 0 ? e : 0) / n2;
        m->q1[i] = m->q2[i] = 0;
        m->avg[i] = m->avg[i] * 0.97f + p[i] * 0.03f; /* ~0.25 s */
        m->ps[i] = m->ps[i] * 0.5f + p[i] * 0.5f;     /* ~16 ms */
    }
    /* follow the strongest tone, but only move when another is clearly stronger */
    int best = m->blo;
    for (int i = m->blo + 1; i <= m->bhi; i++)
        if (m->avg[i] > m->avg[best]) best = i;
    /* a neighbouring step (50 Hz) only needs to be a little stronger */
    float need = abs(best - m->cur) == 1 ? 1.2f : 2.0f;
    if (best != m->cur && m->avg[best] > m->avg[m->cur] * need) m->cur = best;

    float e = sqrtf(p[m->cur]);
    m->env = m->env * 0.5f + e * 0.5f;
    float env = m->env;
    /* Signal: peak follower (falls over ~2 s). Noise: average level between
     * marks (also creeps up during very long key-down, so a steady carrier
     * isn't taken for one endless dash). */
    if (env > m->sig) m->sig += (env - m->sig) * 0.5f;
    else m->sig -= m->sig * 0.004f;
    /* noise alone peaks at up to ~3x its average; a tone must beat that (10 dB) */
    int strong = m->sig > m->noise * m->strong_k && m->sig > 1.0f;
    float mid = m->noise + (m->sig - m->noise) * 0.3f;
    if (m->noise <= 0) m->noise = env;
    else if (env < m->noise * 2 || (strong && !m->key && env < mid)) m->noise += (env - m->noise) * 0.05f;
    else m->noise += (env - m->noise) * 0.0002f; /* ~15 s: only a steady carrier moves it */
    if (m->sig < m->noise) m->sig = m->noise;
    float span = m->sig - m->noise;
    float hi = m->noise + span * 0.6f, lo = m->noise + span * 0.45f;
    /* A Morse tone is narrow: 100-150 Hz either side must be much quieter (a
     * tone leaks under 6% there). Voice and data signals spread over the whole
     * passband, so they don't key the decoder. */
    int c = m->cur; /* centre on the local peak, in case the tone sits between steps */
    if (c > 0 && m->ps[c - 1] > m->ps[c]) c--;
    else if (c + 1 < NB && m->ps[c + 1] > m->ps[c]) c++;
    float side = 0;
    for (int d = 2; d <= 3; d++) {
        if (c - d >= 0 && m->ps[c - d] > side) side = m->ps[c - d];
        if (c + d < NB && m->ps[c + d] > side) side = m->ps[c + d];
    }
    int narrow = m->ps[c] > NARROW * side;
    int want = strong && (m->key ? env > lo : env > hi && narrow);

    float bms = (float)(m->blk / m->rate * 1000.0);
#ifdef MORSE_DEBUG
    static int nblk;
    if (getenv("MORSE_TRACE") && nblk++ < 400)
        fprintf(stderr, "  blk %3d cur %4d env %7.1f sig %6.1f noise %6.1f strong %d want %d\n", nblk,
                F_LO + m->cur * F_STEP, env, m->sig, m->noise, strong, want);
#endif
    if (m->key && want) { m->msum += env; m->mcnt++; }
    if (want != m->key) {
        /* a change has to last two blocks (16 ms) to count */
        if (++m->pend >= 2) {
            float ms = m->run * bms;
            float level = m->mcnt ? m->msum / m->mcnt : 0;
#ifdef MORSE_DEBUG
            fprintf(stderr, "%s %5.0f ms  sig %.1f noise %.1f lvl %.1f dit %.0f dah %.0f word %.0f\n", m->key ? "MARK" : "gap ",
                    ms, m->sig, m->noise, level, m->dit_ms, m->dah_ms, word_gap_ms(m));
#endif
            if (m->key) mark_done(m, ms, level);
            else gap_done(m, ms);
            m->key = want;
            m->run = m->pend;
            m->pend = 0;
            m->msum = m->key ? env : 0;
            m->mcnt = m->key ? 1 : 0;
        }
    } else {
        m->run += 1 + m->pend;
        m->pend = 0;
    }
    if (!m->key) {
        /* the 2-block margin matters at high speed, where a block is a big part of a dot */
        float gap = m->run * bms, u = unit_ms(m);
        if (m->nsym && gap > u * 2.1f + 2 * bms) end_char(m);
        if (!m->word_done && !m->nsym && gap > word_gap_ms(m) + 2 * bms) {
            put_text(m, " ");
            m->word_done = 1;
        }
    }

    { /* tone between the 50 Hz steps: parabola through the peak and its neighbours */
        float d = 0;
        int k = m->cur; /* the followed bin sticks; the real peak may be next to it */
        if (k > 0 && m->avg[k - 1] > m->avg[k]) k--;
        else if (k < NB - 1 && m->avg[k + 1] > m->avg[k]) k++;
        if (k > 0 && k < NB - 1) {
            float a = m->avg[k - 1], b = m->avg[k], cc = m->avg[k + 1], den = a - 2 * b + cc;
            if (b >= a && b >= cc && den < 0) d = 0.5f * (a - cc) / den;
        }
        m->st.pitch_hz = F_LO + (k + d) * F_STEP;
    }
    m->st.wpm = 1200.0f / unit_ms(m);
    m->st.key = m->key;
    m->st.locked = strong;
    m->st.snr_db = m->noise > 0 ? 20 * log10f(m->sig / m->noise) : 0;
}

void morse_feed(morse *m, const int16_t *s, int n, double rate)
{
    if (rate < 4000) return;
    pthread_mutex_lock(&m->m);
    if (fabs(rate - m->rate) > 1) {
        m->rate = rate;
        m->blk = (int)lround(rate * BLOCK_S);
        for (int i = 0; i < NB; i++) {
            m->coef[i] = 2 * cos(2 * M_PI * (F_LO + i * F_STEP) / rate);
            m->q1[i] = m->q2[i] = 0;
        }
        m->pos = 0;
    }
    for (int k = 0; k < n; k++) {
        double x = s[k] / 32768.0 * 1000.0;
        for (int i = 0; i < NB; i++) {
            double s0 = x + m->coef[i] * m->q1[i] - m->q2[i];
            m->q2[i] = m->q1[i];
            m->q1[i] = s0;
        }
        if (++m->pos >= m->blk) {
            m->pos = 0;
            block_done(m);
        }
    }
    pthread_mutex_unlock(&m->m);
}

void morse_get_status(morse *m, morse_status *st)
{
    pthread_mutex_lock(&m->m);
    *st = m->st;
    pthread_mutex_unlock(&m->m);
}

int morse_get_text(morse *m, char *out, int n)
{
    pthread_mutex_lock(&m->m);
    int l = m->tlen < n - 1 ? m->tlen : n - 1;
    memcpy(out, m->text + m->tlen - l, (size_t)l); /* newest part if it doesn't fit */
    out[l] = 0;
    pthread_mutex_unlock(&m->m);
    return l;
}
