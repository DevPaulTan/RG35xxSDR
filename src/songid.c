/* Song recognition: Shazam-compatible fingerprint + lookup.
 *
 * The fingerprint follows the format the Shazam apps send, as documented by
 * the open-source SongRec project (reverse engineering by marin-m): 16 kHz mono,
 * a 2048-point FFT every 128 samples (Hann window), peaks that stand out from
 * their neighbours in frequency and time, kept in 4 frequency bands and packed
 * into a small binary "signature". Own implementation from that description.
 *
 * Only the fingerprint is sent - never the audio. Geolocation and time zone in
 * the request are fixed placeholders (not the user's). */
#define _GNU_SOURCE /* strcasestr */
#include "songid.h"
#include "json.h"
#include "ws.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#define SR      16000
#define NCAP    (SR * SONGID_SECONDS)
#define NFFT    2048
#define NBIN    1025
#define RING    256

/* ---------------- capture ---------------- */

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static int state = SID_IDLE;
static unsigned gen;              /* bumped on start / cancel */
static int16_t cap_buf[NCAP];
static int cap_n;
static songid_result result;
static int have_result;

/* resampler: low-pass (when the input is faster than 16 kHz) + linear */
static double rs_rate, rs_step, rs_t, rs_prev;
#define NTAP 33
static float rs_h[NTAP], rs_hist[NTAP];
static int rs_hi, rs_fir;

static void rs_setup(double rate)
{
    rs_rate = rate;
    rs_step = rate / SR;
    rs_t = 0;
    rs_prev = 0;
    rs_hi = 0;
    memset(rs_hist, 0, sizeof rs_hist);
    rs_fir = rate > SR * 1.05;
    if (rs_fir) { /* windowed sinc, cut-off 7 kHz */
        double fc = 7000.0 / rate, sum = 0;
        for (int i = 0; i < NTAP; i++) {
            int m = i - NTAP / 2;
            double x = m ? sin(2 * M_PI * fc * m) / (M_PI * m) : 2 * fc;
            double w = 0.54 - 0.46 * cos(2 * M_PI * i / (NTAP - 1));
            rs_h[i] = (float)(x * w);
            sum += x * w;
        }
        for (int i = 0; i < NTAP; i++) rs_h[i] = (float)(rs_h[i] / sum);
    }
}

static void *worker(void *arg);

void songid_feed(const int16_t *s, int n, double rate)
{
    if (state != SID_LISTEN) return; /* cheap check without the lock */
    pthread_mutex_lock(&mx);
    if (state != SID_LISTEN || rate < 4000) { pthread_mutex_unlock(&mx); return; }
    if (fabs(rate - rs_rate) > 1) rs_setup(rate);
    for (int i = 0; i < n && cap_n < NCAP; i++) {
        double x = s[i];
        if (rs_fir) {
            rs_hist[rs_hi] = (float)x;
            double y = 0;
            for (int k = 0; k < NTAP; k++) y += rs_h[k] * rs_hist[(rs_hi - k + NTAP) % NTAP];
            rs_hi = (rs_hi + 1) % NTAP;
            x = y;
        }
        while (rs_t <= 1.0 && cap_n < NCAP) {
            double v = rs_prev + (x - rs_prev) * rs_t;
            cap_buf[cap_n++] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            rs_t += rs_step;
        }
        rs_t -= 1.0;
        rs_prev = x;
    }
    if (cap_n >= NCAP) {
        state = SID_SEARCH;
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, worker, (void *)(uintptr_t)gen) != 0) {
            memset(&result, 0, sizeof result);
            snprintf(result.err, sizeof result.err, "Could not start the search");
            have_result = 1;
            state = SID_DONE;
        }
        pthread_attr_destroy(&at);
    }
    pthread_mutex_unlock(&mx);
}

void songid_start(void)
{
    pthread_mutex_lock(&mx);
    if (state == SID_IDLE || state == SID_DONE) {
        gen++;
        cap_n = 0;
        rs_rate = 0;
        have_result = 0;
        state = SID_LISTEN;
    }
    pthread_mutex_unlock(&mx);
}

void songid_cancel(void)
{
    pthread_mutex_lock(&mx);
    gen++;
    state = SID_IDLE;
    have_result = 0;
    pthread_mutex_unlock(&mx);
}

int songid_state(double *progress)
{
    pthread_mutex_lock(&mx);
    int s = state;
    if (progress) *progress = (double)cap_n / NCAP;
    pthread_mutex_unlock(&mx);
    return s;
}

int songid_take(songid_result *r)
{
    pthread_mutex_lock(&mx);
    int ok = state == SID_DONE && have_result;
    if (ok) {
        *r = result;
        have_result = 0;
        state = SID_IDLE;
    }
    pthread_mutex_unlock(&mx);
    return ok;
}

/* ---------------- fingerprint ---------------- */

typedef struct { int pass; uint16_t mag, bin; } peak;
typedef struct { peak *p; int n, cap; } peak_list;

static void peak_add(peak_list *l, int pass, int mag, int bin)
{
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 256;
        peak *np = realloc(l->p, sizeof *np * (size_t)nc);
        if (!np) return;
        l->p = np;
        l->cap = nc;
    }
    l->p[l->n++] = (peak){ pass, (uint16_t)mag, (uint16_t)bin };
}

