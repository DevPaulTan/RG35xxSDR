/* ATS - auto scan (Select + A on the radio screen; off by default, remembered in settings.cfg).
 *
 * Finds the stations in the waterfall that is on screen (any band, any zoom, both
 * KiwiSDR and OpenWebRX) and hops between them: it tunes to the next station up,
 * stays as long as the station is heard, and moves on after ATS_QUIET_MS of
 * silence (a closed squelch counts as silence). While ATS is on, Left / Right jump
 * to the next / previous station instead of tuning by one step. The waterfall view
 * is kept still while scanning (the dial moves inside it), so the scan covers
 * exactly what you see; L1/R1 and L2/R2 still change the band / zoom and ATS then
 * scans the new view.
 *
 * Past the last station in view it carries on in the same direction, it never wraps
 * back to the first one: the view moves on to the next stretch of
 * frequencies (KiwiSDR, SpyServer, zoomed in), the dongle goes to its next band page and
 * an OpenWebRX receiver to its next band - that one only on a Left / Right press, never by
 * the scan itself, because the band is shared with the other listeners. Both the presses
 * and the scan follow the direction pressed last; where the range ends a press stays on
 * the station and the scan turns round.
 *
 * What it looks at: the receiver's own FFT bins for the view when there are more
 * of them than screen pixels (OpenWebRX, dongle, SpyServer: src/atsfine.h), else
 * spec[] (the smoothed spectrum, one value per pixel). A station = bins at least
 * ATS_EDGE_DB above the local noise floor, whose peak is at least ATS_PEAK_DB above
 * it. The local floor is the 25th percentile of 20 blocks across the view (lowest
 * of a block and its neighbours), so a noise hump or a crowded broadcast band
 * doesn't hide or invent stations. Where the dial goes depends on the mode:
 * AM/SAM/CW on the carrier, NFM/WFM on the middle, USB on the lower edge (minus
 * 300 Hz), LSB on the upper edge (plus 300 Hz); AM snaps to the broadcast raster
 * (9/10 kHz MW, 5 kHz SW, 8.33 kHz airband) and WFM to 50 kHz.
 *
 * Each mode has a resolution (ats_max_res) below which a station can be placed
 * exactly. Coarser data (a KiwiSDR zoomed out: 1024 bins for up to 30 MHz) gives
 * thin-lined markers ("roughly here, may be several stations"). Landing on one on a
 * KiwiSDR takes a closer look: the waterfall is asked for a zoomed-in view around
 * it for a moment (not shown, the screen's zoom stays), the exact station is found
 * in it and the dial moves there (markers at any zoom, no visible
 * zoom change, at least 90% landings on the station). */

#define ATS_MAX      160
#define ATS_EDGE_DB  6.0f
#define ATS_PEAK_DB  12.0f
#define ATS_HOLD_DB  8.0f
#define ATS_GRACE_MS 2000   /* after a hop: audio + waterfall catch up */
#define ATS_QUIET_MS 3000   /* silence before moving on */
#define ATS_SETTLE_MS 2000  /* after the view changed: let the spectrum refill (longest wait) */
#define ATS_SETTLE_LINES 5  /* ... or this many lines at the new place, whichever is first */
#define ATS_PEEK_LINES 4    /* closer look (KiwiSDR): lines to average */
#define ATS_PEEK_MS  4000   /* closer look: give up (keep the rough dial) after this */

enum { ATS_SEEK, ATS_HOLD, ATS_PAUSE, ATS_PEEK };

/* one spectrum to search: n values, value i centred on start + i * span / n (kHz) */
typedef struct {
    const float *v;
    float *lf;     /* local noise floor per value (filled by ats_floor) */
    int n;
    double start, span;
    float gfloor;  /* the view's noise floor: a low block */
} ats_data;

/* stations found in one spectrum */
typedef struct {
    double f[ATS_MAX];   /* dial frequency (kHz) */
    double lo[ATS_MAX], hi[ATS_MAX]; /* the signal's extent (kHz) */
    float lvl[ATS_MAX];  /* peak above the local floor (dB) */
    float pk[ATS_MAX];   /* peak value */
    double pf[ATS_MAX];  /* peak frequency (kHz) */
    int n;
} ats_list;

static int ats_state;              /* ATS_SEEK / ATS_HOLD / ATS_PAUSE / ATS_PEEK */
static double ats_f[ATS_MAX];      /* dial frequency (kHz) per station found */
static double ats_lo[ATS_MAX], ats_hi[ATS_MAX]; /* its extent (kHz) */
static float ats_lvl[ATS_MAX];     /* its peak above the floor (dB) */
static float ats_str[ATS_MAX];     /* its strength as the S-meter would show it (dBm, smoothed) */
static float ats_snr[ATS_MAX];     /* its peak above the whole view's noise floor (dB, smoothed) */
static double ats_pf[ATS_MAX];     /* its peak frequency, kHz */
static double ats_mf[ATS_MAX];     /* its middle, kHz (smoothed): markers are drawn here against the live view */
static float ats_cal;              /* S-meter minus the spectrum's own level for the station on the dial (dB) ... */
static int ats_cal_n;              /* ... learned this many times on this receiver + mode (0 = not yet) */
static double ats_det_span = -1;   /* the view width the stations were found in */
static unsigned ats_settle_lines;  /* spec_lines when the view last changed */
static int ats_n;
static float ats_v[FINE_MAX], ats_lfv[FINE_MAX]; /* the spectrum searched last */
static ats_data ats_d = { ats_v, ats_lfv, 0, 0, 0, 0 };
static ats_list ats_found;
static long long ats_station;      /* dial ATS tuned to (0 = none yet) */
static Uint32 ats_hop_t, ats_quiet_t, ats_settle_t, ats_detect_t;
static double ats_view_start = -1, ats_view_span = -1;
static int ats_why = -1;           /* pause reason last toasted */
static int ats_coarse;             /* data too coarse to place stations exactly: rough (thin) markers */
static int ats_fine_used;          /* last search used the receiver's own bins */
/* KiwiSDR closer look */
static double kp_lo, kp_hi, kp_tol;
static Uint32 kp_t0;
static int kp_idx, kp_cnt;

static double ats_mk_lo, ats_mk_hi; /* rough marker the dial was last put on ... */
static long long ats_mk_f;          /* ... and the dial there (a closer look may land just outside it) */

/* going on past the edge of the view */
static int ats_dir = 1;            /* direction pressed last: the scan goes that way too */
static int ats_adv;                /* searching past the edge: -1 down, +1 up, 0 = not */
static int ats_adv_auto;           /* ... started by the scan, not by Left / Right */
static int ats_adv_moved;          /* the view (or the dongle's page) has been moved by it */
static int ats_adv_noband;         /* OpenWebRX: don't switch the band (scan, or switched once already) */
static int ats_adv_band;           /* OpenWebRX: waiting for the next band */
static Uint32 ats_adv_band_t;
static long long ats_adv_f;        /* the dial meanwhile: moved by anything else = search over */
static double ats_adv_from;        /* stations past this frequency (kHz) count */
static int ats_adv_empty;          /* views in a row without a station */
static int ats_turns;              /* ends of the range met since the last landing (scan) */
static struct { long long freq; int mode, bwi, step; } ats_org; /* where the search started */

