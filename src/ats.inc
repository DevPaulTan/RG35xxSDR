/* ATS - auto scan (Select + A on the radio screen; off at every start).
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
 * Detection works on spec[] (the smoothed spectrum, one value per pixel):
 * a station = pixels at least ATS_EDGE_DB above the local noise floor, whose peak
 * is at least ATS_PEAK_DB above it. The local floor is the 25th percentile of
 * 32-pixel blocks (lowest of a block and its neighbours), so a noise hump or a
 * crowded broadcast band doesn't hide or invent stations. Where the dial goes
 * depends on the mode: AM/SAM/CW on the carrier, NFM/WFM on the middle, USB on the
 * lower edge (minus 300 Hz), LSB on the upper edge (plus 300 Hz); AM snaps to the
 * broadcast raster (9/10 kHz MW, 5 kHz SW, 8.33 kHz airband) and WFM to 50 kHz.
 * Each mode needs a minimum waterfall resolution (ats_max_res); when the view is
 * too wide ATS pauses and asks to zoom in. */

#define ATS_MAX      160
#define ATS_EDGE_DB  6.0f
#define ATS_PEAK_DB  12.0f
#define ATS_HOLD_DB  8.0f
#define ATS_GRACE_MS 2000   /* after a hop: audio + waterfall catch up */
#define ATS_QUIET_MS 3000   /* silence before moving on */
#define ATS_SETTLE_MS 2000  /* after the view changed: let the spectrum refill */

enum { ATS_SEEK, ATS_HOLD, ATS_PAUSE };

static int ats_state;              /* ATS_SEEK / ATS_HOLD / ATS_PAUSE */
static double ats_f[ATS_MAX];      /* dial frequency (kHz) per station found */
static float ats_lvl[ATS_MAX];     /* its peak above the floor (dB) */
static float ats_str[ATS_MAX];     /* its strength: peak above the whole view's noise floor (dB, smoothed) */
static float ats_gfloor;           /* the view's noise floor: quietest 32-px block */
static int ats_px[ATS_MAX];        /* its peak pixel (markers on the spectrum) */
static int ats_n;
static float ats_lf[W];            /* local noise floor per pixel */
static long long ats_station;      /* dial ATS tuned to (0 = none yet) */
static Uint32 ats_hop_t, ats_quiet_t, ats_settle_t, ats_detect_t;
static double ats_view_start = -1, ats_view_span = -1;
static int ats_why = -1;           /* pause reason last toasted */

static double ats_px_khz(double x) { return disp_start + x * disp_span / W; }

static double ats_res_khz(void)
{
    double r = disp_span / W;
    if (disp_n > 0 && disp_span / disp_n > r) r = disp_span / disp_n;
    return r;
}

