#include "kiwi.h"
#include "ws.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WF_BINS 1024
#define MAX_ZOOM 14

#include "adpcm.h"
#include "mono.h"

/* ---------- client ---------- */

struct kiwi {
    kiwi_callbacks cb;
    pthread_mutex_t lock;

    char host[256];
    int port;
    char ident[64];
    unsigned tstamp;

    pthread_t snd_thr, wf_thr;
    int threads_running;
    volatile int stop;
    ws_conn *snd, *wf;
    int snd_ready, wf_ready;

    kiwi_state state;
    char msg[128];

    /* tuning */
    double freq_khz;
    char mode[8];
    int lo, hi;
    int agc_on, man_gain;
    int zoom;
    double wf_center;

    /* server info */
    double max_khz;
    double version;
    int wf_cal;
    time_t users_asked;  /* last SET GET_USERS */
    int users, rx_chans; /* from MSG user_cb / rx_chans; -1 = not known yet */
    double audio_rate;
    float smeter;
    int cw_centered; /* server's CW passbands are centred on 0 and it adds the pitch itself */
    int tune_resent; /* tune sent again once audio flows (the first one gets lost) */

    long audio_samples, wf_frames;
};

static void set_status(kiwi *k, kiwi_state st, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#include <stdarg.h>
static void set_status(kiwi *k, kiwi_state st, const char *fmt, ...)
{
    pthread_mutex_lock(&k->lock);
    /* Keep the first error; later threads failing because of it are less informative. */
    if (!(k->state == KIWI_ERROR && st == KIWI_ERROR)) {
        k->state = st;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(k->msg, sizeof k->msg, fmt, ap);
        va_end(ap);
    }
    pthread_mutex_unlock(&k->lock);
}

static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '%' && s[1] && s[2]) {
            char hx[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hx, NULL, 16);
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = 0;
}

static void send_tune_locked(kiwi *k)
{
    char cmd[160];
    double f = k->freq_khz;
    int lo = k->lo, hi = k->hi;
    /* CW: the carrier at the dial is heard at the pitch = centre of the passband
     * the caller gives (e.g. 250..750 -> 500 Hz). Sent as plain USB with the dial
     * moved down by the pitch: KiwiSDR's own "cw" mode differs between firmware and
     * server settings (some shift the audio up by the pitch, some don't - HL5NTR
     * 1.902 doesn't, and a centred passband there left only a rumble under 250 Hz,
     * i.e. silence), while USB is the same on every KiwiSDR. */
    const char *mod = k->mode;
    if (strcmp(k->mode, "cw") == 0) {
        f -= (lo + hi) / 2 / 1000.0;
        mod = "usb";
    }
    snprintf(cmd, sizeof cmd, "SET mod=%s low_cut=%d high_cut=%d freq=%.3f", mod, lo, hi, f);
    ws_send_text(k->snd, cmd);
}

static void send_agc_locked(kiwi *k)
{
    char cmd[128];
    snprintf(cmd, sizeof cmd, "SET agc=%d hang=0 thresh=-100 slope=6 decay=1000 manGain=%d",
             k->agc_on ? 1 : 0, k->man_gain);
    ws_send_text(k->snd, cmd);
}

static double clamp_center(kiwi *k, int zoom, double cf)
{
    double span = k->max_khz / (double)(1 << zoom);
    if (cf < span / 2) cf = span / 2;
    if (cf > k->max_khz - span / 2) cf = k->max_khz - span / 2;
    return cf;
}

static void send_wf_locked(kiwi *k)
{
    char cmd[128];
    double cf = clamp_center(k, k->zoom, k->wf_center);
    if (k->version >= 1.329 || k->version == 0) {
        snprintf(cmd, sizeof cmd, "SET zoom=%d cf=%.3f", k->zoom, cf);
    } else {
        double span = k->max_khz / (double)(1 << k->zoom);
        double start = cf - span / 2;
        long counter = lround(start / k->max_khz * (double)(1 << MAX_ZOOM) * WF_BINS);
        snprintf(cmd, sizeof cmd, "SET zoom=%d start=%ld", k->zoom, counter);
    }
    ws_send_text(k->wf, cmd);
}

/* Parses "MSG k=v k=v ..." and handles keys relevant to this connection. */
/* user_cb: a JSON array, one {...} per receiver channel: a free one is just {"i":2}, one in use
 * has "n" (name), "f" (frequency) ... (seen live on sdr.k1vl.com 2026-12-22). Counts those in use. */