static double ad_khz(const ats_data *d, double i) { return d->start + i * d->span / d->n; }

static double ats_res_khz(void)
{
    if (ats_fine_used) return ats_d.span / ats_d.n;
    double r = disp_span / W;
    if (disp_n > 0 && disp_span / disp_n > r) r = disp_span / disp_n;
    return r;
}

/* coarsest resolution (kHz per bin/pixel) a mode can be tuned from */
static double ats_max_res(int m)
{
    switch (m) {
    case M_CW: return 0.25;
    case M_LSB: case M_USB: return 0.5;
    case M_NFM: return 6;
    case M_WFM: return 30;
    default: return 2;  /* AM, SAM: snapped to the broadcast raster. (Was 5: with 3.7 kHz bins a
                         * shortwave carrier snapped to the wrong 5 kHz channel 4 times in 10.) */
    }
}

/* closest two candidates may be (kHz) */
static double ats_min_sep(int m)
{
    switch (m) {
    case M_CW: return 0.3;
    case M_LSB: case M_USB: return 2.5;
    case M_NFM: return 7;
    case M_WFM: return 100;
    default: return 4;
    }
}

static double ats_snap(double khz, int m, double res)
{
    if (m == M_AM || m == M_SAM) {
        if (khz >= 117975 && khz <= 137000) { /* airband: 8.33 kHz channels (25 kHz ones included) */
            double ch = 25.0 / 3;
            return 118000 + round((khz - 118000) / ch) * ch;
        }
        if (khz < 1800) { /* LW / MW: 9 kHz (Europe, Asia, Africa) or 10 kHz (Americas) */
            double a = round(khz / 9) * 9, b = round(khz / 10) * 10;
            double g = fabs(a - khz) <= fabs(b - khz) ? a : b;
            return fabs(g - khz) <= res + 1 ? g : round(khz);
        }
        if (khz < 30000) { /* shortwave broadcast: 5 kHz raster, else whole kHz */
            double g = round(khz / 5) * 5;
            if (fabs(g - khz) <= res * 0.75 + 0.6) return g;
        return res < 0.3 ? round(khz * 10) / 10 : round(khz); /* zoomed in far: 0.5 kHz off would be several pixels */
        }
        return round(khz * 10) / 10;
    }
    if (m == M_WFM) return round(khz / 50) * 50;
    if (m == M_CW) return round(khz * 100) / 100;
    return round(khz * 10) / 10;
}

static int ats_cmpf(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static void ats_floor(ats_data *d)
{
    enum { NB = 20 };
    static float tmp[FINE_MAX / NB + 64];
    float p25[NB], s[NB];
    for (int b = 0; b < NB; b++) {
        int b0 = b * d->n / NB, b1 = (b + 1) * d->n / NB, k = b1 - b0;
        memcpy(tmp, d->v + b0, (size_t)k * sizeof *tmp);
        qsort(tmp, (size_t)k, sizeof *tmp, ats_cmpf);
        p25[b] = tmp[k / 4];
    }
    memcpy(s, p25, sizeof s);
    qsort(s, NB, sizeof *s, ats_cmpf);
    d->gfloor = s[NB / 5]; /* low but not the single quietest block */
    for (int b = 0; b < NB; b++) {
        float f = p25[b];
        if (b > 0 && p25[b - 1] < f) f = p25[b - 1];
        if (b < NB - 1 && p25[b + 1] < f) f = p25[b + 1];
        for (int i = b * d->n / NB; i < (b + 1) * d->n / NB; i++) d->lf[i] = f;
    }
}

/* where the dial goes for a signal occupying a..b with its peak at p */
static double ats_dial(const ats_data *d, int a, int b, int p, int m)
{
    const float *v = d->v;
    double half = 0.5 * d->span / d->n; /* (a value covers its centre +- half) */
    if (m == M_USB) return ad_khz(d, a) - half - 0.3;
    if (m == M_LSB) return ad_khz(d, b) + half + 0.3;
    float pk = v[p];
    double sx = 0, sw = 0;
    if (m == M_NFM || m == M_WFM) { /* middle of the part within 10 dB of the peak */
        int l = p, r = p;
        while (l > a && v[l - 1] > pk - 10) l--;
        while (r < b && v[r + 1] > pk - 10) r++;
        return ad_khz(d, (l + r) / 2.0);
    }
    /* carrier: centroid of the values within 1.5 dB of the peak (flat tops when
     * zoomed in further than the bins) */
    for (int x = p; x >= a && v[x] > pk - 1.5f; x--) { sx += x; sw++; }
    for (int x = p + 1; x <= b && v[x] > pk - 1.5f; x++) { sx += x; sw++; }
    return ad_khz(d, sw > 0 ? sx / sw : p);
}

/* every station in d (its floor is worked out here) */
static void ats_find(ats_data *d, int m, ats_list *L)
{
    L->n = 0;
    if (d->n < 8 || d->span <= 0) return;
    ats_floor(d);
    const float *v = d->v;
    const float *lf = d->lf;
    int n = d->n;
    double bin = d->span / n, res = bin, sep = ats_min_sep(m);
    /* screen pixels are never sharper than the waterfall bins behind them */
    if (d == &ats_d && !ats_fine_used && disp_n > 0 && disp_span / disp_n > res) res = disp_span / disp_n;
    int coarse = res > ats_max_res(m);
    if (coarse && sep < 2 * res) sep = 2 * res; /* one marker per signal the data can tell apart */
    double dc = -1; /* OpenWebRX centre spike (the SDR's DC offset) */
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        if (in.samp_rate > 0) dc = in.center_hz / 1000.0;
    }
    /* SSB voices come in bursts: bridge gaps shorter than ~0.8 kHz */
    int bridge = (m == M_USB || m == M_LSB) ? (int)(0.8 / bin) : 0;
    for (int x = 2; x < n - 2;) {
        if (v[x] < lf[x] + ATS_EDGE_DB) { x++; continue; }
        int a = x, b = x, p = x;
        for (;;) {
            while (b + 1 < n - 2 && v[b + 1] >= lf[b + 1] + ATS_EDGE_DB) b++;
            int g = b + 1;
            while (g < n - 2 && g - b <= bridge && v[g] < lf[g] + ATS_EDGE_DB) g++;
            if (bridge && g < n - 2 && g - b <= bridge && v[g] >= lf[g] + ATS_EDGE_DB) { b = g; continue; }
            break;
        }
        for (int i = a; i <= b; i++) if (v[i] > v[p]) p = i;
        x = b + 1;
        float lvl = v[p] - lf[p];
        if (lvl < ATS_PEAK_DB) continue;
        double pk = ad_khz(d, p);
        if (dc > 0 && (b - a + 1) * bin <= 3 * res + 0.5 && fabs(pk - dc) < 2 * res + 0.5) continue; /* DC spike, not a station */
        double f = ats_snap(ats_dial(d, a, b, p, m), m, res);
        if (f <= 0) continue;
        double lo = ad_khz(d, a) - bin / 2, hi = ad_khz(d, b) + bin / 2;
        if (L->n > 0 && f - L->f[L->n - 1] < sep) { /* too close: keep the stronger, the extent of both */
            int k = L->n - 1;
            if (hi > L->hi[k]) L->hi[k] = hi;
            if (lvl > L->lvl[k]) { L->f[k] = f; L->lvl[k] = lvl; L->pk[k] = v[p]; L->pf[k] = pk; }
            continue;
        }
        if (L->n == ATS_MAX) break;
        int k = L->n++;
        L->f[k] = f;
        L->lo[k] = lo;
        L->hi[k] = hi;
        L->lvl[k] = lvl;
        L->pk[k] = v[p];
        L->pf[k] = pk;
    }
}