/* coarsest waterfall resolution (kHz per bin/pixel) a mode can be tuned from */
static double ats_max_res(int m)
{
    switch (m) {
    case M_CW: return 0.25;
    case M_LSB: case M_USB: return 0.5;
    case M_NFM: return 6;
    case M_WFM: return 30;
    default: return 5;  /* AM, SAM: snapped to the broadcast raster */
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
            return fabs(g - khz) <= res * 0.75 + 0.6 ? g : round(khz);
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

static void ats_floor(void)
{
    enum { BS = 32, NB = W / BS };
    float p25[NB], tmp[BS];
    for (int b = 0; b < NB; b++) {
        memcpy(tmp, spec + b * BS, sizeof tmp);
        qsort(tmp, BS, sizeof *tmp, ats_cmpf);
        p25[b] = tmp[BS / 4];
    }
    memcpy(tmp, p25, sizeof p25); /* NB <= BS */
    qsort(tmp, NB, sizeof *tmp, ats_cmpf);
    ats_gfloor = tmp[NB / 5]; /* low but not the single quietest block */
    for (int x = 0; x < W; x++) {
        int b = x / BS;
        float f = p25[b];
        if (b > 0 && p25[b - 1] < f) f = p25[b - 1];
        if (b < NB - 1 && p25[b + 1] < f) f = p25[b + 1];
        ats_lf[x] = f;
    }
}

/* where the dial goes for a signal occupying pixels a..b with its peak at p */
static double ats_dial(int a, int b, int p, int m)
{
    if (m == M_USB) return ats_px_khz(a) - 0.3;
    if (m == M_LSB) return ats_px_khz(b) + 0.3;
    float pk = spec[p];
    double sx = 0, sw = 0;
    if (m == M_NFM || m == M_WFM) { /* middle of the part within 10 dB of the peak */
        int l = p, r = p;
        while (l > a && spec[l - 1] > pk - 10) l--;
        while (r < b && spec[r + 1] > pk - 10) r++;
        return ats_px_khz((l + r) / 2.0);
    }
    /* carrier: centroid of the pixels within 1.5 dB of the peak (flat tops when
     * zoomed in further than the bins) */
    for (int x = p; x >= a && spec[x] > pk - 1.5f; x--) { sx += x; sw++; }
    for (int x = p + 1; x <= b && spec[x] > pk - 1.5f; x++) { sx += x; sw++; }
    return ats_px_khz(sw > 0 ? sx / sw : p);
}

static void ats_detect(void)
{
    /* keep the last strengths so they can be smoothed per station */
    int pn = ats_n, ppx[ATS_MAX];
    float pstr[ATS_MAX];
    memcpy(ppx, ats_px, sizeof ppx);
    memcpy(pstr, ats_str, sizeof pstr);
    ats_n = 0;
    if (!spec_valid || disp_span <= 0) return;
    ats_floor();
    int m = st.mode;
    double res = ats_res_khz(), sep = ats_min_sep(m);
    double dc = -1; /* OpenWebRX centre spike (the SDR's DC offset) */
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        if (in.samp_rate > 0) dc = in.center_hz / 1000.0;
    }
    /* SSB voices come in bursts: bridge gaps shorter than ~0.8 kHz */
    int bridge = (m == M_USB || m == M_LSB) ? (int)(0.8 / (disp_span / W)) : 0;
    for (int x = 2; x < W - 2;) {
        if (spec[x] < ats_lf[x] + ATS_EDGE_DB) { x++; continue; }
        int a = x, b = x, p = x;
        for (;;) {
            while (b + 1 < W - 2 && spec[b + 1] >= ats_lf[b + 1] + ATS_EDGE_DB) b++;
            int g = b + 1;
            while (g < W - 2 && g - b <= bridge && spec[g] < ats_lf[g] + ATS_EDGE_DB) g++;
            if (bridge && g < W - 2 && g - b <= bridge && spec[g] >= ats_lf[g] + ATS_EDGE_DB) { b = g; continue; }
            break;
        }
        for (int i = a; i <= b; i++) if (spec[i] > spec[p]) p = i;
        x = b + 1;
        float lvl = spec[p] - ats_lf[p];
        if (lvl < ATS_PEAK_DB) continue;
        double pk = ats_px_khz(p);
        if (dc > 0 && b - a <= 3 && fabs(pk - dc) < 2 * res + 0.5) continue; /* DC spike, not a station */
        double f = ats_snap(ats_dial(a, b, p, m), m, res);
        if (f <= 0) continue;
        if (ats_n > 0 && f - ats_f[ats_n - 1] < sep) { /* too close: keep the stronger */
            if (lvl > ats_lvl[ats_n - 1]) { ats_f[ats_n - 1] = f; ats_lvl[ats_n - 1] = lvl; ats_px[ats_n - 1] = p; }
            continue;
        }
        if (ats_n == ATS_MAX) break;
        ats_f[ats_n] = f;
        ats_lvl[ats_n] = lvl;
        ats_px[ats_n] = p;
        ats_n++;
    }
    for (int i = 0; i < ats_n; i++) {
        float s = spec[ats_px[i]] - ats_gfloor;
        for (int k = 0; k < pn; k++)
            if (abs(ppx[k] - ats_px[i]) <= 3) { s = pstr[k] * 0.75f + s * 0.25f; break; }
        ats_str[i] = s;
    }
}

/* Is the station on the dial heard? Its passband must stand out of the floor in
 * the waterfall, and an active squelch must be open. */
static int ats_present(void)
{
    if (!spec_valid || disp_span <= 0) return 0;
    if (sql_active() && (is_owrx() ? r_smeter() < sql_db[st.sql] : sql_closed)) return 0;
    int plo, phi;
    passband(st.mode, st.bwi, &plo, &phi);
    double fk = st.freq / 1000.0, f0 = fk + plo / 1000.0, f1 = fk + phi / 1000.0;
    if (st.mode == M_CW) { f0 -= (plo + phi) / 2000.0; f1 -= (plo + phi) / 2000.0; }
    int x0 = freq_to_x(f0), x1 = freq_to_x(f1);
    if (x1 < x0 + 2) { x0--; x1++; }
    if (x0 < 0) x0 = 0;
    if (x1 > W - 1) x1 = W - 1;
    for (int x = x0; x <= x1; x++)
        if (spec[x] >= ats_lf[x] + ATS_HOLD_DB) return 1;
    return 0;
}

static void ats_pause(int why)
{
    static const char *msg[] = {
        "ATS waiting for the waterfall",
        "ATS: zoom in (R2) - stations too close together at this zoom",
        "ATS: no stations in view",
    };
    ats_state = ATS_PAUSE;
    if (why != ats_why) {
        ats_why = why;
        show_toast(msg[why]);
    }
}

/* tune to station i */
static void ats_go(int i)
{
    st.freq = llround(ats_f[i] * 1000);
    apply_tune(0);
    ats_station = st.freq; /* (after apply_tune: it may clamp the dial) */
    ats_state = ATS_SEEK;
    ats_hop_t = ats_quiet_t = SDL_GetTicks();
    ats_why = -1;
    if (getenv("SDR_ATS_DEBUG")) { /* dev aid: the list found, the one chosen marked with * */
        fprintf(stderr, "[ats] -> %.3f kHz (%d of %d):", st.freq / 1000.0, i + 1, ats_n);
        for (int k = 0; k < ats_n; k++) fprintf(stderr, " %s%.1f/%.0f/%.0f", k == i ? "*" : "", ats_f[k], ats_lvl[k], ats_str[k]);
        fprintf(stderr, "\n");
    }
    char m[48];
    snprintf(m, sizeof m, "ATS %d OF %d", i + 1, ats_n);
    show_toast(m);
}

/* next station above (dir > 0) or below the dial, wrapping round the view;
 * -1 when there is no other station */
static int ats_next(int dir)
{
    if (!ats_n) return -1;
    double fk = st.freq / 1000.0, eps = ats_min_sep(st.mode) / 2;
    if (dir > 0) {
        for (int i = 0; i < ats_n; i++) if (ats_f[i] > fk + eps) return i;
        return fabs(ats_f[0] - fk) > eps ? 0 : -1;
    }
    for (int i = ats_n - 1; i >= 0; i--) if (ats_f[i] < fk - eps) return i;
    return fabs(ats_f[ats_n - 1] - fk) > eps ? ats_n - 1 : -1;
}

/* Left / Right while ATS is on */
static void ats_seek(int dir)
{
    if (ats_state == ATS_PAUSE && ats_why == 1) { show_toast("ATS: zoom in (R2) - stations too close together at this zoom"); return; }
    ats_detect();
    int i = ats_next(dir);
    if (i < 0) { show_toast(ats_n ? "ATS: no other station in view" : "ATS: no stations in view"); return; }
    ats_go(i);
}

static void ats_toggle(void)
{
    ats_on = !ats_on;
    ats_station = 0;
    ats_why = -1;
    ats_state = ATS_SEEK;
    ats_settle_t = 0;
    show_toast(ats_on ? "ATS ON - scans the waterfall; LEFT / RIGHT = previous / next station" : "ATS OFF");
}

static void ats_poll(void)
{
    if (!ats_on) return;
    Uint32 now = SDL_GetTicks();
    if (r_status(NULL, 0) != KIWI_CONNECTED || disp_span <= 0 || !spec_valid) { ats_pause(0); return; }
    if (fabs(disp_start - ats_view_start) > disp_span / W || fabs(disp_span - ats_view_span) > 1e-6) { /* new band / zoom / receiver */
        ats_view_start = disp_start;
        ats_view_span = disp_span;
        ats_settle_t = now;
        ats_station = 0;
    }
    if (now - ats_settle_t < ATS_SETTLE_MS) return;
    if (ats_res_khz() > ats_max_res(st.mode)) { ats_n = 0; ats_pause(1); return; }
    if (now - ats_detect_t >= 300) {
        ats_detect_t = now;
        ats_detect();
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
    int i = ats_next(+1);
    if (i < 0) {
        if (!ats_n) ats_pause(2);
        ats_quiet_t = now; /* look again in a while */
        return;
    }
    ats_go(i);
}

/* small ticks at the top of the spectrum over every station ATS found */
static void ats_draw_marks(void)
{
    if (!ats_on || !ats_n) return;
    /* colour = strength above the view's noise floor: grey = weak (< 20 dB),
     * orange = medium, green = strong (>= 35 dB). The station on the dial gets
     * a bigger marker. */
    for (int i = 0; i < ats_n; i++) {
        int x = ats_px[i];
        uint32_t c = ats_str[i] >= 35 ? C_GOOD : ats_str[i] >= 20 ? C_WARN : 0xFF8A8F98u;
        if (llround(ats_f[i] * 1000) == st.freq) {
            fill(x - 4, SPEC_Y, 9, 2, c);
            fill(x - 3, SPEC_Y + 2, 7, 2, c);
            fill(x - 2, SPEC_Y + 4, 5, 2, c);
            fill(x - 1, SPEC_Y + 6, 3, 2, c);
            fill(x, SPEC_Y + 8, 1, 2, c);
        } else {
            fill(x - 2, SPEC_Y, 5, 2, c);
            fill(x - 1, SPEC_Y + 2, 3, 2, c);
            fill(x, SPEC_Y + 4, 1, 2, c);
        }
    }
}

/* ATS badge under the mode: outline grey = off, filled orange blinking = searching,
 * filled green blinking = just landed on a station (2 s check), filled green = on a station, outline orange blinking = paused / nothing found */
static void ats_draw_badge(int bx, int by)
{
    int bw = 23, bh = 11;
    uint32_t c;
    int filled;
    int blink = (SDL_GetTicks() / 500) % 2;
    if (!ats_on) { c = C_DIM; filled = 0; }
    else if (ats_state == ATS_HOLD) { c = C_GOOD; filled = 1; }
    else if (ats_state == ATS_PAUSE) { c = blink ? C_WARN : C_DIM; filled = 0; }
    else if (ats_station && SDL_GetTicks() - ats_hop_t < ATS_GRACE_MS) { c = C_GOOD; filled = blink; } /* just landed, checking */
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