/* in-place radix-2 complex FFT, n = NFFT */
static void fft(float *re, float *im)
{
    static float cs[NFFT / 2], sn[NFFT / 2];
    static int init;
    if (!init) {
        for (int i = 0; i < NFFT / 2; i++) {
            cs[i] = (float)cos(2 * M_PI * i / NFFT);
            sn[i] = (float)-sin(2 * M_PI * i / NFFT);
        }
        init = 1;
    }
    for (int i = 1, j = 0; i < NFFT; i++) {
        int bit = NFFT >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= NFFT; len <<= 1) {
        int half = len >> 1, stp = NFFT / len;
        for (int i = 0; i < NFFT; i += len)
            for (int k = 0; k < half; k++) {
                float wr = cs[k * stp], wi = sn[k * stp];
                float *ar = re + i + k, *ai = im + i + k, *br = re + i + k + half, *bi = im + i + k + half;
                float tr = *br * wr - *bi * wi, ti = *br * wi + *bi * wr;
                *br = *ar - tr;
                *bi = *ai - ti;
                *ar += tr;
                *ai += ti;
            }
    }
}

static int band_of(double hz)
{
    if (hz < 250) return -1;
    if (hz < 520) return 0;
    if (hz < 1450) return 1;
    if (hz < 3500) return 2;
    if (hz <= 5500) return 3;
    return -1;
}