/* the spectrum to search now: the receiver's own bins when they are finer than the
 * screen and line up with the view, else spec[] */
static void ats_load(void)
{
    ats_fine_used = 0;
    pthread_mutex_lock(&fine.m);
    if (fine.n > W && fine.lines >= 3 && !getenv("SDR_ATS_PIXELS") /* dev aid: the old way, for comparing */ && disp_span > 0 && fabs(fine.span - disp_span) < disp_span * 1e-4 &&
        fabs(fine.start - disp_start) < disp_span / W) {
        memcpy(ats_v, fine.v, (size_t)fine.n * sizeof *ats_v);
        ats_d.n = fine.n;
        ats_d.start = fine.start;
        ats_d.span = fine.span;
        ats_fine_used = 1;
    }
    pthread_mutex_unlock(&fine.m);
    if (!ats_fine_used) {
        memcpy(ats_v, spec, sizeof spec);
        ats_d.n = W;
        ats_d.start = disp_start;
        ats_d.span = disp_span;
    }
}

/* signal strength at dial frequency f (kHz) in the spectrum searched last: the power in
 * the passband, as the S-meter measures it (pk = the station's peak: at least that) */
static float ats_level(double f, float pk)
{
    int plo, phi, n = ats_d.n;
    passband(st.mode, st.bwi, &plo, &phi);
    if (st.mode == M_CW) { int c = (plo + phi) / 2; plo -= c; phi -= c; }
    int a = (int)ceil((f + plo / 1000.0 - ats_d.start) / ats_d.span * n), b = (int)floor((f + phi / 1000.0 - ats_d.start) / ats_d.span * n);
    if (a < 0) a = 0;
    if (b > n - 1) b = n - 1;
    double s = 0;
    for (int i = a; i <= b; i++) s += pow(10, ats_v[i] / 10);
    float db = s > 0 ? (float)(10 * log10(s)) : pk;
    return db > pk ? db : pk;
}

/* where station i's marker belongs (kHz): where the needle goes when it is tuned; the
 * needle is at the edge of an SSB voice, so there it is the middle of the voice itself */
static double ats_middle(int i)
{
    if (st.mode != M_USB && st.mode != M_LSB) return ats_found.f[i];
    double bin = ats_d.span / ats_d.n, sw = 0, sx = 0;
    int a = (int)ceil((ats_found.lo[i] - ats_d.start) / bin), b = (int)floor((ats_found.hi[i] - ats_d.start) / bin);
    if (a < 0) a = 0;
    if (b > ats_d.n - 1) b = ats_d.n - 1;
    for (int x = a; x <= b; x++) {
        double w = ats_v[x] - (ats_found.pk[i] - 12);
        if (w > 0) { sw += w; sx += w * x; }
    }
    return sw > 0 ? ad_khz(&ats_d, sx / sw) : ats_found.pf[i];
}

/* the marker of the station on the dial, -1 = none */
static int ats_cur(void)
{
    double fk = st.freq / 1000.0, r = ats_res_khz(), bd = 0;
    int best = -1;
    for (int i = 0; i < ats_n; i++) {
        double d = fabs(ats_f[i] - fk);
        if (ats_coarse ? fk < ats_lo[i] - r || fk > ats_hi[i] + r : d > ats_min_sep(st.mode) / 2) continue;
        if (best < 0 || d < bd) { best = i; bd = d; }
    }
    return best;
}

/* The spectrum's levels are not the S-meter's on every receiver (other scale, FFT
 * window), so the difference is learned from the station on the dial and added to all. */
static void ats_learn_cal(void)
{
    static long long f0;
    static int m0 = -1, bwi0;
    static Uint32 t0;
    Uint32 now = SDL_GetTicks();
    if (st.mode != m0) ats_cal_n = 0;
    if (st.freq != f0 || st.mode != m0 || st.bwi != bwi0) { f0 = st.freq; m0 = st.mode; bwi0 = st.bwi; t0 = now; }
    if (now - t0 < 1500) return; /* meter and spectrum are still catching up with the dial */
    int i = ats_cur();
    double fk = st.freq / 1000.0;
    if (fk < disp_start || fk > disp_start + disp_span) return;
    /* no station there: the noise gives a first idea, until one is landed on */
    if (i < 0 && (ats_cal_n || ats_coarse)) return;
    float d = r_smeter() - ats_level(fk, i < 0 ? -200 : ats_found.pk[i]);
    if (d < -70 || d > 70) return; /* (no reading yet. K1RA's meter really is 35 dB above its waterfall) */
    ats_cal = ats_cal_n ? ats_cal + (d - ats_cal) * (ats_cal_n < 5 ? 0.4f : 0.1f) : d;
    if (ats_cal_n < 5) ats_cal_n++;
}

