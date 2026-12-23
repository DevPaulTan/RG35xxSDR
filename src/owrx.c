#include "owrx.h"
#include "adpcm.h"
#include "json.h"
#include "textutil.h"
#include "ws.h"
#include "mono.h"
#include "atsfine.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_PROFILES 64
#define MAX_MODES 64
#define OUT_BINS 1024
#define FFT_PAD 10

typedef struct { char mod[16]; char underlying[16]; int digimode; } mode_info;

/* Audio ADPCM stream with "SYNC" blocks every 1001 data bytes. */
typedef struct {
    adpcm_state st;
    int phase;  /* 0 = looking for SYNC, 1 = reading state, 2 = data */
    int pos;
    uint8_t hdr[4];
    int left;
} sync_dec;

struct owrx {
    kiwi_callbacks cb;
    pthread_mutex_t lock;
    pthread_t thr;
    int running;
    volatile int stop;
    ws_conn *ws;

    char host[200], path[200];
    int port, tls;

    kiwi_state state;
    char msg[128];

    /* server config */
    owrx_info info;
    char raw_start_mod[32]; /* the server's own start_mod name (config updates leave it out when unchanged) */
    char raw_sdr_id[64];    /* likewise the SDR the current band is on */
    int fft_size;
    int fft_adpcm, audio_adpcm;
    char profile_ids[MAX_PROFILES][96];
    char profile_names[MAX_PROFILES][64];
    int nprofiles;
    mode_info modes[MAX_MODES];
    int nmodes;
    time_t last_profile_change;

    /* tuning */
    double freq_khz;
    char mode[16];
    int lo, hi;
    int dsp_started;

    float smeter;
    sync_dec aud[2]; /* [0] normal audio, [1] HD audio */
    struct {          /* HD stereo (type 6) ADPCM: "SYNC" + 8-byte state, then 1001 byte pairs */
        adpcm_state l, r;
        int phase, pos, left, half;
        uint8_t hdr[8], first;
    } st2;

    /* client-side waterfall zoom: show 1/2^vzoom of the band around vcenter */
    int vzoom;
    double vcenter;

    double squelch_db; /* -150 = off */
};