static void put32(uint8_t *b, uint32_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24); }
static void put16(uint8_t *b, uint16_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    static uint32_t tab[256];
    if (!tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            tab[i] = c;
        }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = tab[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static char *base64(const uint8_t *p, size_t n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *o = malloc((n + 2) / 3 * 4 + 1), *w = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *w++ = t[v >> 18 & 63];
        *w++ = t[v >> 12 & 63];
        *w++ = i + 1 < n ? t[v >> 6 & 63] : '=';
        *w++ = i + 2 < n ? t[v & 63] : '=';
    }
    *w = 0;
    return o;
}

static int npeaks_last; /* for the log */

char *songid_signature_uri(const int16_t *s, int n)
{
    n -= n % 128;
    float *fo = calloc((size_t)RING * NBIN, sizeof *fo);  /* FFT outputs */
    float *so = calloc((size_t)RING * NBIN, sizeof *so);  /* spread outputs */
    float ring[NFFT] = { 0 }, re[NFFT], im[NFFT], hann[NFFT];
    peak_list bands[4] = { { 0 } };
    if (!fo || !so) { free(fo); free(so); return NULL; }
    for (int i = 0; i < NFFT; i++) hann[i] = (float)(0.5 - 0.5 * cos(2 * M_PI * (i + 1) / (NFFT + 1)));
    int rpos = 0, fpos = 0, spos = 0, swritten = 0;

    for (int off = 0; off < n; off += 128) {
        /* FFT of the last 2048 samples */
        for (int i = 0; i < 128; i++) ring[(rpos + i) % NFFT] = s[off + i];
        rpos = (rpos + 128) % NFFT;
        for (int i = 0; i < NFFT; i++) {
            re[i] = ring[(rpos + i) % NFFT] * hann[i];
            im[i] = 0;
        }
        fft(re, im);
        float *cur = fo + (size_t)fpos * NBIN;
        for (int i = 0; i < NBIN; i++) {
            float v = (re[i] * re[i] + im[i] * im[i]) / (float)(1 << 17);
            cur[i] = v < 1e-10f ? 1e-10f : v;
        }
        fpos = (fpos + 1) % RING;

        /* peak spreading */
        float *sp = so + (size_t)spos * NBIN;
        memcpy(sp, cur, sizeof *sp * NBIN);
        for (int p = 0; p < NBIN; p++) {
            if (p < NBIN - 2) {
                float m = sp[p];
                if (sp[p + 1] > m) m = sp[p + 1];
                if (sp[p + 2] > m) m = sp[p + 2];
                sp[p] = m;
            }
            float mv = sp[p];
            static const int former[3] = { 1, 3, 6 };
            for (int k = 0; k < 3; k++) {
                float *fp = so + (size_t)((spos - former[k] + RING) % RING) * NBIN;
                if (fp[p] > mv) mv = fp[p];
                fp[p] = mv;
            }
        }
        spos = (spos + 1) % RING;
        swritten++;

        /* peak recognition, 46 FFTs back */
        if (swritten < 46) continue;
        const float *f46 = fo + (size_t)((fpos - 46 + RING) % RING) * NBIN;
        const float *f49 = so + (size_t)((spos - 49 + RING) % RING) * NBIN;
        for (int b = 10; b <= 1014; b++) {
            float v = f46[b];
            if (v < 1.0f / 64 || v < f49[b - 1]) continue;
            static const int nb[8] = { -10, -7, -4, -3, 1, 2, 5, 8 };
            float mx49 = 0;
            for (int k = 0; k < 8; k++) if (f49[b + nb[k]] > mx49) mx49 = f49[b + nb[k]];
            if (v <= mx49) continue;
            static const int other[14] = { -53, -45, 165, 172, 179, 186, 193, 200, 214, 221, 228, 235, 242, 249 };
            float mxo = mx49;
            for (int k = 0; k < 14; k++) {
                const float *o = so + (size_t)(((spos + other[k]) % RING + RING) % RING) * NBIN;
                if (o[b - 1] > mxo) mxo = o[b - 1];
            }
            if (v <= mxo) continue;
            double m0 = log(fmax(1.0 / 64, v)) * 1477.3 + 6144;
            double m1 = log(fmax(1.0 / 64, f46[b - 1])) * 1477.3 + 6144;
            double m2 = log(fmax(1.0 / 64, f46[b + 1])) * 1477.3 + 6144;
            double var1 = m0 * 2 - m1 - m2;
            if (var1 <= 0) continue;
            double var2 = (m2 - m1) * 32 / var1;
            int cbin = (int)(b * 64 + var2);
            int band = band_of(cbin * (16000.0 / 2 / 1024 / 64));
            if (band < 0) continue;
            peak_add(&bands[band], swritten - 46, (int)m0, cbin);
        }
    }
    free(fo);
    free(so);

    /* binary signature */
    size_t cap = 64;
    for (int b = 0; b < 4; b++) cap += 8 + (size_t)bands[b].n * 10 + 4;
    uint8_t *buf = calloc(1, cap);
    if (!buf) { for (int b = 0; b < 4; b++) free(bands[b].p); return NULL; }
    size_t w = 48;
    put32(buf + w, 0x40000000u); w += 4;
    w += 4; /* size, filled below */
    npeaks_last = 0;
    for (int b = 0; b < 4; b++) {
        if (!bands[b].n) continue;
        npeaks_last += bands[b].n;
        size_t hdr = w;
        w += 8;
        size_t start = w;
        int pass = 0;
        for (int i = 0; i < bands[b].n; i++) {
            peak *p = &bands[b].p[i];
            if (p->pass - pass >= 255) {
                buf[w++] = 0xFF;
                put32(buf + w, (uint32_t)p->pass); w += 4;
                pass = p->pass;
            }
            buf[w++] = (uint8_t)(p->pass - pass);
            put16(buf + w, p->mag); w += 2;
            put16(buf + w, p->bin); w += 2;
            pass = p->pass;
        }
        size_t len = w - start;
        put32(buf + hdr, 0x60030040u + (uint32_t)b);
        put32(buf + hdr + 4, (uint32_t)len);
        while ((w - start) % 4) buf[w++] = 0;
        free(bands[b].p);
    }
    uint32_t size = (uint32_t)(w - 48);
    put32(buf + 52, size);
    put32(buf + 0, 0xCAFE2580u);
    put32(buf + 8, size);
    put32(buf + 12, 0x94119C00u);
    put32(buf + 28, 3u << 27);                 /* 16000 Hz */
    put32(buf + 40, (uint32_t)(n + SR * 0.24));
    put32(buf + 44, (15u << 19) + 0x40000u);
    put32(buf + 4, crc32_buf(buf + 8, w - 8));

    char *b64 = base64(buf, w);
    free(buf);
    if (!b64) return NULL;
    static const char pre[] = "data:audio/vnd.shazam.sig;base64,";
    char *uri = malloc(sizeof pre + strlen(b64));
    if (uri) { strcpy(uri, pre); strcat(uri, b64); }
    free(b64);
    return uri;
}

/* ---------------- lookup ---------------- */

static void uuid4(char *o, int upper)
{
    uint8_t r[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, r, 16) != 16) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        srand((unsigned)(tv.tv_usec ^ tv.tv_sec ^ getpid()));
        for (int i = 0; i < 16; i++) r[i] = (uint8_t)rand();
    }
    if (fd >= 0) close(fd);
    r[6] = (r[6] & 0x0F) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    sprintf(o, upper ? "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X"
                     : "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

static void copy_str(char *d, size_t n, const char *s)
{
    snprintf(d, n, "%s", s ? s : "");
    for (char *p = d; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
}

/* one "name=value" line (value made single-line) */
static void put_kv(FILE *f, const char *k, const char *v)
{
    if (!v || !v[0]) return;
    fprintf(f, "%s=", k);
    for (const char *p = v; *p; p++) fputc(*p == '\n' || *p == '\r' || *p == '\t' ? ' ' : *p, f);
    fputc('\n', f);
}

/* Downloads an image URL to path. Returns 0 on success. */
static int fetch_file(const char *url, const char *path)
{
    char host[256], p[600], err[128];
    int port, tls;
    if (!url || !url[0] || !url_split(url, host, sizeof host, &port, p, sizeof p, &tls)) return -1;
    char *body = NULL;
    size_t len = 0;
    if (http_get(host, port, p, tls, &body, &len, NULL, err, sizeof err) < 0 || len < 100) {
        fprintf(stderr, "[songid] cover download failed: %s\n", err);
        free(body);
        return -1;
    }
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    int ok = f && fwrite(body, 1, len, f) == len;
    if (f) { fflush(f); fsync(fileno(f)); fclose(f); }
    free(body);
    if (ok) ok = rename(tmp, path) == 0;
    else remove(tmp);
    return ok ? 0 : -1;
}

static void urlenc(char *o, size_t n, const char *s);

/* Lyrics from LRCLIB (lrclib.net: free, open, no account). Appends
 * "lyrics:" + the plain lyrics to f (must be the last thing in the file).
 * Tries the title as given, then without "(...)" / " - ..." extras. */
static int add_lyrics(FILE *f, const char *title, const char *artist)
{
    char t[2][200];
    snprintf(t[0], sizeof t[0], "%s", title);
    snprintf(t[1], sizeof t[1], "%s", title);
    char *cut = strstr(t[1], " (");
    if (!cut) cut = strstr(t[1], " [");
    if (!cut) cut = strstr(t[1], " - ");
    if (cut) *cut = 0;
    for (int k = 0; k < 2; k++) {
        if (k == 1 && (!cut || !t[1][0])) break;
        char qt[600], qa[600], path[1400], err[128];
        urlenc(qt, sizeof qt, t[k]);
        urlenc(qa, sizeof qa, artist);
        snprintf(path, sizeof path, "/api/search?track_name=%s&artist_name=%s", qt, qa);
        char *body = NULL;
        size_t len = 0;
        if (http_get("lrclib.net", 443, path, 1, &body, &len, NULL, err, sizeof err) < 0) {
            fprintf(stderr, "[songid] lyrics search failed: %s\n", err);
            free(body);
            return 0;
        }
        jnode *root = json_parse_ml(body, NULL); /* keep the line breaks */
        const char *lyr = NULL;
        for (int i = 0; root && i < json_len(root) && !lyr; i++) {
            jnode *it = json_at(root, i);
            const char *pl = json_str(it, "plainLyrics", NULL);
            if (pl && pl[0]) lyr = pl;
        }
        int ok = 0;
        if (lyr) {
            fputs("lyrics_source=lrclib.net\nlyrics:\n", f);
            for (const char *p = lyr; *p; p++) if (*p != '\r') fputc(*p, f);
            fputc('\n', f);
            ok = 1;
        }
        json_free(root);
        free(body);
        if (ok) { fprintf(stderr, "[songid] lyrics saved (lrclib.net)\n"); return 1; }
    }
    fprintf(stderr, "[songid] no lyrics found\n");
    return 0;
}

/* ---------------- direct song links (Apple Music / Spotify) ----------------
 * The share QR code should open the song itself, not a search.
 * Apple Music: the track link in Shazam's answer, else Apple's iTunes search.
 * Spotify: Web API search (by ISRC, else title + artist) with the login of the
 * Spotify app on the same card (../Spotify/webapi.json: client_id +
 * refresh_token). Without it the share page keeps a Spotify search link.
 * Result: songs/<key>.links (apple_url= / spotify_url=). */

static pthread_mutex_t sp_mx = PTHREAD_MUTEX_INITIALIZER;
static char sp_token[512];
static time_t sp_until;

static const char *spotify_cfg(void)
{
    const char *e = getenv("SDR_SPOTIFY_CFG");
    return e && e[0] ? e : "../Spotify/webapi.json";
}

/* "https://music.apple.com/us/album/x/123?i=456&mttn..." -> without the tracking extras */
static void apple_clean(char *o, size_t n, const char *u)
{
    snprintf(o, n, "%s", u ? u : "");
    char *q = strstr(o, "?i=");
    if (!q) q = strstr(o, "&i=");
    if (q) {
        q += 3;
        while (*q >= '0' && *q <= '9') q++;
        *q = 0;
    } else if ((q = strchr(o, '?'))) *q = 0;
}

/* Apple Music track link from Shazam's answer ("hub"); "" if none */
static void apple_from_track(const jnode *track, char *o, size_t n)
{
    o[0] = 0;
    jnode *hub = json_get(track, "hub");
    jnode *opts = hub ? json_get(hub, "options") : NULL;
    for (int i = 0; opts && i < json_len(opts) && !o[0]; i++) {
        jnode *acts = json_get(json_at(opts, i), "actions");
        for (int k = 0; acts && k < json_len(acts) && !o[0]; k++) {
            const char *u = json_str(json_at(acts, k), "uri", "");
            if (!strncmp(u, "https://music.apple.com/", 24)) apple_clean(o, n, u);
        }
    }
    jnode *acts = hub ? json_get(hub, "actions") : NULL;
    for (int k = 0; acts && k < json_len(acts) && !o[0]; k++) {
        jnode *a = json_at(acts, k);
        const char *id = json_str(a, "id", "");
        if (!strcmp(json_str(a, "type", ""), "applemusicplay") && id[0] >= '0' && id[0] <= '9')
            snprintf(o, n, "https://music.apple.com/us/song/%s", id);
    }
}

/* iTunes search often lists remixes / covers first: pick the result whose
 * title and artist match best (first one wins a tie). */
static jnode *itunes_best(const jnode *results, const char *title, const char *artist)
{
    jnode *best = NULL;
    int best_sc = -1;
    for (int i = 0; results && i < json_len(results); i++) {
        jnode *r = json_at(results, i);
        const char *t = json_str(r, "trackName", ""), *a = json_str(r, "artistName", "");
        int sc = 0;
        if (!strcasecmp(t, title)) sc += 4;
        else if (strcasestr(t, title)) sc += 1;
        if (!strcasecmp(a, artist)) sc += 4;
        else if (artist[0] && (strcasestr(a, artist) || strcasestr(artist, a))) sc += 2;
        if (strcasestr(t, "remix") && !strcasestr(title, "remix")) sc -= 1;
        if (strcasestr(t, "live") && !strcasestr(title, "live")) sc -= 1;
        if (sc > best_sc) { best_sc = sc; best = r; }
    }
    return best;
}

/* Apple Music link from Apple's iTunes search; 0 if found */
static int itunes_find(const char *title, const char *artist, char *o, size_t n)
{
    char term[400], q[900], path[1200], err[128];
    snprintf(term, sizeof term, "%s %s", artist, title);
    urlenc(q, sizeof q, term);
    snprintf(path, sizeof path, "/search?term=%s&media=music&entity=song&limit=25", q);
    char *body = NULL;
    size_t len = 0;
    o[0] = 0;
    if (http_get("itunes.apple.com", 443, path, 1, &body, &len, NULL, err, sizeof err) == 0) {
        jnode *root = json_parse(body, NULL);
        jnode *res = root ? itunes_best(json_get(root, "results"), title, artist) : NULL;
        if (res) apple_clean(o, n, json_str(res, "trackViewUrl", ""));
        json_free(root);
    } else fprintf(stderr, "[songid] iTunes search failed: %s\n", err);
    free(body);
    return o[0] ? 0 : -1;
}

/* Spotify access token from the Spotify app's login. 0 = ok. Caller holds sp_mx. */
static int spotify_token(void)
{
    if (sp_token[0] && time(NULL) < sp_until) return 0;
    sp_token[0] = 0;
    FILE *f = fopen(spotify_cfg(), "r");
    if (!f) { fprintf(stderr, "[songid] no Spotify login (%s) - Spotify QR stays a search\n", spotify_cfg()); return -1; }
    char buf[2048];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *b = buf;
    if (n >= 3 && (unsigned char)b[0] == 0xEF) b += 3; /* BOM */
    jnode *j = json_parse(b, NULL);
    char cid[128], rt[600];
    snprintf(cid, sizeof cid, "%s", j ? json_str(j, "client_id", "") : "");
    snprintf(rt, sizeof rt, "%s", j ? json_str(j, "refresh_token", "") : "");
    json_free(j);
    if (!cid[0] || !rt[0]) return -1;
    char ert[1800], body[2100], err[128];
    urlenc(ert, sizeof ert, rt);
    int bl = snprintf(body, sizeof body, "grant_type=refresh_token&client_id=%s&refresh_token=%s", cid, ert);
    char *out = NULL;
    size_t olen = 0;
    int code = 0;
    http_post("accounts.spotify.com", 443, "/api/token", 1, "Content-Type: application/x-www-form-urlencoded\r\n",
              body, (size_t)bl, &out, &olen, &code, err, sizeof err);
    j = code == 200 && out ? json_parse(out, NULL) : NULL;
    if (!j) {
        fprintf(stderr, "[songid] Spotify login refresh failed: HTTP %d %.200s\n", code, out ? out : err);
        free(out);
        return -1;
    }
    snprintf(sp_token, sizeof sp_token, "%s", json_str(j, "access_token", ""));
    sp_until = time(NULL) + (time_t)json_num(j, "expires_in", 3600) - 120;
    const char *nr = json_str(j, "refresh_token", "");
    if (nr[0] && strcmp(nr, rt)) { /* Spotify rotated the login: keep the Spotify app working */
        char tmp[300];
        snprintf(tmp, sizeof tmp, "%s.tmp", spotify_cfg());
        FILE *w = fopen(tmp, "w");
        if (w) {
            fprintf(w, "{\"client_id\":\"%s\",\"refresh_token\":\"%s\"}\n", cid, nr);
            fflush(w);
            fsync(fileno(w));
            fclose(w);
            rename(tmp, spotify_cfg());
        }
    }
    json_free(j);
    free(out);
    return sp_token[0] ? 0 : -1;
}

/* one Web API search; 0 = found (o = track link), 1 = nothing, -1 = error */
static int spotify_search(const char *query, char *o, size_t n)
{
    char q[900], path[1100], hdr[640], err[128];
    urlenc(q, sizeof q, query);
    snprintf(path, sizeof path, "/v1/search?type=track&limit=1&q=%s", q);
    for (int attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&sp_mx);
        int ok = spotify_token() == 0;
        snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\n", sp_token);
        pthread_mutex_unlock(&sp_mx);
        if (!ok) return -1;
        char *out = NULL;
        size_t olen = 0;
        int code = 0;
        http_request("GET", "api.spotify.com", 443, path, 1, hdr, NULL, 0, &out, &olen, &code, err, sizeof err);
        if (code == 401 && !attempt) { /* token ran out (device clock jumped?) */
            free(out);
            pthread_mutex_lock(&sp_mx);
            sp_token[0] = 0;
            pthread_mutex_unlock(&sp_mx);
            continue;
        }
        jnode *root = code == 200 && out ? json_parse(out, NULL) : NULL;
        if (!root) {
            fprintf(stderr, "[songid] Spotify search failed: HTTP %d %.150s\n", code, out ? out : err);
            free(out);
            return -1;
        }
        jnode *it = json_at(json_get(json_get(root, "tracks"), "items"), 0);
        const char *id = it ? json_str(it, "id", "") : "";
        int found = id[0] != 0;
        if (found) snprintf(o, n, "https://open.spotify.com/track/%s", id);
        json_free(root);
        free(out);
        return found ? 0 : 1;
    }
    return -1;
}

/* Spotify track link: by ISRC (exact recording), else title + artist. 0 if found. */
static int spotify_find(const char *isrc, const char *title, const char *artist, char *o, size_t n)
{
    char q[500];
    o[0] = 0;
    int rc = 1;
    if (isrc && isrc[0]) {
        snprintf(q, sizeof q, "isrc:%s", isrc);
        rc = spotify_search(q, o, n);
        if (rc < 0) return -1;
    }
    if (rc) {
        char t[200];
        snprintf(t, sizeof t, "%s", title);
        char *cut = strstr(t, " (");
        if (!cut) cut = strstr(t, " [");
        if (cut && cut != t) *cut = 0;
        snprintf(q, sizeof q, "track:%s artist:%s", t, artist);
        rc = spotify_search(q, o, n);
    }
    return rc ? -1 : 0;
}

/* Looks up both links and writes songs/<key>.links. apple = known Apple Music link or "". */
static void save_links(const char *key, const char *apple, const char *isrc, const char *title, const char *artist)
{
    char am[400] = "", sp[200] = "";
    if (apple && apple[0]) apple_clean(am, sizeof am, apple);
    else itunes_find(title, artist, am, sizeof am);
    spotify_find(isrc, title, artist, sp, sizeof sp);
    fprintf(stderr, "[songid] links: apple %s, spotify %s\n", am[0] ? am : "-", sp[0] ? sp : "-");
    mkdir(SONGID_DIR, 0755);
    char path[200], tmp[220];
    snprintf(path, sizeof path, SONGID_DIR "/%s.links", key);
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    put_kv(f, "apple_url", am);
    put_kv(f, "spotify_url", sp);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, path);
}