static void ats_detect(void)
{
    /* keep the last places and strengths so they can be smoothed per station */
    int pn = ats_n;
    double pmf[ATS_MAX];
    float pstr[ATS_MAX], psnr[ATS_MAX];
    memcpy(pmf, ats_mf, sizeof pmf);
    memcpy(pstr, ats_str, sizeof pstr);
    memcpy(psnr, ats_snr, sizeof psnr);
    ats_n = 0;
    if (!spec_valid || disp_span <= 0) return;
    ats_load();
    ats_find(&ats_d, st.mode, &ats_found);
    ats_coarse = ats_res_khz() > ats_max_res(st.mode);
    for (int i = 0; i < ats_found.n; i++) {
        ats_f[i] = ats_found.f[i];
        ats_lo[i] = ats_found.lo[i];
        ats_hi[i] = ats_found.hi[i];
        ats_lvl[i] = ats_found.lvl[i];
        ats_pf[i] = ats_found.pf[i];
    }
    ats_n = ats_found.n;
    ats_learn_cal();
    for (int i = 0; i < ats_n; i++) {
        double m = ats_middle(i), tol = 3 * disp_span / W;
        float s = ats_level(ats_f[i], ats_found.pk[i]) + (ats_cal_n ? ats_cal : 0);
        float q = ats_found.pk[i] - ats_d.gfloor;
        int b = -1; /* the same station in the last scan */
        for (int k = 0; k < pn; k++)
            if ((fabs(pmf[k] - m) <= tol || (pmf[k] >= ats_lo[i] && pmf[k] <= ats_hi[i])) &&
                (b < 0 || fabs(pmf[k] - m) < fabs(pmf[b] - m))) b = k;
        if (b >= 0) {
            s = pstr[b] * 0.75f + s * 0.25f;
            q = psnr[b] * 0.75f + q * 0.25f;
            if (st.mode == M_USB || st.mode == M_LSB) m = pmf[b] * 0.75 + m * 0.25; /* a voice's middle wanders */
        }
        ats_str[i] = s;
        ats_snr[i] = q;
        ats_mf[i] = m;
    }
    ats_det_span = disp_span;
}

/* Is the station on the dial heard? Its passband must stand out of the floor in
 * the spectrum searched last, and an active squelch must be open. */
static int ats_present(void)
{
    if (!spec_valid || disp_span <= 0 || ats_d.n <= 0) return 0;
    if (sql_active() && (is_owrx() ? r_smeter() < sql_db[st.sql] : sql_closed)) return 0;
    int plo, phi;
    passband(st.mode, st.bwi, &plo, &phi);
    double fk = st.freq / 1000.0, f0 = fk + plo / 1000.0, f1 = fk + phi / 1000.0;
    if (st.mode == M_CW) { f0 -= (plo + phi) / 2000.0; f1 -= (plo + phi) / 2000.0; }
    int n = ats_d.n;
    int x0 = (int)floor((f0 - ats_d.start) / ats_d.span * n + 0.5), x1 = (int)floor((f1 - ats_d.start) / ats_d.span * n + 0.5);
    if (x1 < x0 + 2) { x0--; x1++; }
    if (x0 < 0) x0 = 0;
    if (x1 > n - 1) x1 = n - 1;
    for (int x = x0; x <= x1; x++)
        if (ats_v[x] >= ats_lfv[x] + ATS_HOLD_DB) return 1;
    return 0;
}

static void ats_pause(int why)
{
    static const char *msg[] = {
        "ATS waiting for the waterfall",
        "", /* (was: zoom in - ATS now marks stations at any zoom) */
        "ATS: no stations in view",
    };
    ats_state = ATS_PAUSE;
    if (why != ats_why) {
        ats_why = why;
        show_toast(msg[why]);
    }
}

static void ats_landed(void)
{
    ats_station = st.freq; /* (after apply_tune: it may clamp the dial) */
    ats_state = ATS_SEEK;
    ats_hop_t = ats_quiet_t = SDL_GetTicks();
    ats_why = -1;
    ats_turns = 0;
}

static int ats_peek_open(int z, double c);
static int kp_verify; /* dev aid SDR_ATS_VERIFY: 1 = this look checks where the last one landed */
static int kp_restore; /* the screen's waterfall zoom is still to be asked back */

static void ats_peek_restore(void)
{
    if (!kp_restore) return;
    kp_restore = 0;
    if (is_band() || r_status(NULL, 0) != KIWI_CONNECTED) return;
    kiwi_set_wf(K, st.zoom, st.wf_center_req);
    wf_last_send = SDL_GetTicks();
    wf_send_pending = 0;
}

/* KiwiSDR closer look: ask for the zoomed-in waterfall around the rough station */
static int ats_peek_start(int i)
{
    if (is_band() || r_status(NULL, 0) != KIWI_CONNECTED) return 0;
    double maxk = kiwi_max_khz(K), need = ats_max_res(st.mode) * 0.6; /* AM: 0.9 kHz bins */
    if (maxk <= 0) return 0;
    int z = st.zoom + 1;
    while (z < KIWI_MAX_ZOOM && maxk / ldexp(1.0, z) / 1024 > need) z++;
    if (z > KIWI_MAX_ZOOM) return 0;
    kp_lo = ats_lo[i];
    kp_hi = ats_hi[i];
    kp_tol = ats_res_khz();
    kp_idx = i;
    kp_cnt = ats_n;
    return ats_peek_open(z, (ats_lo[i] + ats_hi[i]) / 2);
}

static int ats_peek_open(int z, double c)
{
    double ps, pspan;
    if (!kiwi_wf_predict(K, z, c, &ps, &pspan)) return 0;
    kp_restore = 0; /* (goes straight from one look to the next) */
    pthread_mutex_lock(&wq.m);
    kpeek.active = 1;
    kpeek.span = pspan;
    kpeek.screen_span = cur_span_khz();
    kpeek.n = kpeek.lines = 0;
    pthread_mutex_unlock(&wq.m);
    kiwi_set_wf(K, z, c);
    wf_last_send = SDL_GetTicks();
    wf_send_pending = 0;
    kp_t0 = SDL_GetTicks();
    ats_state = ATS_PEEK;
    return 1;
}