static void set_status(owrx *o, kiwi_state st, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_status(owrx *o, kiwi_state st, const char *fmt, ...)
{
    pthread_mutex_lock(&o->lock);
    if (!(o->state == KIWI_ERROR && st == KIWI_ERROR)) {
        o->state = st;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(o->msg, sizeof o->msg, fmt, ap);
        va_end(ap);
    }
    pthread_mutex_unlock(&o->lock);
}

/* Maps a server mode (possibly digital, e.g. ft8) to one we can play. */
static void map_mode(owrx *o, const char *m, char *out, size_t n)
{
    static const char *analog[] = { "am", "sam", "usb", "lsb", "cw", "nfm", "wfm", NULL };
    for (int i = 0; analog[i]; i++)
        if (!strcmp(m, analog[i])) { snprintf(out, n, "%s", m); return; }
    for (int i = 0; i < o->nmodes; i++)
        if (!strcmp(o->modes[i].mod, m) && o->modes[i].underlying[0]) {
            snprintf(out, n, "%s", o->modes[i].underlying);
            return;
        }
    if (!strcmp(m, "dmr") || !strcmp(m, "ysf") || !strcmp(m, "dstar") || !strcmp(m, "nxdn") || !strcmp(m, "m17"))
        snprintf(out, n, "nfm");
    else if (!strcmp(m, "bcfm"))
        snprintf(out, n, "wfm");
    else
        snprintf(out, n, "usb");
}

/* ---- outgoing ---- */

static void send_dsp_locked(owrx *o, int full)
{
    char cmd[400];
    double center = o->info.center_hz, half = o->info.samp_rate / 2;
    double f = o->freq_khz * 1000.0;
    int lo = o->lo, hi = o->hi;
    if (!strcmp(o->mode, "cw")) f -= (lo + hi) / 2.0; /* carrier at dial, tone = passband centre */
    long off = lround(f - center);
    if (half > 0) {
        if (off > half) off = (long)half;
        if (off < -half) off = (long)-half;
    }
    const char *mod = o->mode;
    if (!strcmp(mod, "sam") && !o->info.has_sam) mod = "am";
    /* WFM on OpenWebRX+: the BCFM decoder sends stereo (mono stations come as L = R);
     * the app mixes it to mono unless stereo is switched on. */
    if (!strcmp(mod, "wfm") && o->info.has_bcfm) mod = "bcfm";
    if (full)
        snprintf(cmd, sizeof cmd,
                 "{\"type\":\"dspcontrol\",\"params\":{\"low_cut\":%d,\"high_cut\":%d,\"offset_freq\":%ld,"
                 "\"mod\":\"%s\",\"squelch_level\":%.0f,\"secondary_mod\":false}}",
                 lo, hi, off, mod, o->squelch_db);
    else
        snprintf(cmd, sizeof cmd,
                 "{\"type\":\"dspcontrol\",\"params\":{\"low_cut\":%d,\"high_cut\":%d,\"offset_freq\":%ld,"
                 "\"mod\":\"%s\",\"squelch_level\":%.0f}}",
                 lo, hi, off, mod, o->squelch_db);
    ws_send_text(o->ws, cmd);
}

/* ---- incoming JSON ---- */

static void handle_config(owrx *o, jnode *v)
{
    pthread_mutex_lock(&o->lock);
    jnode *n;
    if ((n = json_get(v, "fft_size"))) o->fft_size = (int)n->num;
    if ((n = json_get(v, "fft_compression"))) o->fft_adpcm = n->str && !strcmp(n->str, "adpcm");
    if ((n = json_get(v, "audio_compression"))) o->audio_adpcm = n->str && !strcmp(n->str, "adpcm");
    if ((n = json_get(v, "samp_rate"))) o->info.samp_rate = n->num;
    /* (sdr_id too is only sent when it changed: a band on the same SDR comes without it) */
    if ((n = json_get(v, "sdr_id")) && n->str) snprintf(o->raw_sdr_id, sizeof o->raw_sdr_id, "%s", n->str);
    if ((n = json_get(v, "profile_id")) && n->str)
        snprintf(o->info.profile_id, sizeof o->info.profile_id, "%s|%s", o->raw_sdr_id, n->str);
    /* After a band switch OpenWebRX sends only the settings that CHANGED: a band with the
     * same start mode (or start frequency) as the last one comes without it. Missing
     * values are carried over instead of falling back to AM / the band centre (seen:
     * wrong mode with Auto on after picking a band on one receiver). */
    if ((n = json_get(v, "start_mod")) && n->str) snprintf(o->raw_start_mod, sizeof o->raw_start_mod, "%s", n->str);
    if ((n = json_get(v, "center_freq"))) {
        double prev_start = o->info.start_hz;
        o->info.center_hz = n->num;
        double half = o->info.samp_rate / 2, sf = json_num(v, "start_freq", 0);
        if (sf <= 0 && json_get(v, "start_offset_freq")) sf = o->info.center_hz + json_num(v, "start_offset_freq", 0);
        if (sf <= 0 && prev_start > 0 && (half <= 0 || fabs(prev_start - o->info.center_hz) <= half)) sf = prev_start;
        if (sf <= 0) sf = o->info.center_hz;
        o->info.start_hz = sf;
        map_mode(o, o->raw_start_mod[0] ? o->raw_start_mod : "am", o->info.start_mod, sizeof o->info.start_mod);
        fprintf(stderr, "owrx: band centre %.0f Hz, start %.0f Hz, start mode %s (%s)%s\n", o->info.center_hz, sf,
                o->info.start_mod, o->raw_start_mod[0] ? o->raw_start_mod : "none sent",
                json_get(v, "start_mod") ? "" : " - kept from the last band");
        o->info.gen++;
        /* Follow the server's suggestion until the UI tunes us; (re)start the demodulator. */
        o->freq_khz = sf / 1000.0;
        snprintf(o->mode, sizeof o->mode, "%s", o->info.start_mod);
        if (!strcmp(o->mode, "usb")) { o->lo = 300; o->hi = 2700; }
        else if (!strcmp(o->mode, "lsb")) { o->lo = -2700; o->hi = -300; }
        else if (!strcmp(o->mode, "wfm")) { o->lo = -75000; o->hi = 75000; }
        else if (!strcmp(o->mode, "cw")) { o->lo = 250; o->hi = 750; }
        else { o->lo = -4000; o->hi = 4000; }
        send_dsp_locked(o, 1);
        ws_send_text(o->ws, "{\"type\":\"dspcontrol\",\"action\":\"start\"}");
        o->dsp_started = 1;
        pthread_mutex_unlock(&o->lock);
        set_status(o, KIWI_CONNECTED, "Connected");
        return;
    }
    pthread_mutex_unlock(&o->lock);
}

static void handle_text(owrx *o, const char *text)
{
    if (!strncmp(text, "CLIENT DE SERVER", 16)) return;
    jnode *root = json_parse(text, NULL);
    if (!root) return;
    const char *type = json_str(root, "type", "");
    jnode *v = json_get(root, "value");

    if (!strcmp(type, "config") && v) {
        handle_config(o, v);
    } else if (!strcmp(type, "profiles") && v) {
        pthread_mutex_lock(&o->lock);
        o->nprofiles = 0;
        for (jnode *p = v->child; p && o->nprofiles < MAX_PROFILES; p = p->next) {
            snprintf(o->profile_ids[o->nprofiles], 96, "%s", json_str(p, "id", ""));
            snprintf(o->profile_names[o->nprofiles], 64, "%s", json_str(p, "name", "?"));
            ascii_fold(o->profile_names[o->nprofiles]);
            o->nprofiles++;
        }
        pthread_mutex_unlock(&o->lock);
    } else if (!strcmp(type, "modes") && v) {
        pthread_mutex_lock(&o->lock);
        o->nmodes = 0;
        for (jnode *m = v->child; m && o->nmodes < MAX_MODES; m = m->next) {
            mode_info *mi = &o->modes[o->nmodes++];
            snprintf(mi->mod, sizeof mi->mod, "%s", json_str(m, "modulation", ""));
            mi->digimode = !strcmp(json_str(m, "type", ""), "digimode");
            jnode *u = json_get(m, "underlying");
            jnode *u0 = json_at(u, 0);
            snprintf(mi->underlying, sizeof mi->underlying, "%s", u0 && u0->str ? u0->str : "");
            if (!strcmp(mi->mod, "sam")) o->info.has_sam = 1;
            if (!strcmp(mi->mod, "wfm")) o->info.has_wfm = 1;
            if (!strcmp(mi->mod, "bcfm") && !getenv("SDR_NO_BCFM")) o->info.has_bcfm = 1;
        }
        /* The demodulator may already be running as plain WFM (the modes list comes
         * after the first dspcontrol): switch it to BCFM now that we know it exists. */
        if (o->info.has_bcfm && !strcmp(o->mode, "wfm") && o->ws && o->dsp_started) send_dsp_locked(o, 0);
        pthread_mutex_unlock(&o->lock);
    } else if (!strcmp(type, "receiver_details") && v) {
        pthread_mutex_lock(&o->lock);
        snprintf(o->info.receiver_name, sizeof o->info.receiver_name, "%s", json_str(v, "receiver_name", ""));
        pthread_mutex_unlock(&o->lock);
    } else if (!strcmp(type, "clients") && v && v->t == J_NUM) { /* sent to everyone when the count changes */
        pthread_mutex_lock(&o->lock);
        o->info.clients = (int)v->num;
        pthread_mutex_unlock(&o->lock);
    } else if (!strcmp(type, "smeter") && v && v->t == J_NUM) {
        o->smeter = v->num > 0 ? (float)(10.0 * log10(v->num)) : -150.0f;
    } else if (!strcmp(type, "backoff")) {
        const char *reason = json_str(root, "reason", "too many clients");
        if (strstr(reason, "anned")) /* "Client address banned" (OpenWebRX+ anti-bot) */
            set_status(o, KIWI_ERROR, "Banned here for ~12 min (too many fast changes) - try another");
        else
            set_status(o, KIWI_ERROR, "Receiver busy: %s", reason);
        o->stop = 1;
    } else if (!strcmp(type, "sdr_error")) {
        set_status(o, KIWI_ERROR, "Receiver error: %s", v && v->str ? v->str : "?");
        o->stop = 1;
    } else if (!strcmp(type, "demodulator_error")) {
        fprintf(stderr, "owrx: demodulator error: %s\n", v && v->str ? v->str : "?");
    }
    json_free(root);
}

/* ---- incoming binary ---- */

/* Visible waterfall window (bins w0 .. w0+wn, start/span in Hz) for client-side
 * zoom vz around vc. Shared by handle_fft and owrx_view_predict so the app can
 * move the picture the moment it retunes, exactly where the next line will be. */
static void view_window(int fs, double sr, double center, int vz, double vc, int *w0p, int *wnp, double *startp,
                        double *spanp)
{
    while (vz > 0 && (fs >> vz) < 64) vz--;
    int wn = fs >> vz, w0 = 0;
    double span = sr / (double)(1 << vz), start = center - sr / 2;
    if (vz > 0) {
        double lo = center - sr / 2 + span / 2, hi = center + sr / 2 - span / 2;
        if (vc < lo) vc = lo;
        if (vc > hi) vc = hi;
        w0 = (int)lround((vc - span / 2 - (center - sr / 2)) / sr * fs);
        if (w0 < 0) w0 = 0;
        if (w0 > fs - wn) w0 = fs - wn;
        start = center - sr / 2 + (double)w0 * sr / fs;
        span = (double)wn * sr / fs; /* exactly what the shown bins cover */
    }
    *w0p = w0;
    *wnp = wn;
    *startp = start;
    *spanp = span;
}

int owrx_view_predict(owrx *o, int zoom, double center_hz, double *start_khz, double *span_khz)
{
    pthread_mutex_lock(&o->lock);
    int fs = o->fft_size;
    double center = o->info.center_hz, sr = o->info.samp_rate;
    pthread_mutex_unlock(&o->lock);
    if (fs <= 0 || sr <= 0) return 0;
    int w0, wn;
    double start, span;
    view_window(fs, sr, center, zoom < 0 ? 0 : zoom, center_hz, &w0, &wn, &start, &span);
    *start_khz = start / 1000.0;
    *span_khz = span / 1000.0;
    return 1;
}

static void handle_fft(owrx *o, const uint8_t *p, size_t n)
{
    pthread_mutex_lock(&o->lock);
    int fs = o->fft_size, adpcm = o->fft_adpcm;
    double center = o->info.center_hz, sr = o->info.samp_rate;
    int vz = o->vzoom;
    double vc = o->vcenter;
    pthread_mutex_unlock(&o->lock);
    if (fs <= 0 || sr <= 0) return;

    int w0, wn;
    double start, span;
    view_window(fs, sr, center, vz, vc, &w0, &wn, &start, &span);

    size_t frame = adpcm ? (size_t)(fs + FFT_PAD) / 2 : (size_t)fs * 4;
    float *db = malloc((size_t)fs * sizeof *db);
    int16_t *tmp = adpcm ? malloc((size_t)(fs + FFT_PAD + 2) * sizeof *tmp) : NULL;
    for (size_t off = 0; off + frame <= n; off += frame) {
        if (adpcm) {
            adpcm_state st = { 0, 0 };
            adpcm_decode(&st, p + off, frame, tmp);
            for (int i = 0; i < fs; i++) db[i] = tmp[i + FFT_PAD] / 100.0f;
        } else {
            for (int i = 0; i < fs; i++) memcpy(&db[i], p + off + (size_t)i * 4, 4);
        }
        float out[OUT_BINS];
        int nb = wn < OUT_BINS ? wn : OUT_BINS;
        for (int x = 0; x < nb; x++) {
            int b0 = w0 + x * wn / nb, b1 = w0 + (x + 1) * wn / nb;
            float m = -200;
            for (int b = b0; b < b1; b++)
                if (db[b] > m) m = db[b];
            out[x] = m;
        }
        if (o->cb.on_wf) o->cb.on_wf(o->cb.user, out, nb, start / 1000.0, span / 1000.0);
        ats_fine_feed(db + w0, wn, start / 1000.0, span / 1000.0, 0); /* ATS: every bin of the view */
    }
    free(db);
    free(tmp);
}

static void handle_audio(owrx *o, const uint8_t *p, size_t n, int hd)
{
    double rate = hd ? 48000 : 12000;
    static __thread int16_t *buf;
    static __thread size_t cap;
    if (n * 2 > cap) {
        free(buf);
        cap = n * 2 + 64;
        buf = malloc(cap * sizeof *buf);
    }
    size_t ns = 0;
    if (!o->audio_adpcm) {
        for (size_t i = 0; i + 1 < n; i += 2) buf[ns++] = (int16_t)(p[i] | (p[i + 1] << 8));
    } else {
        sync_dec *d = &o->aud[hd ? 1 : 0];
        static const char SY[4] = { 'S', 'Y', 'N', 'C' };
        for (size_t i = 0; i < n; i++) {
            uint8_t b = p[i];
            if (d->phase == 0) {
                if (b == (uint8_t)SY[d->pos]) {
                    if (++d->pos == 4) { d->phase = 1; d->pos = 0; }
                } else {
                    d->pos = b == 'S' ? 1 : 0;
                }
            } else if (d->phase == 1) {
                d->hdr[d->pos++] = b;
                if (d->pos == 4) {
                    int idx = (int16_t)(d->hdr[0] | (d->hdr[1] << 8));
                    int pred = (int16_t)(d->hdr[2] | (d->hdr[3] << 8));
                    d->st.index = idx < 0 ? 0 : idx > 88 ? 88 : idx;
                    d->st.prev = pred;
                    d->phase = 2;
                    d->pos = 0;
                    d->left = 1001;
                }
            } else {
                buf[ns++] = adpcm_sample(&d->st, b & 0x0f);
                buf[ns++] = adpcm_sample(&d->st, b >> 4);
                if (--d->left == 0) d->phase = 0;
            }
        }
    }
    if (ns && o->cb.on_audio) o->cb.on_audio(o->cb.user, buf, (int)ns, rate);
}

/* Type 6: HD stereo (OpenWebRX+ BCFM). Uncompressed: interleaved int16 L,R.
 * ADPCM: "SYNC", 8 bytes of state (L index, L predictor, R index, R predictor;
 * int16 LE), then 1001 pairs of bytes (one L byte, one R byte; 2 samples each),
 * then the next "SYNC" - as AudioEngine.decodeStereoWithSync. */
static void handle_stereo(owrx *o, const uint8_t *p, size_t n)
{
    { /* dev aid: SDR_DUMP6=file saves the raw type-6 payloads */
        static FILE *df;
        if (!df && getenv("SDR_DUMP6")) df = fopen(getenv("SDR_DUMP6"), "wb");
        if (df) { fwrite(p, 1, n, df); fflush(df); }
    }
    static __thread int16_t *buf;
    static __thread size_t cap;
    if (n * 2 + 8 > cap) {
        free(buf);
        cap = n * 2 + 64;
        buf = malloc(cap * sizeof *buf);
    }
    size_t ns = 0; /* int16 values (2 per frame) */
    if (!o->audio_adpcm) {
        for (size_t i = 0; i + 3 < n; i += 4) {
            buf[ns++] = (int16_t)(p[i] | (p[i + 1] << 8));
            buf[ns++] = (int16_t)(p[i + 2] | (p[i + 3] << 8));
        }
    } else {
        static const char SY[4] = { 'S', 'Y', 'N', 'C' };
        typeof(o->st2) *d = &o->st2;
        for (size_t i = 0; i < n; i++) {
            uint8_t b = p[i];
            if (d->phase == 0) {
                if (b == (uint8_t)SY[d->pos]) {
                    if (++d->pos == 4) { d->phase = 1; d->pos = 0; }
                } else {
                    d->pos = b == 'S' ? 1 : 0;
                }
            } else if (d->phase == 1) {
                d->hdr[d->pos++] = b;
                if (d->pos == 8) {
                    int v[4];
                    for (int k = 0; k < 4; k++) v[k] = (int16_t)(d->hdr[2 * k] | (d->hdr[2 * k + 1] << 8));
                    d->l.index = v[0] < 0 ? 0 : v[0] > 88 ? 88 : v[0];
                    d->l.prev = v[1];
                    d->r.index = v[2] < 0 ? 0 : v[2] > 88 ? 88 : v[2];
                    d->r.prev = v[3];
                    d->phase = 2;
                    d->pos = 0;
                    d->left = 1001;
                    d->half = 0;
                }
            } else if (!d->half) { /* L byte; wait for its R byte */
                d->first = b;
                d->half = 1;
            } else {
                d->half = 0;
                int16_t l0 = adpcm_sample(&d->l, d->first & 0x0f), l1 = adpcm_sample(&d->l, d->first >> 4);
                int16_t r0 = adpcm_sample(&d->r, b & 0x0f), r1 = adpcm_sample(&d->r, b >> 4);
                buf[ns++] = l0; buf[ns++] = r0;
                buf[ns++] = l1; buf[ns++] = r1;
                if (--d->left == 0) d->phase = 0;
            }
        }
    }
    int frames = (int)(ns / 2);
    if (!frames) return;
    if (o->cb.on_audio_lr) {
        o->cb.on_audio_lr(o->cb.user, buf, frames, 48000);
    } else if (o->cb.on_audio) { /* mix down in place */
        for (int i = 0; i < frames; i++) buf[i] = (int16_t)((buf[2 * i] + buf[2 * i + 1]) / 2);
        o->cb.on_audio(o->cb.user, buf, frames, 48000);
    }
}

/* ---- connection thread ---- */

static void *conn_main(void *arg)
{
    owrx *o = arg;
    char err[128], wspath[256];
    snprintf(wspath, sizeof wspath, "%s%sws/", o->path, o->path[strlen(o->path) - 1] == '/' ? "" : "/");
    ws_conn *c = ws_connect(o->host, o->port, wspath, o->tls, err, sizeof err);
    if (!c) {
        set_status(o, KIWI_ERROR, "%s", err);
        o->stop = 1;
        return NULL;
    }
    pthread_mutex_lock(&o->lock);
    o->ws = c;
    pthread_mutex_unlock(&o->lock);
    if (o->stop) ws_shutdown(c);

    ws_send_text(c, "SERVER DE CLIENT client=rg35xx-sdr type=receiver");
    ws_send_text(c, "{\"type\":\"connectionproperties\",\"params\":{\"output_rate\":12000,\"hd_output_rate\":48000}}");

    time_t started = mono_s();
    while (!o->stop) {
        const uint8_t *d;
        size_t n;
        int op = ws_recv(c, &d, &n);
        if (op <= 0) {
            if (!o->stop) set_status(o, KIWI_ERROR, op == 0 ? "Server closed the connection" : "Connection lost");
            o->stop = 1;
            break;
        }
        if (op == 1) {
            if (getenv("KIWI_DEBUG")) /* KIWI_DEBUG=2: whole messages */
                fprintf(stderr, "[owrx] %.*s\n", atoi(getenv("KIWI_DEBUG")) >= 2 ? 100000 : 200, (const char *)d);
            handle_text(o, (const char *)d);
        } else if (n >= 1) {
            switch (d[0]) {
            case 1: handle_fft(o, d + 1, n - 1); break;
            case 2: handle_audio(o, d + 1, n - 1, 0); break;
            case 4: handle_audio(o, d + 1, n - 1, 1); break;
            case 6: handle_stereo(o, d + 1, n - 1); break;
            default: break;
            }
        }
        if (!o->dsp_started && mono_s() - started > 20) {
            set_status(o, KIWI_ERROR, "No answer from receiver - try another");
            o->stop = 1;
        }
    }
    pthread_mutex_lock(&o->lock);
    o->ws = NULL;
    pthread_mutex_unlock(&o->lock);
    ws_close(c);
    return NULL;
}

owrx *owrx_create(const kiwi_callbacks *cb)
{
    owrx *o = calloc(1, sizeof *o);
    if (cb) o->cb = *cb;
    pthread_mutex_init(&o->lock, NULL);
    o->state = KIWI_IDLE;
    o->squelch_db = -150;
    return o;
}

void owrx_start(owrx *o, const char *host, int port, const char *base_path, int tls)
{
    owrx_stop(o);
    snprintf(o->host, sizeof o->host, "%s", host);
    snprintf(o->path, sizeof o->path, "%s", base_path && *base_path ? base_path : "/");
    o->port = port;
    o->tls = tls;
    o->stop = 0;
    o->dsp_started = 0;
    o->nprofiles = 0;
    o->nmodes = 0;
    o->fft_size = 0;
    o->smeter = -150;
    memset(o->aud, 0, sizeof o->aud);
    memset(&o->st2, 0, sizeof o->st2);
    int gen = o->info.gen;
    memset(&o->info, 0, sizeof o->info);
    o->info.gen = gen;
    o->raw_start_mod[0] = 0;
    o->raw_sdr_id[0] = 0;
    o->state = KIWI_IDLE;
    set_status(o, KIWI_CONNECTING, "Connecting to %s", host);
    pthread_create(&o->thr, NULL, conn_main, o);
    o->running = 1;
}

void owrx_stop(owrx *o)
{
    if (!o->running) return;
    o->stop = 1;
    pthread_mutex_lock(&o->lock);
    ws_shutdown(o->ws);
    pthread_mutex_unlock(&o->lock);
    pthread_join(o->thr, NULL);
    o->running = 0;
    pthread_mutex_lock(&o->lock);
    if (o->state != KIWI_ERROR) {
        o->state = KIWI_IDLE;
        snprintf(o->msg, sizeof o->msg, "Disconnected");
    }
    pthread_mutex_unlock(&o->lock);
}

void owrx_destroy(owrx *o)
{
    if (!o) return;
    owrx_stop(o);
    pthread_mutex_destroy(&o->lock);
    free(o);
}

void owrx_tune(owrx *o, double freq_khz, const char *mode, int lo, int hi)
{
    pthread_mutex_lock(&o->lock);
    o->freq_khz = freq_khz;
    snprintf(o->mode, sizeof o->mode, "%s", mode);
    o->lo = lo;
    o->hi = hi;
    if (o->ws && o->dsp_started) send_dsp_locked(o, 0);
    pthread_mutex_unlock(&o->lock);
}

kiwi_state owrx_status(owrx *o, char *msg, size_t msglen)
{
    pthread_mutex_lock(&o->lock);
    kiwi_state s = o->state;
    if (msg) snprintf(msg, msglen, "%s", o->msg);
    pthread_mutex_unlock(&o->lock);
    return s;
}

float owrx_smeter_db(owrx *o) { return o->smeter; }

void owrx_get_info(owrx *o, owrx_info *out)
{
    pthread_mutex_lock(&o->lock);
    *out = o->info;
    pthread_mutex_unlock(&o->lock);
}

int owrx_profile_count(owrx *o)
{
    pthread_mutex_lock(&o->lock);
    int n = o->nprofiles;
    pthread_mutex_unlock(&o->lock);
    return n;
}

void owrx_profile_name(owrx *o, int i, char *out, size_t n)
{
    pthread_mutex_lock(&o->lock);
    snprintf(out, n, "%s", i >= 0 && i < o->nprofiles ? o->profile_names[i] : "");
    pthread_mutex_unlock(&o->lock);
}

int owrx_profile_current(owrx *o)
{
    pthread_mutex_lock(&o->lock);
    int cur = -1;
    for (int i = 0; i < o->nprofiles; i++)
        if (!strcmp(o->profile_ids[i], o->info.profile_id)) cur = i;
    pthread_mutex_unlock(&o->lock);
    return cur;
}

void owrx_set_view(owrx *o, int zoom, double center_hz)
{
    pthread_mutex_lock(&o->lock);
    o->vzoom = zoom < 0 ? 0 : zoom;
    o->vcenter = center_hz;
    pthread_mutex_unlock(&o->lock);
}

int owrx_max_zoom(owrx *o)
{
    pthread_mutex_lock(&o->lock);
    int fs = o->fft_size, z = 0;
    pthread_mutex_unlock(&o->lock);
    while (z < 8 && (fs >> (z + 1)) >= 128) z++;
    return z;
}

void owrx_set_squelch(owrx *o, double db)
{
    pthread_mutex_lock(&o->lock);
    o->squelch_db = db;
    if (o->ws && o->dsp_started) send_dsp_locked(o, 0);
    pthread_mutex_unlock(&o->lock);
}

int owrx_select_profile(owrx *o, int i)
{
    time_t now = mono_s();
    pthread_mutex_lock(&o->lock);
    if (i >= 0 && i < o->nprofiles && o->ws) {
        char cmd[200];
        snprintf(cmd, sizeof cmd, "{\"type\":\"selectprofile\",\"params\":{\"profile\":\"%s\"}}", o->profile_ids[i]);
        if (getenv("KIWI_DEBUG")) fprintf(stderr, "[owrx send] %s\n", cmd);
        ws_send_text(o->ws, cmd);
        o->last_profile_change = now;
    }
    pthread_mutex_unlock(&o->lock);
    return 0;
}