/* later lookup for songs saved before links existed (share page) */
static volatile int lk_state;
static char lk_key[48], lk_title[160], lk_artist[160], lk_isrc[40], lk_apple[400];

static void *lk_worker(void *u)
{
    (void)u;
    save_links(lk_key, lk_apple, lk_isrc, lk_title, lk_artist);
    lk_state = 2;
    return NULL;
}

int songid_links_fetch(const char *key, const char *title, const char *artist, const char *isrc, const char *apple)
{
    if (lk_state == 1 || !key[0]) return -1;
    snprintf(lk_key, sizeof lk_key, "%s", key);
    snprintf(lk_title, sizeof lk_title, "%s", title);
    snprintf(lk_artist, sizeof lk_artist, "%s", artist);
    snprintf(lk_isrc, sizeof lk_isrc, "%s", isrc ? isrc : "");
    snprintf(lk_apple, sizeof lk_apple, "%s", apple ? apple : "");
    lk_state = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, lk_worker, NULL) != 0) { lk_state = 0; return -1; }
    pthread_detach(th);
    return 0;
}

int songid_links_state(void) { return lk_state; }

/* Saves what Shazam knows about the track: songs/<key>.txt (+ lyrics) and the cover. */
static void save_details(const jnode *track, const songid_result *r)
{
    mkdir(SONGID_DIR, 0755);
    char path[200];
    snprintf(path, sizeof path, SONGID_DIR "/%s.txt", r->key);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[songid] cannot write %s\n", path); return; }
    jnode *images = json_get(track, "images"), *genres = json_get(track, "genres");
    const char *cover = images ? json_str(images, "coverarthq", NULL) : NULL;
    if (!cover || !cover[0]) cover = images ? json_str(images, "coverart", NULL) : NULL;
    put_kv(f, "source", "Shazam");
    put_kv(f, "genre", genres ? json_str(genres, "primary", NULL) : NULL);
    put_kv(f, "isrc", json_str(track, "isrc", NULL));
    put_kv(f, "url", json_str(track, "url", NULL));
    put_kv(f, "cover", cover);
    const char *lyr_footer = NULL;
    jnode *lyrics = NULL;
    jnode *secs = json_get(track, "sections");
    for (int i = 0; secs && i < json_len(secs); i++) {
        jnode *sec = json_at(secs, i);
        const char *type = json_str(sec, "type", "");
        if (!strcmp(type, "SONG")) {
            jnode *md = json_get(sec, "metadata");
            for (int k = 0; md && k < json_len(md); k++) {
                jnode *m = json_at(md, k);
                const char *t = json_str(m, "title", ""), *v = json_str(m, "text", "");
                if (!strcmp(t, "Label")) put_kv(f, "label", v);
                else if (!strcmp(t, "Released")) put_kv(f, "released", v);
                else if (!strcmp(t, "Album")) put_kv(f, "album", v);
            }
        } else if (!strcmp(type, "LYRICS")) {
            lyrics = json_get(sec, "text");
            lyr_footer = json_str(sec, "footer", NULL);
        }
    }
    put_kv(f, "writers", lyr_footer);
    if (lyrics && json_len(lyrics) > 0) {
        fputs("lyrics:\n", f);
        for (int i = 0; i < json_len(lyrics); i++) {
            const char *l = json_at(lyrics, i)->str;
            for (const char *p = l ? l : ""; *p; p++) if (*p != '\r') fputc(*p == '\n' ? ' ' : *p, f);
            fputc('\n', f);
        }
    } else add_lyrics(f, r->title, r->artist);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (cover && cover[0]) {
        snprintf(path, sizeof path, SONGID_DIR "/%s.jpg", r->key);
        fprintf(stderr, "[songid] cover %s\n", fetch_file(cover, path) ? "not saved" : "saved");
    }
    char am[400];
    apple_from_track(track, am, sizeof am);
    save_links(r->key, am, json_str(track, "isrc", NULL), r->title, r->artist);
}