/* end the closer look; use = tune to what it found */
static void ats_peek_end(int use)
{
    static float kv[1024], klf[1024];
    pthread_mutex_lock(&wq.m);
    int was = kpeek.active, lines = kpeek.lines, n = kpeek.n;
    double start = kpeek.start, span = kpeek.span;
    memcpy(kv, kpeek.v, sizeof kv);
    kpeek.active = 0;
    kpeek.drop_until = SDL_GetTicks() + 3000; /* lines still on their way */
    pthread_mutex_unlock(&wq.m);
    if (!was) { /* (stopped by a zoom change) */
        if (ats_state == ATS_PEEK) ats_state = ATS_SEEK;
        kp_verify = 0;
        return;
    }
    /* the screen's waterfall back - from ats_poll, unless another closer look starts
     * first (two zoom changes at once stall the KiwiSDR's waterfall for seconds) */
    kp_restore = 1;
    if (use && st.freq != ats_station) { /* L1/R1 ... moved the dial meanwhile: don't drag it back */
        fprintf(stderr, "[ats] closer look dropped: the dial has moved to %.3f kHz\n", st.freq / 1000.0);
        use = 0;
    }
    if (!use) {
        kp_verify = 0;
        if (ats_state == ATS_PEEK) ats_state = ATS_SEEK;
        return;
    }
    double rough = st.freq / 1000.0;
    int best = -1, cands = 0;
    static ats_list L;
    if (kp_verify) { /* dev aid: where is the carrier really, seen with very fine bins? */
        kp_verify = 0;
        ats_data d = { kv, klf, n, start, span, 0 };
        if (lines >= 2 && n >= 64) ats_find(&d, st.mode, &L);
        for (int k = 0; k < (lines >= 2 ? L.n : 0); k++)
            if (fabs(L.f[k] - rough) <= 7 && (best < 0 || L.lvl[k] > L.lvl[best])) best = k;
        if (best >= 0) fprintf(stderr, "[ats-verify] landed %.3f kHz, station %.3f kHz (peak %.3f, %.2f kHz bins): %s\n", rough,
                               L.f[best], L.pf[best], span / n, fabs(L.f[best] - rough) <= 1 ? "ON" : "OFF");
        else fprintf(stderr, "[ats-verify] landed %.3f kHz, no carrier within 7 kHz (%.2f kHz bins): OFF\n", rough, span / n);
        ats_landed();
        return;
    }
    if (lines >= 2 && n >= 64) {
        ats_data d = { kv, klf, n, start, span, 0 };
        ats_find(&d, st.mode, &L);
        /* the signal under the rough marker: the strongest station inside its extent */
        for (int k = 0; k < L.n; k++) {
            if (L.pf[k] < kp_lo - kp_tol || L.pf[k] > kp_hi + kp_tol) continue;
            cands++;
            if (best < 0 || L.lvl[k] > L.lvl[best] + 3 ||
                (L.lvl[k] > L.lvl[best] - 3 && fabs(L.f[k] - rough) < fabs(L.f[best] - rough))) best = k;
        }
    }
    if (best >= 0) {
        st.freq = llround(L.f[best] * 1000);
        apply_tune(0);
        ats_mk_f = st.freq;
    }
    fprintf(stderr, "[ats] closer look %.0f-%.0f kHz: %d lines, %d stations, %d under the marker: %.3f -> %.3f kHz (%u ms)\n",
            kp_lo, kp_hi, lines, best >= 0 || lines >= 2 ? L.n : 0, cands, rough, st.freq / 1000.0,
            (unsigned)(SDL_GetTicks() - kp_t0));
    ats_landed();
    if (best >= 0 && getenv("SDR_ATS_VERIFY") && !is_band()) { /* dev aid: check it with 0.23 kHz bins */
        int z = KIWI_MAX_ZOOM < 7 ? KIWI_MAX_ZOOM : 7;
        kp_verify = 1;
        if (ats_peek_open(z, st.freq / 1000.0)) { kp_t0 = SDL_GetTicks(); return; }
        kp_verify = 0;
    }
    char m[64];
    if (best >= 0) snprintf(m, sizeof m, "ATS %d OF %d", kp_idx + 1, kp_cnt);
    else snprintf(m, sizeof m, "ATS %d OF %d - ROUGH (NO CLOSER LOOK)", kp_idx + 1, kp_cnt);
    show_toast(m);
}

/* tune to station i */
static void ats_go(int i)
{
    if (ats_state == ATS_PEEK) ats_peek_end(0);
    long long from = st.freq, to = llround(ats_f[i] * 1000);
    int m0 = st.mode;
    double pf = ats_pf[i];
    st.freq = to;
    auto_on_tune(from); /* Auto on: into another band = its mode + step, as when tuning by hand */
    if (st.mode != m0) { /* the dial goes elsewhere on the signal in another mode (carrier / voice edge) */
        ats_detect();
        int k = -1;
        for (int j = 0; j < ats_n; j++) if (k < 0 || fabs(ats_pf[j] - pf) < fabs(ats_pf[k] - pf)) k = j;
        if (k < 0 || fabs(ats_pf[k] - pf) > ats_min_sep(m0) + 2 * ats_res_khz()) { /* not a station in this mode */
            st.freq = to;
            apply_tune(0);
            ats_landed();
            return;
        }
        i = k;
        to = llround(ats_f[i] * 1000);
    }
    st.freq = to; /* (auto_on_tune may have nudged it) */
    apply_tune(0);
    ats_landed();
    ats_mk_lo = ats_lo[i];
    ats_mk_hi = ats_hi[i];
    ats_mk_f = st.freq;
    if (getenv("SDR_ATS_DEBUG")) { /* dev aid: the list found, the one chosen marked with * */
        fprintf(stderr, "[ats] -> %.3f kHz (%d of %d, %s):", st.freq / 1000.0, i + 1, ats_n,
                ats_coarse ? "rough" : ats_fine_used ? "receiver bins" : "pixels");
        for (int k = 0; k < ats_n; k++) fprintf(stderr, " %s%.1f/%.0f/%.0f", k == i ? "*" : "", ats_f[k], ats_lvl[k], ats_str[k]);
        fprintf(stderr, "\n");
    }
    char m[64];
    if (ats_coarse && ats_peek_start(i)) snprintf(m, sizeof m, "ATS %d OF %d - FINDING THE STATION", i + 1, ats_n);
    else if (ats_coarse) snprintf(m, sizeof m, "ATS %d OF %d - ROUGH, R2 ZOOMS IN TO FINE TUNE", i + 1, ats_n);
    else snprintf(m, sizeof m, "ATS %d OF %d", i + 1, ats_n);
    show_toast(m);
}

/* next station above (dir > 0) or below from (kHz); -1 = none further in this view */
static int ats_next(int dir, double from)
{
    double eps = ats_min_sep(st.mode) / 2;
    double up = from, dn = from;
    if (ats_coarse && ats_mk_f == st.freq) { /* a closer look can land just outside its rough marker: not that one again */
        if (ats_mk_hi > up) up = ats_mk_hi;
        if (ats_mk_lo < dn) dn = ats_mk_lo;
    }
    if (dir > 0) {
        for (int i = 0; i < ats_n; i++) if (ats_f[i] > from + eps && (!ats_coarse || ats_lo[i] > up)) return i;
    } else {
        for (int i = ats_n - 1; i >= 0; i--) if (ats_f[i] < from - eps && (!ats_coarse || ats_hi[i] < dn)) return i;
    }
    return -1;
}

/* wait for fresh waterfall lines before searching */
static void ats_settle_start(void)
{
    ats_settle_t = SDL_GetTicks();
    if (!ats_settle_t) ats_settle_t = 1;
    ats_settle_lines = spec_lines;
}

/* move only the view (the dial stays, so the station keeps playing); 0 = it can't go further */
static int ats_view_to(double c)
{
    double ps, pspan;
    if (is_band() ? !ox_view_predict(st.ozoom, c * 1000, &ps, &pspan) : !kiwi_wf_predict(K, st.zoom, c, &ps, &pspan)) return 0;
    if (fabs(ps - disp_start) < pspan * 0.02) return 0;
    st.wf_center_req = c;
    if (is_band()) ox_set_view(st.ozoom, c * 1000);
    else {
        kp_restore = 0; /* (this is the screen's waterfall again) */
        kiwi_set_wf(K, st.zoom, c);
        wf_last_send = SDL_GetTicks();
        wf_send_pending = 0;
    }
    wf_view_predict(ps, pspan);
    return 1;
}