static int kiwi_count_users(const char *json)
{
    int n = 0;
    for (const char *p = json; (p = strchr(p, '{')); ) {
        const char *e = strchr(p, '}');
        if (!e) break;
        const char *f = strstr(p, "\"f\":");
        if (f && f < e) n++;
        p = e + 1;
    }
    return n;
}

static void handle_msg(kiwi *k, ws_conn *c, int is_snd, char *text)
{
    char *save = NULL;
    for (char *tok = strtok_r(text, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
        char *eq = strchr(tok, '=');
        char *val = "";
        if (eq) {
            *eq = 0;
            val = eq + 1;
        }

        if (!strcmp(tok, "too_busy")) {
            set_status(k, KIWI_ERROR, "Receiver busy: all %s slots taken", val);
            k->stop = 1;
        } else if (!strcmp(tok, "badp")) {
            if (strcmp(val, "0") != 0) {
                set_status(k, KIWI_ERROR, "Rejected (badp=%s): password needed or busy", val);
                k->stop = 1;
            }
        } else if (!strcmp(tok, "down")) {
            set_status(k, KIWI_ERROR, "Receiver is down");
            k->stop = 1;
        } else if (!strcmp(tok, "redirect")) {
            url_decode(val);
            set_status(k, KIWI_ERROR, "Redirected to %.90s", val);
            k->stop = 1;
        } else if (!strcmp(tok, "bandwidth")) {
            double bw = atof(val) / 1000.0;
            if (bw > 1000) {
                pthread_mutex_lock(&k->lock);
                k->max_khz = bw;
                pthread_mutex_unlock(&k->lock);
            }
        } else if (!strcmp(tok, "version_maj")) {
            pthread_mutex_lock(&k->lock);
            k->version = atoi(val) + fmod(k->version, 1.0);
            pthread_mutex_unlock(&k->lock);
        } else if (!strcmp(tok, "version_min")) {
            pthread_mutex_lock(&k->lock);
            k->version = floor(k->version) + atoi(val) / 1000.0;
            pthread_mutex_unlock(&k->lock);
        } else if (is_snd && !strcmp(tok, "load_cfg")) {
            /* passbands.cw.lo < 0 means the centred-CW convention (see send_tune_locked) */
            url_decode(val);
            const char *p = strstr(val, "\"cw\":{\"lo\":");
            if (p) {
                int lo = atoi(p + 11);
                pthread_mutex_lock(&k->lock);
                int was = k->cw_centered;
                k->cw_centered = lo < 0;
                if (was != k->cw_centered && k->snd_ready) send_tune_locked(k);
                pthread_mutex_unlock(&k->lock);
                if (getenv("KIWI_DEBUG")) fprintf(stderr, "[SND] cw passband lo=%d -> %s CW\n", lo, lo < 0 ? "centred" : "old-style");
            }
        } else if (!strcmp(tok, "rx_chans")) {
            k->rx_chans = atoi(val);
        } else if (!strcmp(tok, "user_cb")) {
            url_decode(val);
            if (getenv("KIWI_DEBUG")) fprintf(stderr, "[users] user_cb %.600s\n", val);
            k->users = kiwi_count_users(val);
        } else if (!strcmp(tok, "wf_cal")) {
            k->wf_cal = atoi(val);
        } else if (is_snd && !strcmp(tok, "audio_rate")) {
            char cmd[64];
            snprintf(cmd, sizeof cmd, "SET AR OK in=%d out=44100", atoi(val));
            ws_send_text(c, cmd);
        } else if (is_snd && !strcmp(tok, "sample_rate")) {
            char cmd[96];
            pthread_mutex_lock(&k->lock);
            k->audio_rate = atof(val);
            ws_send_text(c, "SET squelch=0 max=0");
            ws_send_text(c, "SET genattn=0");
            ws_send_text(c, "SET gen=0 mix=-1");
            snprintf(cmd, sizeof cmd, "SET ident_user=%s", k->ident);
            ws_send_text(c, cmd);
            send_tune_locked(k);
            send_agc_locked(k);
            ws_send_text(c, "SET keepalive");
            k->snd_ready = 1;
            pthread_mutex_unlock(&k->lock);
            set_status(k, KIWI_CONNECTED, "Connected");
        } else if (!is_snd && !strcmp(tok, "wf_setup")) {
            char cmd[96];
            pthread_mutex_lock(&k->lock);
            send_wf_locked(k);
            ws_send_text(c, "SET maxdb=-10 mindb=-110");
            ws_send_text(c, "SET wf_speed=4");
            /* Uncompressed: 1 byte per bin (~1 KB a line). The ADPCM waterfall of
             * current KiwiSDR firmware no longer decodes with the IMA decoder
             * (garbage picture, signals in the wrong place), so it isn't used. */
            ws_send_text(c, "SET wf_comp=0");
            ws_send_text(c, "SET interp=13");
            snprintf(cmd, sizeof cmd, "SET ident_user=%s", k->ident);
            ws_send_text(c, cmd);
            ws_send_text(c, "SET keepalive");
            k->wf_ready = 1;
            pthread_mutex_unlock(&k->lock);
        }
    }
}

static void handle_snd(kiwi *k, const uint8_t *d, size_t n)
{
    if (n < 10) return;
    int flags = d[3];
    int sm = (d[8] << 8) | d[9];
    k->smeter = 0.1f * sm - 127.0f;
    const uint8_t *p = d + 10;
    size_t plen = n - 10;
    if (flags & 0x08) return; /* stereo / IQ not used yet */
    if (!k->tune_resent) {
        /* The receiver resets the audio filter while the stream starts, so the tune
         * sent at connect time ends up ignored (a ~3 kHz passband until the next
         * retune). Send it again now that audio is flowing. */
        pthread_mutex_lock(&k->lock);
        k->tune_resent = 1;
        send_tune_locked(k);
        send_agc_locked(k);
        pthread_mutex_unlock(&k->lock);
    }

    static __thread adpcm_state st;
    static __thread int16_t *buf;
    static __thread size_t bufcap;
    size_t ns = (flags & 0x10) ? plen * 2 : plen / 2;
    if (ns > bufcap) {
        free(buf);
        bufcap = ns * 2;
        buf = malloc(bufcap * sizeof *buf);
    }
    if (flags & 0x10) {
        adpcm_decode(&st, p, plen, buf);
    } else {
        for (size_t i = 0; i < ns; i++) buf[i] = (int16_t)((p[2 * i] << 8) | p[2 * i + 1]);
    }
    k->audio_samples += (long)ns;
    if (k->cb.on_audio) k->cb.on_audio(k->cb.user, buf, (int)ns, k->audio_rate);
}

static void handle_wf(kiwi *k, const uint8_t *d, size_t n)
{
    if (n < 16) return;
    uint32_t x_bin = d[4] | (d[5] << 8) | (d[6] << 16) | ((uint32_t)d[7] << 24);
    uint32_t fz = d[8] | (d[9] << 8) | (d[10] << 16) | ((uint32_t)d[11] << 24);
    const uint8_t *p = d + 16;
    size_t plen = n - 16;

    int16_t raw[WF_BINS * 2 + 32];
    const int16_t *bins = raw;
    int nb;
    int compressed = (fz >> 16) & 1;
    if (compressed) {
        /* As KiwiSDR's own web client: u8-clamped decoder, reset per frame, and
         * the first 10 samples are the padding that lets the decoder settle. */
        if (plen * 2 > sizeof raw / sizeof raw[0]) return;
        adpcm_state st = { 0, 0 };
        adpcm_decode_u8(&st, p, plen, raw);
        bins = raw + 10;
        nb = (int)(plen * 2) - 10;
    } else { /* plain unsigned bytes (the first frame before wf_comp takes effect) */
        if (plen > sizeof raw / sizeof raw[0]) return;
        for (size_t i = 0; i < plen; i++) raw[i] = p[i];
        nb = (int)plen;
    }
    if (nb <= 0) return;
    if (nb > WF_BINS) nb = WF_BINS;

    float dbm[WF_BINS];
    for (int i = 0; i < nb; i++) {
        int v = bins[i];
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        dbm[i] = (float)(v - 255 + k->wf_cal);
    }

    pthread_mutex_lock(&k->lock);
    double maxk = k->max_khz;
    int zoom = (int)(fz & 0xffff);
    double span, start;
    if (zoom <= MAX_ZOOM) {
        span = maxk / (double)(1 << zoom);
        start = (double)x_bin * maxk / ((double)WF_BINS * (1 << MAX_ZOOM));
    } else {
        span = -1;
        start = -1;
    }
    if (span <= 0 || start < 0 || start + span > maxk * 1.001) {
        span = maxk / (double)(1 << k->zoom);
        start = clamp_center(k, k->zoom, k->wf_center) - span / 2;
    }
    pthread_mutex_unlock(&k->lock);

    k->wf_frames++;
    if (k->cb.on_wf) k->cb.on_wf(k->cb.user, dbm, nb, start, span);
}

static void *conn_thread(void *arg, int is_snd)
{
    kiwi *k = arg;
    char path[64], err[128];
    snprintf(path, sizeof path, "/%u/%s", k->tstamp, is_snd ? "SND" : "W/F");

    ws_conn *c = ws_connect(k->host, k->port, path, 0, err, sizeof err);
    if (!c) {
        set_status(k, KIWI_ERROR, "%s", err);
        k->stop = 1;
        return NULL;
    }
    pthread_mutex_lock(&k->lock);
    if (is_snd) k->snd = c;
    else k->wf = c;
    int stopping = k->stop;
    pthread_mutex_unlock(&k->lock);
    if (stopping) ws_shutdown(c);

    ws_send_text(c, "SET auth t=kiwi p=#");

    time_t last_keepalive = mono_s(), started = last_keepalive;
    while (!k->stop) {
        const uint8_t *d;
        size_t n;
        int op = ws_recv(c, &d, &n);
        if (op <= 0) {
            if (!k->stop)
                set_status(k, KIWI_ERROR, op == 0 ? "Server closed the connection" : "Connection lost");
            k->stop = 1;
            break;
        }
        if (n < 3) continue;
        if (!memcmp(d, "MSG", 3)) {
            if (getenv("KIWI_DEBUG")) fprintf(stderr, "[%s] %.300s\n", is_snd ? "SND" : "W/F", (const char *)d);
            char *text = malloc(n);
            memcpy(text, d + 4, n - 4);
            text[n - 4] = 0;
            handle_msg(k, c, is_snd, text);
            free(text);
        } else if (is_snd && !memcmp(d, "SND", 3)) {
            handle_snd(k, d, n);
        } else if (!is_snd && !memcmp(d, "W/F", 3)) {
            handle_wf(k, d, n);
        }
        time_t now = mono_s();
        if (is_snd && !k->snd_ready && now - started > 15) {
            set_status(k, KIWI_ERROR, "No answer from receiver - try again or pick another");
            k->stop = 1;
            break;
        }
        if (now != last_keepalive && (is_snd ? k->snd_ready : k->wf_ready)) {
            ws_send_text(c, "SET keepalive");
            last_keepalive = now;
            /* listeners, as the KiwiSDR's own page does: asked over this connection every
             * 5 s, answered with MSG user_cb (the receiver never says it unasked) */
            if (is_snd && now - k->users_asked >= 5) {
                ws_send_text(c, "SET GET_USERS");
                k->users_asked = now;
            }
        }
    }

    pthread_mutex_lock(&k->lock);
    if (is_snd) { k->snd = NULL; k->snd_ready = 0; }
    else { k->wf = NULL; k->wf_ready = 0; }
    pthread_mutex_unlock(&k->lock);
    ws_close(c);
    return NULL;
}

static void *snd_main(void *arg) { return conn_thread(arg, 1); }

static void *wf_main(void *arg)
{
    kiwi *k = arg;
    /* Let the audio connection claim the channel first; the waterfall joins it. */
    for (int i = 0; i < 50 && !k->stop && !k->snd_ready; i++) usleep(100000);
    if (k->stop) return NULL;
    return conn_thread(arg, 0);
}

kiwi *kiwi_create(const kiwi_callbacks *cb)
{
    kiwi *k = calloc(1, sizeof *k);
    k->users = k->rx_chans = -1;
    if (cb) k->cb = *cb;
    pthread_mutex_init(&k->lock, NULL);
    k->freq_khz = 7100;
    strcpy(k->mode, "lsb");
    k->lo = -2700;
    k->hi = -300;
    k->agc_on = 1;
    k->man_gain = 50;
    k->zoom = 6;
    k->wf_center = 7100;
    k->max_khz = 30000;
    k->state = KIWI_IDLE;
    return k;
}

void kiwi_start(kiwi *k, const char *host, int port, const char *ident)
{
    kiwi_stop(k);
    snprintf(k->host, sizeof k->host, "%s", host);
    k->port = port;
    snprintf(k->ident, sizeof k->ident, "%s", ident);
    for (char *p = k->ident; *p; p++)
        if (*p == ' ') *p = '_';
    k->tstamp = (unsigned)time(NULL) ^ ((unsigned)getpid() << 8);
    k->stop = 0;
    k->snd_ready = k->wf_ready = 0;
    k->version = 0;
    k->wf_cal = -13;
    k->audio_rate = 12000;
    k->smeter = -127;
    k->cw_centered = 1; /* current firmware; corrected from load_cfg */
    k->tune_resent = 0;
    /* listeners: the client is reused for every KiwiSDR - without this the last receiver's
     * count/max showed until the new one answered; and ask at once, not up to 5 s later */
    k->users = k->rx_chans = -1;
    k->users_asked = 0;
    k->state = KIWI_IDLE;
    set_status(k, KIWI_CONNECTING, "Connecting to %s:%d", host, port);
    pthread_create(&k->snd_thr, NULL, snd_main, k);
    pthread_create(&k->wf_thr, NULL, wf_main, k);
    k->threads_running = 1;
}

void kiwi_stop(kiwi *k)
{
    if (!k->threads_running) return;
    k->stop = 1;
    pthread_mutex_lock(&k->lock);
    ws_shutdown(k->snd);
    ws_shutdown(k->wf);
    pthread_mutex_unlock(&k->lock);
    pthread_join(k->snd_thr, NULL);
    pthread_join(k->wf_thr, NULL);
    k->threads_running = 0;
    pthread_mutex_lock(&k->lock);
    if (k->state != KIWI_ERROR) {
        k->state = KIWI_IDLE;
        snprintf(k->msg, sizeof k->msg, "Disconnected");
    }
    pthread_mutex_unlock(&k->lock);
}

void kiwi_destroy(kiwi *k)
{
    if (!k) return;
    kiwi_stop(k);
    pthread_mutex_destroy(&k->lock);
    free(k);
}

void kiwi_tune(kiwi *k, double freq_khz, const char *mode, int lo, int hi)
{
    pthread_mutex_lock(&k->lock);
    k->freq_khz = freq_khz;
    snprintf(k->mode, sizeof k->mode, "%s", mode);
    k->lo = lo;
    k->hi = hi;
    if (k->snd_ready) send_tune_locked(k);
    pthread_mutex_unlock(&k->lock);
}

int kiwi_wf_predict(kiwi *k, int zoom, double center_khz, double *start_khz, double *span_khz)
{
    if (zoom < 0) zoom = 0;
    if (zoom > MAX_ZOOM) zoom = MAX_ZOOM;
    pthread_mutex_lock(&k->lock);
    double maxk = k->max_khz;
    double cf = maxk > 0 ? clamp_center(k, zoom, center_khz) : 0;
    pthread_mutex_unlock(&k->lock);
    if (maxk <= 0) return 0;
    *span_khz = maxk / (double)(1 << zoom);
    *start_khz = cf - *span_khz / 2;
    return 1;
}

void kiwi_set_wf(kiwi *k, int zoom, double center_khz)
{
    if (zoom < 0) zoom = 0;
    if (zoom > MAX_ZOOM) zoom = MAX_ZOOM;
    pthread_mutex_lock(&k->lock);
    k->zoom = zoom;
    k->wf_center = center_khz;
    if (getenv("SDR_ATS_DEBUG")) fprintf(stderr, "[kiwi] waterfall zoom %d centre %.3f%s\n", zoom, center_khz, k->wf_ready ? "" : " (not ready)");
    if (k->wf_ready) send_wf_locked(k);
    pthread_mutex_unlock(&k->lock);
}

void kiwi_set_agc(kiwi *k, int on, int man_gain)
{
    pthread_mutex_lock(&k->lock);
    k->agc_on = on;
    k->man_gain = man_gain;
    if (k->snd_ready) send_agc_locked(k);
    pthread_mutex_unlock(&k->lock);
}

kiwi_state kiwi_status(kiwi *k, char *msg, size_t msglen)
{
    pthread_mutex_lock(&k->lock);
    kiwi_state s = k->state;
    if (msg) snprintf(msg, msglen, "%s", k->msg);
    pthread_mutex_unlock(&k->lock);
    return s;
}

float kiwi_smeter_dbm(kiwi *k) { return k->smeter; }

int kiwi_users(kiwi *k, int *max)
{
    if (!k) { if (max) *max = -1; return -1; }
    if (max) *max = k->rx_chans;
    return k->users;
}

double kiwi_max_khz(kiwi *k)
{
    pthread_mutex_lock(&k->lock);
    double m = k->max_khz;
    pthread_mutex_unlock(&k->lock);
    return m;
}

void kiwi_stats(kiwi *k, long *audio_samples, long *wf_frames, double *audio_rate)
{
    *audio_samples = k->audio_samples;
    *wf_frames = k->wf_frames;
    *audio_rate = k->audio_rate;
}