static void lookup(const int16_t *s, int n, songid_result *r)
{
    memset(r, 0, sizeof *r);
    double e = 0;
    for (int i = 0; i < n; i++) e += (double)s[i] * s[i];
    double rms = sqrt(e / (n ? n : 1));
    fprintf(stderr, "[songid] %d s of audio, level rms %.0f\n", n / SR, rms);
    if (rms < 60) {
        snprintf(r->err, sizeof r->err, "Too quiet - no sound to recognise");
        return;
    }
    char *uri = songid_signature_uri(s, n);
    if (!uri) { snprintf(r->err, sizeof r->err, "Out of memory"); return; }
    fprintf(stderr, "[songid] fingerprint: %d peaks, %zu bytes\n", npeaks_last, strlen(uri));
    if (npeaks_last < 20) {
        free(uri);
        snprintf(r->err, sizeof r->err, "No music heard - try again");
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint32_t ts = (uint32_t)((uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000);
    size_t bl = strlen(uri) + 400;
    char *body = malloc(bl);
    if (!body) { free(uri); snprintf(r->err, sizeof r->err, "Out of memory"); return; }
    int blen = snprintf(body, bl,
                        "{\"geolocation\":{\"altitude\":300,\"latitude\":45,\"longitude\":2},"
                        "\"signature\":{\"samplems\":%d,\"timestamp\":%u,\"uri\":\"%s\"},"
                        "\"timestamp\":%u,\"timezone\":\"Europe/Paris\"}",
                        (int)((double)(n - n % 128) / SR * 1000), ts, uri, ts);
    free(uri);
    char u1[40], u2[40], path[300];
    uuid4(u1, 1);
    uuid4(u2, 0);
    snprintf(path, sizeof path,
             "/discovery/v5/en/US/android/-/tag/%s/%s?sync=true&webv3=true&sampling=true&connected=&shazamapiversion=v3&sharehub=true&video=v3",
             u1, u2);
    const char *hdr = "User-Agent: Dalvik/2.1.0 (Linux; U; Android 5.0.2; VS980 4G Build/LRX22G)\r\n"
                      "Content-Language: en_US\r\nContent-Type: application/json\r\nAccept: */*\r\n";
    char *out = NULL, err[128] = "";
    size_t olen = 0;
    int code = 0;
    int rc = http_post("amp.shazam.com", 443, path, 1, hdr, body, (size_t)blen, &out, &olen, &code, err, sizeof err);
    free(body);
    fprintf(stderr, "[songid] Shazam answered: rc %d, HTTP %d, %zu bytes%s%s\n", rc, code, olen, err[0] ? " - " : "", err);
    if (rc < 0) {
        if (code == 429) snprintf(r->err, sizeof r->err, "Shazam is busy - try again in a minute");
        else if (code) snprintf(r->err, sizeof r->err, "Shazam refused (HTTP %d)", code);
        else snprintf(r->err, sizeof r->err, "No internet answer: %s", err);
        free(out);
        return;
    }
    if (getenv("SONGID_DUMP") && out) { /* dev aid: keep the raw answer */
        FILE *df = fopen(getenv("SONGID_DUMP"), "w");
        if (df) { fputs(out, df); fclose(df); }
    }
    jnode *root = out ? json_parse(out, NULL) : NULL;
    if (!root) {
        fprintf(stderr, "[songid] bad answer: %.200s\n", out ? out : "");
        snprintf(r->err, sizeof r->err, "Shazam's answer could not be read");
        free(out);
        return;
    }
    jnode *track = json_get(root, "track");
    if (track && json_str(track, "title", NULL)) {
        r->found = 1;
        copy_str(r->title, sizeof r->title, json_str(track, "title", ""));
        copy_str(r->artist, sizeof r->artist, json_str(track, "subtitle", ""));
        jnode *secs = json_get(track, "sections");
        for (int i = 0; secs && i < json_len(secs); i++) {
            jnode *sec = json_at(secs, i);
            if (strcmp(json_str(sec, "type", ""), "SONG")) continue;
            jnode *md = json_get(sec, "metadata");
            for (int k = 0; md && k < json_len(md); k++) {
                jnode *m = json_at(md, k);
                const char *t = json_str(m, "title", ""), *v = json_str(m, "text", "");
                if (!strcmp(t, "Album")) copy_str(r->album, sizeof r->album, v);
                else if (!strcmp(t, "Released")) copy_str(r->year, sizeof r->year, v);
            }
        }
        fprintf(stderr, "[songid] found: %s - %s (%s %s)\n", r->title, r->artist, r->album, r->year);
        /* key: Shazam's track key; files are named after it */
        const char *k = json_str(track, "key", "");
        char safe[40] = "";
        for (int i = 0, j = 0; k[i] && j < 30; i++)
            if ((k[i] >= '0' && k[i] <= '9') || (k[i] >= 'a' && k[i] <= 'z') || (k[i] >= 'A' && k[i] <= 'Z')) safe[j++] = k[i], safe[j] = 0;
        snprintf(r->key, sizeof r->key, "sz_%s", safe[0] ? safe : "x");
        if (!safe[0]) snprintf(r->key, sizeof r->key, "sz_t%ld", (long)time(NULL));
        save_details(track, r);
    } else {
        fprintf(stderr, "[songid] no match\n");
    }
    json_free(root);
    free(out);
}

static void *worker(void *arg)
{
    unsigned my = (unsigned)(uintptr_t)arg;
    int16_t *copy = malloc(sizeof *copy * NCAP);
    int n = 0;
    pthread_mutex_lock(&mx);
    if (copy) { memcpy(copy, cap_buf, sizeof *copy * NCAP); n = cap_n; }
    pthread_mutex_unlock(&mx);
    songid_result r;
    if (copy) lookup(copy, n, &r);
    else { memset(&r, 0, sizeof r); snprintf(r.err, sizeof r.err, "Out of memory"); }
    free(copy);
    pthread_mutex_lock(&mx);
    if (gen == my) { /* not cancelled meanwhile */
        result = r;
        have_result = 1;
        state = SID_DONE;
    }
    pthread_mutex_unlock(&mx);
    return NULL;
}

/* ---------------- details for older songs (iTunes search) ---------------- */

static volatile int det_state;
static char det_title[160], det_artist[160], det_key[48];

static void urlenc(char *o, size_t n, const char *s)
{
    size_t w = 0;
    for (; *s && w + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '_')
            o[w++] = (char)c;
        else if (c == ' ') o[w++] = '+';
        else w += (size_t)snprintf(o + w, n - w, "%%%02X", c);
    }
    o[w] = 0;
}

static void *det_worker(void *u)
{
    (void)u;
    char term[400], q[900], path[1200], err[128];
    snprintf(term, sizeof term, "%s %s", det_artist, det_title);
    urlenc(q, sizeof q, term);
    snprintf(path, sizeof path, "/search?term=%s&media=music&entity=song&limit=25", q);
    char *body = NULL;
    size_t len = 0;
    int ok = 0;
    if (http_get("itunes.apple.com", 443, path, 1, &body, &len, NULL, err, sizeof err) == 0) {
        jnode *root = json_parse(body, NULL);
        jnode *res = root ? itunes_best(json_get(root, "results"), det_title, det_artist) : NULL;
        if (res) {
            mkdir(SONGID_DIR, 0755);
            char fn[200], cover[400] = "";
            snprintf(fn, sizeof fn, SONGID_DIR "/%s.txt", det_key);
            FILE *f = fopen(fn, "w");
            if (f) {
                const char *art = json_str(res, "artworkUrl100", "");
                snprintf(cover, sizeof cover, "%s", art);
                char *p = strstr(cover, "100x100");
                if (p) { /* bigger picture: same URL with 400x400 */
                    char rest[300];
                    snprintf(rest, sizeof rest, "%s", p + 7);
                    snprintf(p, sizeof cover - (size_t)(p - cover), "400x400%s", rest);
                }
                put_kv(f, "source", "iTunes search (found before details were saved)");
                put_kv(f, "album", json_str(res, "collectionName", NULL));
                put_kv(f, "genre", json_str(res, "primaryGenreName", NULL));
                const char *rd = json_str(res, "releaseDate", "");
                char rel[16];
                snprintf(rel, sizeof rel, "%.10s", rd);
                put_kv(f, "released", rel);
                put_kv(f, "url", json_str(res, "trackViewUrl", NULL));
                put_kv(f, "cover", cover);
                double ms = json_num(res, "trackTimeMillis", 0);
                if (ms > 0) {
                    char d[16];
                    snprintf(d, sizeof d, "%d:%02d", (int)(ms / 60000), (int)(ms / 1000) % 60);
                    put_kv(f, "length", d);
                }
                put_kv(f, "itunes_match", json_str(res, "trackName", NULL));
                put_kv(f, "itunes_artist", json_str(res, "artistName", NULL));
                add_lyrics(f, det_title, det_artist);
                fflush(f);
                fsync(fileno(f));
                fclose(f);
                ok = 1;
                if (cover[0]) {
                    snprintf(fn, sizeof fn, SONGID_DIR "/%s.jpg", det_key);
                    fetch_file(cover, fn);
                }
                save_links(det_key, json_str(res, "trackViewUrl", ""), NULL, det_title, det_artist);
            }
        }
        json_free(root);
    } else fprintf(stderr, "[songid] iTunes search failed: %s\n", err);
    free(body);
    fprintf(stderr, "[songid] details for %s - %s: %s\n", det_title, det_artist, ok ? "saved" : "not found");
    det_state = ok ? 2 : 3;
    return NULL;
}

int songid_details_fetch(const char *title, const char *artist, char *key, size_t keylen)
{
    if (det_state == 1) return -1;
    uint32_t h = 2166136261u; /* FNV-1a of artist + title: a stable file name */
    for (const char *p = artist; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    for (const char *p = title; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    snprintf(det_key, sizeof det_key, "it_%08x", h);
    snprintf(key, keylen, "%s", det_key);
    snprintf(det_title, sizeof det_title, "%s", title);
    snprintf(det_artist, sizeof det_artist, "%s", artist);
    det_state = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, det_worker, NULL) != 0) { det_state = 3; return -1; }
    pthread_detach(th);
    return 0;
}

int songid_details_state(void) { return det_state; }