/* dongle: the next band page. The dial has to go along (its tuner hears one page at a time). */
static int ats_next_page(int d)
{
    int pg = rtl_page_of(st.freq), nb = -1;
    long long cover = pg < 0 ? st.freq : d > 0 ? rpages[pg].hi : rpages[pg].lo;
    for (int i = 0; i < nrpages; i++) {
        const rtl_page *p = &rpages[i];
        if (d > 0 ? p->hi <= cover : p->lo >= cover) continue;
        if (nb < 0 || (d > 0 ? p->lo < rpages[nb].lo : p->hi > rpages[nb].hi)) nb = i;
    }
    if (nb < 0) return 0;
    const rtl_page *p = &rpages[nb];
    const band_def *was = pg >= 0 ? rpages[pg].b : NULL;
    long long old = st.freq, f = d > 0 ? p->lo : p->hi;
    if (d > 0 ? f < old : f > old) f = old; /* a page inside a band (AIR GUARD): never backwards */
    rpage_cur = nb;
    st.freq = f;
    if (p->b != was) { /* as L1/R1: the dongle's bands need very different modes */
        st.mode = p->b->mode;
        st.bwi = 0;
        auto_step();
        st.freq = f;
    }
    rtl_page_label(nb, band_label, sizeof band_label);
    band_msg_time = SDL_GetTicks();
    apply_tune(0);
    if (st.ozoom > 0) ats_view_to(d > 0 ? p->lo / 1000.0 + disp_span * 0.45 : p->hi / 1000.0 - disp_span * 0.45);
    ats_adv_from = f / 1000.0;
    if (f != old) ats_adv_from -= d * (ats_min_sep(st.mode) / 2 + 0.001); /* a station right on the edge counts */
    return 1;
}

/* one step past the edge of the view, direction ats_adv; 0 = the range ends here */
static int ats_advance(void)
{
    int d = ats_adv;
    double a = disp_start, span = disp_span, b = a + span;
    double lo = 0, hi = is_band() ? 0 : kiwi_max_khz(K); /* what the view can reach without retuning */
    owrx_info in;
    memset(&in, 0, sizeof in);
    if (is_band()) {
        ox_get_info(&in);
        lo = (in.center_hz - in.samp_rate / 2) / 1000.0;
        hi = (in.center_hz + in.samp_rate / 2) / 1000.0;
        int pg = is_rtl() ? rtl_page_of(st.freq) : -1;
        if (pg >= 0) {
            if (rpages[pg].lo / 1000.0 > lo) lo = rpages[pg].lo / 1000.0;
            if (rpages[pg].hi / 1000.0 < hi) hi = rpages[pg].hi / 1000.0;
        }
    }
    if (d > 0 ? b < hi - span * 0.02 : a > lo + span * 0.02) {
        double s = d > 0 ? b - span * 0.05 : a - span * 0.95; /* a little overlap: nothing falls between two views */
        if (!is_band() && ats_adv_empty >= 3) { /* KiwiSDR, a long quiet stretch between bands: go to the next band */
            int in_band = 0;
            double nx = -1;
            for (int i = 0; i < band_count(); i++) {
                double bl = band_at(i)->lo / 1000.0, bh = band_at(i)->hi / 1000.0;
                if (bh > s && bl < s + span) in_band = 1;
                if (d > 0 && bl >= s + span && (nx < 0 || bl < nx)) nx = bl;
                if (d < 0 && bh <= s && (nx < 0 || bh > nx)) nx = bh;
            }
            if (!in_band && nx > 0) s = d > 0 ? nx - span * 0.05 : nx - span * 0.95;
        }
        if (ats_view_to(s + span / 2)) return 1;
    }
    if (is_owrx()) {
        int n = owrx_profile_count(O), cur = owrx_profile_current(O);
        if (ats_adv_noband || cur < 0 || cur + d < 0 || cur + d >= n) return 0;
        if (pend_profile < 0 && req_profile < 0) owrx_band_step(d); /* keeps the 12 s between switches */
        ats_adv_band = 1;
        ats_adv_band_t = SDL_GetTicks();
        return 1;
    }
    if (is_rtl()) return ats_next_page(d);
    if (is_spy()) { /* its waterfall window follows the dial */
        double rl, rh;
        r_range(&rl, &rh);
        long long old = st.freq, f = llround((d > 0 ? hi : lo) * 1000);
        if (d > 0 ? f >= rh - 1000 || f <= old : f <= rl + 1000 || f >= old) return 0;
        double c0 = in.center_hz;
        st.freq = f;
        apply_tune(0);
        ox_get_info(&in);
        if (fabs(in.center_hz - c0) < in.samp_rate * 0.02) { /* the server's range ends here */
            st.freq = old;
            apply_tune(0);
            return 0;
        }
        ats_adv_from = f / 1000.0 - d * (ats_min_sep(st.mode) / 2 + 0.001);
        return 1;
    }
    return 0;
}

/* stop searching, back to the station it started from */
static void ats_adv_cancel(void)
{
    if (!ats_adv) return;
    ats_adv = 0;
    if (ats_adv_band && pend_profile >= 0) pend_profile = -1; /* band switch not sent yet: don't */
    ats_adv_band = 0;
    if (!ats_adv_moved) return;
    ats_adv_moved = 0;
    if (st.freq == ats_adv_f) { /* (else something else has tuned meanwhile) */
        st.freq = ats_org.freq;
        st.mode = ats_org.mode;
        st.bwi = ats_org.bwi;
        st.step = ats_org.step;
        rpage_cur = -1;
    }
    apply_tune(1);
}

static void ats_adv_step(void)
{
    int d = ats_adv;
    if (ats_advance()) {
        ats_adv_f = st.freq;
        if (!ats_adv_band) {
            ats_adv_moved = 1;
            ats_settle_start();
        }
        ats_state = ATS_SEEK;
        char m[64];
        double e = d > 0 ? disp_start + disp_span : disp_start;
        if (ats_adv_band) snprintf(m, sizeof m, "ATS: going on to the %s band", d > 0 ? "next" : "previous");
        else if (e < 30000) snprintf(m, sizeof m, "ATS: searching %s  %.0f kHz", d > 0 ? "up" : "down", e);
        else snprintf(m, sizeof m, "ATS: searching %s  %.2f MHz", d > 0 ? "up" : "down", e / 1000);
        show_toast(m);
        return;
    }
    /* the end of the range */
    int scan = ats_adv_auto;
    ats_adv_cancel();
    if (!scan) {
        show_toast(d > 0 ? "ATS: no more stations above" : "ATS: no more stations below");
        spy_blocked(); /* (a shared SpyServer: its window ends here - the panel says so) */
        return;
    }
    ats_dir = -d; /* the scan turns round and works its way back, station by station */
    ats_turns++;
    if (ats_turns == 1) show_toast(d > 0 ? "ATS: end of the range - scanning down" : "ATS: end of the range - scanning up");
    if (ats_turns % 2 == 0) { /* nothing in either direction: look again in a while */
        if (!ats_n) ats_pause(2);
        ats_quiet_t = SDL_GetTicks();
    }
}

/* search on from the dial; now = this view has been searched, go past its edge at once */
static void ats_adv_begin(int dir, int scan, int now)
{
    ats_adv = dir;
    ats_adv_auto = scan;
    ats_adv_moved = ats_adv_band = ats_adv_empty = 0;
    ats_adv_noband = scan;
    ats_adv_f = st.freq;
    ats_adv_from = st.freq / 1000.0;
    ats_org.freq = st.freq;
    ats_org.mode = st.mode;
    ats_org.bwi = st.bwi;
    ats_org.step = st.step;
    ats_state = ATS_SEEK;
    if (now) ats_adv_step();
}

/* Left / Right while ATS is on */
static void ats_seek(int dir, int repeat)
{
    if (ats_state == ATS_PEEK) ats_peek_end(0);
    ats_dir = dir;
    ats_turns = 0;
    if (ats_adv) {
        if (ats_adv == dir) { ats_adv_auto = 0; return; } /* already on its way */
        int moved = ats_adv_moved;
        ats_adv_cancel();
        if (moved) { /* back at the station it left: the other way from there */
            ats_settle_start();
            ats_adv_begin(dir, 0, 0);
            return;
        }
    }
    if (!spec_valid || (ats_settle_t && spec_lines - ats_settle_lines < ATS_SETTLE_LINES)) { /* the view is still filling */
        ats_adv_begin(dir, 0, 0);
        return;
    }
    ats_detect();
    int i = ats_next(dir, st.freq / 1000.0);
    if (i >= 0) { ats_go(i); return; }
    ats_adv_begin(dir, 0, 0);
    if (repeat && is_owrx()) ats_adv_noband = 1; /* holding the button never switches a shared band */
    ats_adv_step();
}

/* a favourite station was just saved here (Up + X + Y): ATS stays on this dial like on a
 * station it found itself - no search left running, no hop at once (H log 2026-12-14: every
 * save jumped to the next / previous station) */
static void ats_keep_here(void)
{
    if (!ats_on) return;
    if (ats_state == ATS_PEEK) ats_peek_end(0);
    ats_adv_cancel();
    Uint32 now = SDL_GetTicks();
    ats_station = st.freq;
    ats_hop_t = now;   /* the normal grace ... */
    ats_quiet_t = now; /* ... and quiet time before it would move on */
    ats_state = ATS_HOLD;
}

static void ats_toggle(void)
{
    if (ats_state == ATS_PEEK) ats_peek_end(0);
    ats_adv_cancel();
    ats_on = !ats_on;
    ats_fine_want = ats_on;
    ats_station = 0;
    ats_why = -1;
    ats_dir = 1;
    ats_turns = 0;
    ats_state = ATS_SEEK;
    ats_settle_t = 0;
    save_settings(); /* remembered at once */
    show_toast(ats_on ? "ATS ON - scans the waterfall; LEFT / RIGHT = previous / next station" : "ATS OFF");
}

/* a search past the edge of the view is on */
static void ats_adv_poll(void)
{
    Uint32 now = SDL_GetTicks();
    if (ats_adv_band) { /* OpenWebRX: the next band */
        if (pend_profile >= 0 || req_profile >= 0) {
            if (now - ats_adv_band_t > 30000) { ats_adv = ats_adv_band = 0; show_toast("ATS: the receiver didn't change its band"); }
            return;
        }
        /* it's here (owrx_poll has tuned to its usual frequency): search it from the edge */
        int d = ats_adv;
        owrx_info in;
        owrx_get_info(O, &in);
        ats_adv_begin(d, 0, 0);
        ats_adv_noband = 1; /* one press, one band */
        ats_adv_from = (in.center_hz - d * in.samp_rate / 2) / 1000.0;
        if (st.ozoom > 0 && ats_view_to(ats_adv_from + d * disp_span * 0.5)) ats_adv_moved = 1;
        ats_settle_start();
        return;
    }
    if (spec_lines - ats_settle_lines < ATS_SETTLE_LINES) return; /* never judge (and skip) a view not seen yet */
    ats_settle_t = 0;
    ats_detect_t = now;
    ats_detect();
    int i = ats_next(ats_adv, ats_adv_from);
    if (getenv("SDR_ATS_DEBUG"))
        fprintf(stderr, "[ats-on] %s from %.3f: view %.1f-%.1f kHz, %d stations, next %.3f\n", ats_adv > 0 ? "up" : "down",
                ats_adv_from, disp_start, disp_start + disp_span, ats_n, i >= 0 ? ats_f[i] : 0.0);
    if (i >= 0) {
        ats_adv = ats_adv_moved = 0;
        ats_go(i);
        return;
    }
    ats_adv_empty++;
    ats_adv_step();
}
static void ats_poll(void)
{
    ats_peek_restore();
    if (!ats_on) return;
    Uint32 now = SDL_GetTicks();
    if (fabs(disp_span - ats_det_span) > 1e-6) ats_n = 0; /* zoom / band changed: old markers go at once */
    int connected = r_status(NULL, 0) == KIWI_CONNECTED;
    if (!connected) ats_adv = ats_adv_band = ats_adv_moved = ats_cal_n = 0;
    if (ats_adv && !ats_adv_band && st.freq != ats_adv_f) ats_adv = ats_adv_moved = 0; /* L1/R1, band list ...: search over */
    if (!connected || disp_span <= 0 || !spec_valid) {
        if (ats_adv) return; /* the view has just moved on: its first line is coming */
        if (connected && ats_state != ATS_PEEK && view_hold_until && (Sint32)(view_hold_until - now) > VIEW_HOLD_MS - 3000)
            return; /* (any other jump: only worth a message when the lines are slow to come) */
        if (ats_state == ATS_PEEK) ats_peek_end(0);
        ats_pause(0);
        return;
    }
    if (fabs(disp_start - ats_view_start) > disp_span / W || fabs(disp_span - ats_view_span) > 1e-6) { /* new band / zoom / receiver */
        if (ats_state == ATS_PEEK) ats_peek_end(0);
        ats_view_start = disp_start;
        ats_view_span = disp_span;
        ats_settle_t = now;
        ats_settle_lines = spec_lines;
        ats_station = 0;
    }
    if (ats_state == ATS_PEEK) {
        pthread_mutex_lock(&wq.m);
        int lines = kpeek.lines;
        pthread_mutex_unlock(&wq.m);
        if (lines >= ATS_PEEK_LINES || now - kp_t0 >= ATS_PEEK_MS) ats_peek_end(1);
        return;
    }
    if (ats_adv) { ats_adv_poll(); return; }
    /* new view: scan as soon as a few lines have arrived there (the spectrum is
     * averaged over them), or after ATS_SETTLE_MS if lines are slow to come */
    if (now - ats_settle_t < ATS_SETTLE_MS && spec_lines - ats_settle_lines < ATS_SETTLE_LINES) return;
    if (now - ats_detect_t >= 300) {
        ats_detect_t = now;
        ats_detect();
        if (ats_settle_t && getenv("SDR_ATS_DEBUG")) /* dev aid: how long markers took after a view change */
            fprintf(stderr, "[ats-scan] %u ms, %u lines after the view change: %d stations\n", now - ats_settle_t,
                    spec_lines - ats_settle_lines, ats_n);
        ats_settle_t = 0;
    }
    if (ats_station != st.freq) { /* just switched on, or the dial was moved by something else */
        ats_station = st.freq;
        /* judge the dial now: a station already there is kept, a quiet dial hops at once */
        ats_hop_t = now - ATS_GRACE_MS;
        ats_quiet_t = now - ATS_QUIET_MS;
        ats_state = ATS_SEEK;
    }
    if (now - ats_hop_t < ATS_GRACE_MS) return;
    if (ats_present()) {
        ats_state = ATS_HOLD;
        ats_quiet_t = now;
        ats_why = -1;
        return;
    }
    if (ats_state == ATS_HOLD) { ats_state = ATS_SEEK; ats_quiet_t = now; } /* went quiet: start counting */
    if (now - ats_quiet_t < ATS_QUIET_MS) return;
    int i = ats_next(ats_dir, st.freq / 1000.0);
    if (i < 0) { ats_adv_begin(ats_dir, 1, 1); return; } /* nothing further in view: go on past its edge */
    ats_go(i);
}

/* a marker's colour: grey = weak: under S4, or little above the noise
 * (a noisy receiver's S-meter never goes that low); else the S-meter's colour at the top
 * of the bar for this strength */
#define ATS_WEAK_DBM -103.0f
#define ATS_WEAK_SNR 20.0f
#define ATS_GREY     0xFF8A8F98u
static uint32_t ats_colour(float dbm, float snr)
{
    if (dbm < ATS_WEAK_DBM || snr < ATS_WEAK_SNR) return ATS_GREY;
    int seg = (int)(meter_seg(dbm) + 0.5f) - 1;
    return meter_colour(seg < 0 ? 0 : seg, 27, 45);
}
/* one marker: a funnel (letter Y), two arms down to a stem. The tuned
 * one is big enough for the needle's triangle to sit in it, the needle runs down its stem. */
static void ats_funnel(int x, int cur, uint32_t c)
{
    int h = cur ? 7 : 4, th = ats_coarse ? 1 : 2; /* arm rows; thin lines = rough */
    for (int r = 0; r < h; r++) {
        int in = h - 1 - r; /* inner edge of the arms */
        fill(x - in - th + 1, SPEC_Y + r, th, 1, c);
        fill(x + in, SPEC_Y + r, th, 1, c);
    }
    if (cur) fill(x - 1, SPEC_Y + h, 3, 7, c);
    else fill(x, SPEC_Y + h, 1, 4, c);
}

/* markers at the top of the spectrum over every station ATS found */
static void ats_draw_marks(void)
{
    if (!ats_on || !ats_n || disp_span <= 0 || fabs(disp_span - ats_det_span) > 1e-6) return; /* zoomed: wait for the new scan */
    /* colour = signal strength in the S-meter's own colours: what the top of the bar
     * would show on that station (grey weak, green, yellow about S9, orange, red very
     * strong). The station on the dial gets a bigger marker.
     * When the data is too coarse to place stations exactly the markers have thin lines
     * (rough position, maybe several stations). */
    int ci = ats_cur();
    int cx = -1;
    uint32_t cc = 0;
    static Uint32 dbg_t;
    int dbg = getenv("SDR_ATS_DEBUG") && SDL_GetTicks() - dbg_t > 2000; /* dev aid: pixel of marker / strongest pixel near it, level */
    if (dbg) { dbg_t = SDL_GetTicks(); fprintf(stderr, "[ats-mark] needle %d, meter %.0f, cal %.1f:", freq_to_x(st.freq / 1000.0), r_smeter(), ats_cal); }
    for (int i = 0; i < ats_n; i++) {
        int cur = i == ci;
        int x = freq_to_x(ats_mf[i]); /* follows the view when it pans */
        if (cur && ats_mk_f == st.freq) x = freq_to_x(st.freq / 1000.0); /* landed on it: exactly on the needle */
        if (x < 0 || x >= W) continue;
        uint32_t c = ats_colour(ats_str[i], ats_snr[i]);
        if (dbg) {
            int m = x;
            for (int k = x - 4; k <= x + 4; k++) if (k >= 0 && k < W && spec[k] > spec[m]) m = k;
            fprintf(stderr, " %s%d/%d/%.0f%s", cur ? "*" : "", x, m, ats_str[i], c == ATS_GREY ? "g" : "");
        }
        if (cur) { cx = x; cc = c; } /* drawn last, on top of close neighbours */
        else ats_funnel(x, 0, c);
    }
    if (cx < 0 && ats_state == ATS_HOLD && ats_mk_f == st.freq) { /* still heard, but too weak for a marker just now */
        cx = freq_to_x(st.freq / 1000.0);
        cc = ATS_GREY;
    }
    if (cx >= 0) ats_funnel(cx, 1, cc);
    if (dbg) fprintf(stderr, "\n");
}

/* ATS badge under the mode: outline grey = off, filled orange blinking = searching
 * (or taking a closer look), filled green blinking = just landed on a station (2 s
 * check), filled green = on a station, outline orange blinking = paused / nothing found */
static void ats_draw_badge(int bx, int by)
{
    int bw = 23, bh = 11;
    uint32_t c;
    int filled;
    int blink = (SDL_GetTicks() / 500) % 2;
    if (!ats_on) { c = C_DIM; filled = 0; }
    else if (ats_state == ATS_HOLD) { c = C_GOOD; filled = 1; }
    else if (ats_state == ATS_PAUSE) { c = blink ? C_WARN : C_DIM; filled = 0; }
    else if (ats_state != ATS_PEEK && ats_station && SDL_GetTicks() - ats_hop_t < ATS_GRACE_MS) { c = C_GOOD; filled = blink; } /* just landed, checking */
    else { c = C_WARN; filled = blink; }
    if (filled) {
        fill(bx, by, bw, bh, c);
        text(bx + 3, by + 2, 1, C_PANEL, "ATS");
    } else {
        fill(bx, by, bw, 1, c);
        fill(bx, by + bh - 1, bw, 1, c);
        fill(bx, by, 1, bh, c);
        fill(bx + bw - 1, by, 1, bh, c);
        text(bx + 3, by + 2, 1, c, "ATS");
    }
}
