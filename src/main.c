/* RG35XX SDR - a handheld SDR receiver app using public KiwiSDR receivers.
 * Screen layout is fixed at 640x480 (the RG35XX Plus panel). */

#include <SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <execinfo.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "directory.h"
#include "country.h"
#include "font.h"
#include "kiwi.h"
#include "json.h"
#include "morse.h"
#include "nr.h"
#include "netctl.h"
#include "airpods.h"
#include "owrx.h"
#include "songid.h"
#include "cover.h"
#include "qrcodegen.h"
#include "sstv.h"
#include "stt.h"
#include "textutil.h"
#include "ws.h"

#define W 640
#define H 480

/* Bluetooth audio (Settings > Bluetooth, AirPods page, sound to headphones).
 * Switched OFF 2026-11-14: on the stock firmware the AirPods never played the
 * radio (pairing, A2DP stream, volume, coex report all worked; see BUTTONS.md).
 * Set to 1 to bring it all back - the code is kept. */
#define BT_ENABLED 1

#define HDR_H   64
#define SCALE_Y 64
#define SCALE_H 14
#define SPEC_Y  78
#define SPEC_H  146
#define WF_Y    224
#define WF_H    232
#define BAR_Y   456
#define BAR_H   24

#define C_BG      0xFF080B10u
#define C_PANEL   0xFF111821u
#define C_TEXT    0xFFE6EDF3u
#define C_DIM     0xFF7D8B99u
#define C_ACCENT  0xFF35C2FFu
#define C_FREQ    0xFFFFD23Fu
#define C_MARK    0xFFFF4A4Au
#define C_GRID    0xFF1E2A36u
#define C_SPEC    0xFF5CE1E6u
#define C_GOOD    0xFF4ADE80u
#define C_WARN    0xFFFFB020u
#define C_BAD     0xFFFF5A5Au

static uint32_t fb[W * H];

/* ------------------------------------------------------------------ drawing */

static void fill(int x, int y, int w, int h, uint32_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    for (int j = 0; j < h; j++) {
        uint32_t *p = fb + (y + j) * W + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static void tint(int x, int y, int w, int h, uint32_t c, int alpha /*0..255*/)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    uint32_t cr = (c >> 16) & 255, cg = (c >> 8) & 255, cb = c & 255;
    for (int j = 0; j < h; j++) {
        uint32_t *p = fb + (y + j) * W + x;
        for (int i = 0; i < w; i++) {
            uint32_t v = p[i];
            uint32_t r = (((v >> 16) & 255) * (255 - alpha) + cr * alpha) / 255;
            uint32_t g = (((v >> 8) & 255) * (255 - alpha) + cg * alpha) / 255;
            uint32_t b = ((v & 255) * (255 - alpha) + cb * alpha) / 255;
            p[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

static int text_w(const char *s, int sc) { return (int)strlen(s) * 6 * sc - sc; }

static int text(int x, int y, int sc, uint32_t c, const char *s)
{
    for (; *s; s++, x += 6 * sc) {
        const uint8_t *g = font_glyph(*s);
        if (!g) continue;
        for (int r = 0; r < 7; r++)
            for (int b = 0; b < 5; b++)
                if (g[r] & (0x10 >> b)) fill(x + b * sc, y + r * sc, sc, sc, c);
    }
    return x;
}

/* Text at scale num/den (e.g. 7/4 = 1.75x) with smoothed edges over a plain
 * background colour: each font pixel = num x num sub-pixels, each screen
 * pixel = den x den sub-pixels, coloured by coverage. */
static int text_aa_w(const char *s, int num, int den)
{
    int n = (int)strlen(s);
    return n ? (n * 6 * num - num + den - 1) / den : 0;
}

static int text_aa(int x, int y, int num, int den, uint32_t c, uint32_t bg, const char *s)
{
    int ow = (5 * num + den - 1) / den, oh = (7 * num + den - 1) / den, dd = den * den;
    for (int i = 0; s[i]; i++) {
        const uint8_t *g = font_glyph(s[i]);
        if (!g) continue;
        int cx = x + i * 6 * num / den;
        for (int oy = 0; oy < oh; oy++)
            for (int ox = 0; ox < ow; ox++) {
                int cov = 0;
                for (int sy = den * oy; sy < den * oy + den; sy++)
                    for (int sx = den * ox; sx < den * ox + den; sx++) {
                        int r = sy / num, b = sx / num;
                        if (r < 7 && b < 5 && (g[r] & (0x10 >> b))) cov++;
                    }
                if (!cov) continue;
                uint32_t o = 0xFF000000u;
                for (int sh = 0; sh <= 16; sh += 8) {
                    int ca = (bg >> sh) & 255, cb = (c >> sh) & 255;
                    o |= (uint32_t)(ca + (cb - ca) * cov / dd) << sh;
                }
                fill(cx + ox, y + oy, 1, 1, o);
            }
    }
    return x + text_aa_w(s, num, den);
}

/* ------------------------------------------------------------------ radio model */

/* name, KiwiSDR mode, OpenWebRX mode (NULL = not available there), widths */
typedef struct { const char *name; const char *kiwi; const char *owrx; int nbw; int bw[4]; } mode_def;

enum { M_AM, M_SAM, M_LSB, M_USB, M_CW, M_NFM, M_WFM, M_COUNT };
static const mode_def modes[M_COUNT] = {
    { "AM",  "am",   "am",  3, { 9800, 6000, 4000 } },
    { "SAM", "sam",  "sam", 3, { 9800, 6000, 4000 } },
    { "LSB", "lsb",  "lsb", 3, { 2400, 2800, 1800 } },
    { "USB", "usb",  "usb", 3, { 2400, 2800, 1800 } },
    { "CW",  "cw",   "cw",  3, { 500, 250, 1000 } },
    { "NFM", "nbfm", "nfm", 3, { 12000, 8000, 16000 } },
    { "WFM", NULL,   "wfm", 2, { 150000, 100000 } },
};

static void passband(int mode, int bwi, int *lo, int *hi)
{
    int bw = modes[mode].bw[bwi];
    switch (mode) {
    case M_LSB: *lo = -300 - bw; *hi = -300; break;
    case M_USB: *lo = 300; *hi = 300 + bw; break;
    case M_CW:  *lo = 500 - bw / 2; *hi = 500 + bw / 2; break;
    default:    *lo = -bw / 2; *hi = bw / 2; break;
    }
}

static const int steps[] = { 10, 100, 500, 1000, 5000, 9000, 10000, 12500, 25000, 100000, 1000000 };
#define NSTEPS (int)(sizeof steps / sizeof steps[0])

typedef struct { const char *name; long long hz; int mode; } band_def;
static const band_def bands[] = {
    { "LW",       198000, M_AM },
    { "MW",       999000, M_AM },
    { "160M HAM", 1840000, M_LSB },
    { "120M",     2400000, M_AM },
    { "90M",      3250000, M_AM },
    { "80M HAM",  3700000, M_LSB },
    { "60M",      4900000, M_AM },
    { "WWV 5",    5000000, M_AM },
    { "49M",      6000000, M_AM },
    { "40M HAM",  7100000, M_LSB },
    { "41M",      7300000, M_AM },
    { "31M",      9650000, M_AM },
    { "WWV 10",  10000000, M_AM },
    { "30M HAM", 10120000, M_USB },
    { "25M",     11850000, M_AM },
    { "22M",     13700000, M_AM },
    { "20M HAM", 14200000, M_USB },
    { "19M",     15400000, M_AM },
    { "16M",     17700000, M_AM },
    { "17M HAM", 18120000, M_USB },
    { "15M HAM", 21200000, M_USB },
    { "13M",     21600000, M_AM },
    { "CB 11M",  27185000, M_AM },
    { "10M HAM", 28500000, M_USB },
};
#define NBANDS (int)(sizeof bands / sizeof bands[0])
#define KIWI_MAX_ZOOM 10 /* user: the KiwiSDR waterfall is too slow to see above zoom 10 (~29 kHz wide) */

typedef struct {
    net_type net; /* NET_KIWI or NET_OWRX */
    char host[200];
    int port, tls;
    char path[96]; /* OpenWebRX page path */
    char name[64];
    char country[25]; /* "" until known (from the receiver lists) */
    int has_pos;      /* GPS position known (from the receiver lists) */
    double lat, lon;
    char loc[56];     /* place name from the list, "" if unknown */
} server_def;

#define RC_ALWAYS 4 /* st.rc_tries: keep retrying */

static struct {
    long long freq;
    int mode, bwi, step, zoom, vol, muted, band;
    int ozoom; /* OpenWebRX waterfall zoom (reset on connect) */
    int automode; /* 1 = band changes also set mode/filter/step (Y toggles) */
    int clock24;  /* 1 = 24-hour clock (Menu > Settings > Clock format) */
    int timesync; /* 1 = set the device clock from the internet at start (Settings) */
    int bt_sound; /* 1 = radio sound goes to a connected Bluetooth audio device */
    char bt_last[18]; /* last Bluetooth audio device: reconnected at start */
    int ap_extras;    /* 1 = AirPods battery / noise control channel (AAP) */
    int sql;      /* squelch level 0 (off) .. 15 (Select+Left/Right; always off at start) */
    volatile int stt;   /* speech-to-text captions on (X toggles; off at start) */
    char stt_lang[64];  /* language model in use (Settings > Speech to text) */
    int stt_large;      /* 1 = big captions (Select + X) */
    int autorc;         /* 1 = reconnect by itself when the receiver connection drops (Settings; off by default) */
    int rc_tries;       /* reconnect attempts: 1..3, RC_ALWAYS = keep trying */
    int toasts;         /* 1 = show pop-up (toast) messages (Settings; on by default; always logged) */
    volatile int nr; /* noise filter level 0 (off) .. NR_LEVELS-1 (Select+Up/Down; saved) */
    volatile int stereo; /* FM stereo playback (Start + X); off = mono at every start */
    volatile int cwdec; /* Morse decoder on (A + B toggles) */
    volatile int sstv;  /* SSTV picture decoder on (Y + B toggles) */
    /* SSTV settings (Start while SSTV is on) */
    int sstv_autosave;  /* 1 = save each finished picture */
    int sstv_full;      /* 1 = picture fills the whole screen */
    int sstv_mode;      /* mode for "Start receiving now": -1 = AUTO (last one heard) */
    /* Morse decoder settings (Menu > Morse decoder) */
    int cw_sens;     /* MORSE_SENS_LOW / NORMAL / HIGH */
    int cw_wpm;      /* 0 = auto, else fixed speed */
    int cw_spacing;  /* 1 = learn the sender's spacing, 0 = standard */
    int cw_afc;      /* 1 = keep the signal centred automatically */
    int cw_large;    /* 1 = large decoded text */
    int locked;   /* buttons locked (Select + Menu toggles) */
    double wf_center_req;
    server_def server;
    char ident[64];
    double my_lat, my_lon; /* used to sort receivers by distance */
    char my_place[64];     /* e.g. "Bacoor, Philippines" */
    int loc_auto;          /* 1 = look up my_lat/my_lon from the IP address at start */
    server_def list[32];
    int nlist;
} st;

/* ------------------------------------------------------------------ input */

enum {
    A_LEFT, A_RIGHT, A_UP, A_DOWN, A_A, A_B, A_X, A_Y, A_L1, A_R1, A_L2, A_R2,
    A_SELECT, A_START, A_MENU, A_VOLUP, A_VOLDN, A_COUNT
};
/* RG35XX Plus (stock fw) joystick button numbers, confirmed on the device.
 * D-pad arrives as hat 0 (up=1, right=2, down=4, left=8). Volume keys are
 * handled by the system, so the app does not use them. -1 = not a button. */
static const int btn_map[A_COUNT] = {
    [A_LEFT] = -1, [A_RIGHT] = -1, [A_UP] = -1, [A_DOWN] = -1,
    [A_A] = 0, [A_B] = 1, [A_X] = 3, [A_Y] = 2,
    [A_L1] = 4, [A_R1] = 5, [A_L2] = 9, [A_R2] = 10,
    [A_SELECT] = 6, [A_START] = 7, [A_MENU] = 8,
    [A_VOLUP] = 14, [A_VOLDN] = 13,
};
static Uint32 vol_time; /* when the volume was last changed (shows "VOL nn") */

/* Clock: the device's own clock is unreliable (stock firmware shows 2022), so the
 * time shown comes from the internet and the time zone from the IP location. */
static struct {
    int ok;
    time_t utc0;  /* UTC at t0 */
    Uint32 t0;    /* SDL_GetTicks() at utc0 */
    long offset;  /* seconds east of UTC */
} clk;

/* Current UTC for everything the app shows, best source first:
 * 1. NTP (internet time servers, ~0.01-0.1 s; device clock + measured offset),
 * 2. the location lookup's HTTP date (ip-api, whole seconds, ~1-2 s late),
 * 3. the device clock, once plausible (it starts in 2022 until set).
 * Returns the source (3/2/1) or 0 when no time is known. Defined after ns. */
static int app_utc(double *utc);

/* Local time for display: UTC + the location's offset (ip-api), else the device
 * time zone. Returns 0 when no time is known. */
static int app_local_tm(struct tm *tm)
{
    double u;
    if (!app_utc(&u)) return 0;
    time_t t = (time_t)floor(u);
    if (clk.ok) {
        t += clk.offset;
        gmtime_r(&t, tm);
    } else {
        localtime_r(&t, tm);
    }
    return 1;
}
static int pressed[A_COUNT];
static Uint32 press_time[A_COUNT], repeat_time[A_COUNT];

/* ------------------------------------------------------------------ settings */

/* Parses "[owrx|kiwi] address [name]". The address is a URL copied from the
 * browser (http/https) or host[:port] (port 8073 assumed). */
static void parse_server(const char *s, server_def *out)
{
    char buf[400];
    snprintf(buf, sizeof buf, "%s", s);
    char *nl = strpbrk(buf, "\r\n");
    if (nl) *nl = 0;
    char *p = buf;
    memset(out, 0, sizeof *out);
    out->net = NET_KIWI;
    while (*p == ' ' || *p == '\t') p++;
    if (!strncmp(p, "owrx ", 5) || !strncmp(p, "openwebrx ", 10)) {
        out->net = NET_OWRX;
        p = strchr(p, ' ');
    } else if (!strncmp(p, "kiwi ", 5)) {
        p += 5;
    }
    while (*p == ' ' || *p == '\t') p++;
    char *name = strpbrk(p, " \t");
    if (name) {
        *name++ = 0;
        while (*name == ' ' || *name == '\t') name++;
    }
    if (!url_split(p, out->host, sizeof out->host, &out->port, out->path, sizeof out->path, &out->tls)) {
        /* bare host[:port] */
        char *slash = strchr(p, '/');
        snprintf(out->path, sizeof out->path, "%s", slash ? slash : "/");
        if (slash) *slash = 0;
        char *colon = strrchr(p, ':');
        out->port = 8073;
        if (colon) {
            *colon = 0;
            out->port = atoi(colon + 1);
        }
        snprintf(out->host, sizeof out->host, "%.199s", p);
    }
    snprintf(out->name, sizeof out->name, "%.63s", (name && *name) ? name : out->host);
}

static void format_server(const server_def *s, char *out, size_t n)
{
    snprintf(out, n, "%s%s://%s:%d%s  %s", s->net == NET_OWRX ? "owrx " : "", s->tls ? "https" : "http",
             s->host, s->port, s->net == NET_OWRX ? s->path : "", s->name);
}

static void load_servers(void)
{
    FILE *f = fopen("servers.txt", "r");
    st.nlist = 0;
    if (!f) return;
    char line[300];
    while (fgets(line, sizeof line, f) && st.nlist < 32) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || !*p) continue;
        parse_server(p, &st.list[st.nlist++]);
    }
    fclose(f);
}

static void load_settings(void)
{
    st.freq = 7100000;
    st.mode = M_LSB;
    st.bwi = 0;
    st.step = 3;
    st.zoom = 8;
    st.vol = 100;
    st.band = 9;
    st.my_lat = NAN; /* unknown until looked up from the IP address (or set by hand) */
    st.my_lon = NAN;
    st.my_place[0] = 0;
    st.loc_auto = 1;
    st.cw_sens = MORSE_SENS_NORMAL;
    st.cw_spacing = 1;
    st.sstv_autosave = 1;
    st.sstv_mode = -1;
    st.timesync = 1;
    st.toasts = 1;
    st.bt_sound = 1;
    st.ap_extras = 1;
    snprintf(st.ident, sizeof st.ident, "RG35XX-SDR");
    st.server.host[0] = 0;

    FILE *f = fopen("settings.cfg", "r");
    if (!f) return;
    char line[300];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *v = eq + 1;
        char *nl = strpbrk(v, "\r\n");
        if (nl) *nl = 0;
        if (!strcmp(line, "server")) parse_server(v, &st.server);
        else if (!strcmp(line, "server_country")) snprintf(st.server.country, sizeof st.server.country, "%s", v);
        else if (!strcmp(line, "ident")) snprintf(st.ident, sizeof st.ident, "%s", v);
        else if (!strcmp(line, "freq")) st.freq = atoll(v);
        else if (!strcmp(line, "mode")) st.mode = atoi(v);
        else if (!strcmp(line, "bw")) st.bwi = atoi(v);
        else if (!strcmp(line, "step")) st.step = atoi(v);
        else if (!strcmp(line, "zoom")) st.zoom = atoi(v);
        /* "vol" from older versions is ignored (it was stuck low); "volume" is current */
        else if (!strcmp(line, "volume")) st.vol = atoi(v);
        else if (!strcmp(line, "automode")) st.automode = atoi(v) != 0;
        else if (!strcmp(line, "clock24")) st.clock24 = atoi(v) != 0;
        else if (!strcmp(line, "noise_filter")) st.nr = atoi(v);
        else if (!strcmp(line, "time_sync")) st.timesync = atoi(v) != 0;
        else if (!strcmp(line, "bt_sound")) st.bt_sound = atoi(v) != 0;
        else if (!strcmp(line, "bt_last")) snprintf(st.bt_last, sizeof st.bt_last, "%s", v);
        else if (!strcmp(line, "airpods_controls")) st.ap_extras = atoi(v) != 0;
        else if (!strcmp(line, "my_lat")) st.my_lat = atof(v);
        else if (!strcmp(line, "my_lon")) st.my_lon = atof(v);
        else if (!strcmp(line, "my_place")) snprintf(st.my_place, sizeof st.my_place, "%s", v);
        else if (!strcmp(line, "location_auto")) st.loc_auto = atoi(v) != 0;
        else if (!strcmp(line, "cw_sensitivity")) st.cw_sens = atoi(v);
        else if (!strcmp(line, "cw_wpm")) st.cw_wpm = atoi(v);
        else if (!strcmp(line, "cw_spacing")) st.cw_spacing = atoi(v) != 0;
        else if (!strcmp(line, "cw_autocentre")) st.cw_afc = atoi(v) != 0;
        else if (!strcmp(line, "cw_large_text")) st.cw_large = atoi(v) != 0;
        else if (!strcmp(line, "sstv_autosave")) st.sstv_autosave = atoi(v) != 0;
        else if (!strcmp(line, "sstv_fullscreen")) st.sstv_full = atoi(v) != 0;
        else if (!strcmp(line, "sstv_mode")) st.sstv_mode = atoi(v);
        else if (!strcmp(line, "stt_language")) snprintf(st.stt_lang, sizeof st.stt_lang, "%s", v);
        else if (!strcmp(line, "stt_large_text")) st.stt_large = atoi(v) != 0;
        else if (!strcmp(line, "auto_reconnect")) st.autorc = atoi(v) != 0;
        else if (!strcmp(line, "popup_messages")) st.toasts = atoi(v) != 0;
        else if (!strcmp(line, "reconnect_retries")) st.rc_tries = !strcmp(v, "always") ? RC_ALWAYS : atoi(v);
        /* old btn_* lines from v0.1 are ignored: the mapping is now built in */
    }
    fclose(f);
    /* Older versions wrote a built-in Singapore position without my_place; only a
     * position that came from a lookup (or was named by hand) is trusted. */
    if (!st.my_place[0]) st.my_lat = st.my_lon = NAN;
    if (st.mode < 0 || st.mode >= M_COUNT) st.mode = M_AM;
    if (st.bwi < 0 || st.bwi >= modes[st.mode].nbw) st.bwi = 0;
    if (st.step < 0 || st.step >= NSTEPS) st.step = 3;
    if (st.zoom < 0) st.zoom = 8;
    if (st.zoom > KIWI_MAX_ZOOM) st.zoom = KIWI_MAX_ZOOM; /* KiwiSDR waterfall too slow above 10 */
    if (st.vol < 0 || st.vol > 100) st.vol = 100;
    if (st.nr < 0 || st.nr >= NR_LEVELS) st.nr = 0;
    if (st.cw_sens < MORSE_SENS_LOW || st.cw_sens > MORSE_SENS_HIGH) st.cw_sens = MORSE_SENS_NORMAL;
    if (st.cw_wpm < 0 || st.cw_wpm > 50 || (st.cw_wpm > 0 && st.cw_wpm < 5)) st.cw_wpm = 0;
    if (st.sstv_mode < -1 || st.sstv_mode >= sstv_mode_count()) st.sstv_mode = -1;
    if (st.rc_tries < 1 || st.rc_tries > RC_ALWAYS) st.rc_tries = 3;
}

static void save_settings(void)
{
    FILE *f = fopen("settings.cfg", "w");
    if (!f) return;
    fprintf(f, "# RG35XX SDR settings (rewritten on exit)\n");
    if (st.server.host[0]) {
        char sv[400];
        format_server(&st.server, sv, sizeof sv);
        fprintf(f, "server=%s\n", sv);
        if (st.server.country[0]) fprintf(f, "server_country=%s\n", st.server.country);
    }
    fprintf(f, "ident=%s\nfreq=%lld\nmode=%d\nbw=%d\nstep=%d\nzoom=%d\nvolume=%d\nautomode=%d\nclock24=%d\n",
            st.ident, st.freq, st.mode, st.bwi, st.step, st.zoom, st.vol, st.automode, st.clock24);
    fprintf(f, "# noise filter 0 = off, 1 (light) .. 5 (strong)\nnoise_filter=%d\n", st.nr);
    fprintf(f, "# Settings: time_sync 1 = set the device clock from the internet at start;\n"
               "# bt_sound 1 = radio sound to a connected Bluetooth audio device; bt_last = reconnected at start\n"
               "time_sync=%d\nbt_sound=%d\nbt_last=%s\n"
               "# airpods_controls 1 = AirPods battery / noise control page (Apple accessory protocol)\n"
               "airpods_controls=%d\n",
            st.timesync, st.bt_sound, st.bt_last, st.ap_extras);
    fprintf(f, "# Morse decoder (Menu > Morse decoder): sensitivity 0 low 1 normal 2 high, wpm 0 = auto\n"
               "cw_sensitivity=%d\ncw_wpm=%d\ncw_spacing=%d\ncw_autocentre=%d\ncw_large_text=%d\n",
            st.cw_sens, st.cw_wpm, st.cw_spacing, st.cw_afc, st.cw_large);
    fprintf(f, "# SSTV (Start while SSTV is on): sstv_mode -1 = AUTO, else a mode number for Start receiving now\n"
               "sstv_autosave=%d\nsstv_fullscreen=%d\nsstv_mode=%d\n",
            st.sstv_autosave, st.sstv_full, st.sstv_mode);
    fprintf(f, "# Speech to text (X = captions on/off, Select + X = big captions; languages in Settings)\n"
               "stt_language=%s\nstt_large_text=%d\n",
            st.stt_lang, st.stt_large);
    char rt[8];
    if (st.rc_tries == RC_ALWAYS) snprintf(rt, sizeof rt, "always");
    else snprintf(rt, sizeof rt, "%d", st.rc_tries);
    fprintf(f, "# Settings > Auto reconnect: 1 = reconnect when the receiver connection drops;\n"
               "# reconnect_retries = 1, 2, 3 or always\n"
               "auto_reconnect=%d\nreconnect_retries=%s\n",
            st.autorc, rt);
    fprintf(f, "# Settings > Pop-up messages: 0 = hide all pop-up (toast) messages\n"
               "popup_messages=%d\n", st.toasts);
    fprintf(f, "# your location, used to sort receivers by distance.\n"
               "# location_auto=1 looks it up from your internet address (ip-api.com) at start;\n"
               "# set location_auto=0 to keep my_lat/my_lon fixed.\n"
               "location_auto=%d\n",
            st.loc_auto);
    if (st.my_place[0] && !isnan(st.my_lat))
        fprintf(f, "my_lat=%.4f\nmy_lon=%.4f\nmy_place=%s\n", st.my_lat, st.my_lon, st.my_place);
    fclose(f);
}

/* ------------------------------------------------------------------ audio */

/* Playback ring buffer of stereo frames (mono sound has L = R). count/r/w are in frames. */
static struct {
    pthread_mutex_t m;
    int16_t buf[48000 * 2][2];
    int r, w, count;
    double rate;
    int prebuf;
} ab = { .m = PTHREAD_MUTEX_INITIALIZER, .prebuf = 1 };

static SDL_AudioDeviceID audio_dev;
static int audio_dev_rate;
static long audio_total; /* samples received (diagnostics) */
static double audio_sumsq;
static int audio_peak;

/* Squelch levels: SQL 0 = off, SQL 1..15 open the audio only when the signal is
 * stronger than this many dBm (5 dB apart: SQL 1 lets almost everything through,
 * SQL 9 ~S9, SQL 15 only very strong stations at about S9+28). */
static const int sql_db[] = { -150, -115, -110, -105, -100, -95, -90, -85, -80, -75,
                              -70, -65, -60, -55, -50, -45 };
#define NSQL (int)(sizeof sql_db / sizeof sql_db[0])
static int sql_hang;            /* samples the KiwiSDR squelch stays open after signal drops */
static volatile int sql_closed; /* for the on-screen indicator */

/* Squelch works in AM, LSB, USB and NFM (user preference). */
static int sql_mode_ok(int m) { return m == M_AM || m == M_LSB || m == M_USB || m == M_NFM; }
static int sql_active(void) { return st.sql > 0 && sql_mode_ok(st.mode); }

static kiwi *K;
static nr *NR;    /* noise filter (only touches the audio you hear) */
static morse *MD; /* Morse decoder */
static sstv *SV;  /* SSTV picture decoder */
static int sstv_from_file; /* dev aid: SDR_SSTV_FILE feeds a recording instead of the radio */
static int is_owrx(void);

/* Queues n frames for playback (L and R may be the same buffer for mono).
 * gate = KiwiSDR squelch: frames are silenced once the hang time runs out. */
static void play_frames(const int16_t *L, const int16_t *R, int n, double rate, int gate)
{
    const int cap = (int)(sizeof ab.buf / sizeof ab.buf[0]);
    pthread_mutex_lock(&ab.m);
    ab.rate = rate;
    audio_total += n;
    for (int i = 0; i < n; i++) { audio_sumsq += (double)L[i] * L[i]; if (abs(L[i]) > audio_peak) audio_peak = abs(L[i]); }
    for (int i = 0; i < n; i++) {
        int16_t l = L[i], r = R[i];
        if (gate) {
            if (sql_hang > 0) sql_hang--;
            else l = r = 0;
        }
        if (ab.count == cap) { ab.r = (ab.r + 1) % cap; ab.count--; }
        ab.buf[ab.w][0] = l;
        ab.buf[ab.w][1] = r;
        ab.w = (ab.w + 1) % cap;
        ab.count++;
    }
    pthread_mutex_unlock(&ab.m);
}

/* KiwiSDR loudness match. A KiwiSDR's own AGC delivers quieter audio than
 * OpenWebRX (measured: strong AM station peaks ~-9 dBFS / RMS -18 dBFS, weak
 * signals and band noise ~-33 dBFS, vs ~-16 dBFS for everything on OpenWebRX),
 * so the same VOL sounded much quieter on a KiwiSDR. This leveler brings Kiwi
 * audio up to the OpenWebRX level: peak envelope follower (fast attack, slow
 * release), up to +18 dB of gain, never turns anything down, and a soft limiter
 * so the boost can't clip. Only the sound you hear goes through it. */
#define KL_TARGET 20000.0  /* wanted peak level (of 32767) */
#define KL_GMAX   8.0      /* at most +18 dB */
static void kiwi_level(int16_t *x, int n, double rate)
{
    static double env = KL_TARGET, g = 1.0;
    static int hold;
    const double att = 1.0 - exp(-1.0 / (0.002 * rate));   /* envelope up: 2 ms */
    const double rel = exp(-1.0 / (0.8 * rate));           /* envelope down: 0.8 s */
    const double gdn = 1.0 - exp(-1.0 / (0.003 * rate));   /* gain down: 3 ms */
    const double gup = 1.0 - exp(-1.0 / (0.6 * rate));     /* gain up: 0.6 s */
    const int hold_n = (int)(0.25 * rate);                 /* keep the gain through short pauses */
    for (int i = 0; i < n; i++) {
        double a = fabs((double)x[i]);
        if (a > env) { env += (a - env) * att; hold = hold_n; }
        else if (hold > 0) hold--;
        else env *= rel;
        double gt = KL_TARGET / (env > 1.0 ? env : 1.0);
        if (gt > KL_GMAX) gt = KL_GMAX;
        if (gt < 1.0) gt = 1.0;
        g += (gt - g) * (gt < g ? gdn : gup);
        double y = x[i] * g;
        /* soft limiter above 24000: smoothly approaches 32767 */
        double ay = fabs(y);
        if (ay > 24000.0) {
            ay = 24000.0 + 8767.0 * tanh((ay - 24000.0) / 8767.0);
            y = y < 0 ? -ay : ay;
        }
        x[i] = (int16_t)lrint(y);
    }
}

static void on_audio(void *user, const int16_t *s, int n, double rate)
{
    (void)user;
    /* OpenWebRX sends WFM at 48 kHz and everything else at 12 kHz. Right after a
     * mode change a few packets of the old kind still arrive; playing them would
     * reopen the sound device twice (a click/gap), so drop them. */
    if (is_owrx()) {
        double expect = st.mode == M_WFM ? 48000 : 12000;
        if (fabs(rate - expect) > 500) return;
    }
    if (st.cwdec) {
        /* CW mode puts the signal at the 500 Hz pitch inside a 250..750 Hz filter;
         * looking only there keeps the decoder off noise. USB/LSB: any tone. */
        if (st.mode == M_CW) morse_set_range(MD, 300, 750);
        else morse_set_range(MD, 300, 1200);
        morse_feed(MD, s, n, rate); /* before squelch: the decoder needs everything */
    }
    if (st.sstv && !sstv_from_file) sstv_feed(SV, s, n, rate); /* before squelch too */
    songid_feed(s, n, rate); /* song recognition: untouched audio (does nothing unless listening) */
    /* Noise filter: after the decoders (they need the untouched audio), before
     * the squelch. Runs on a copy since the packet buffer isn't ours. */
    static int16_t *nrbuf;
    static int nrcap;
    int nrl = st.nr;
    int kiwi_lv = !is_owrx(); /* KiwiSDR loudness match (kiwi_level) */
    if (nrl > 0 || kiwi_lv) {
        if (n > nrcap) {
            int16_t *nb = realloc(nrbuf, sizeof *nb * (size_t)n);
            if (nb) { nrbuf = nb; nrcap = n; }
        }
        if (n <= nrcap) {
            memcpy(nrbuf, s, sizeof *nrbuf * (size_t)n);
            if (nrl > 0) nr_process(NR, nrbuf, n, rate, nrl);
            if (kiwi_lv) kiwi_level(nrbuf, n, rate);
            s = nrbuf;
        }
    }
    if (nrl <= 0) nr_process(NR, NULL, 0, rate, 0); /* off: forget state */
    /* KiwiSDR squelch is done here: the S-meter value arrives in the same packet as
     * this audio, so they line up. OpenWebRX squelches on the server. */
    int gate = !is_owrx() && sql_active();
    if (gate && kiwi_smeter_dbm(K) >= sql_db[st.sql]) sql_hang = (int)(rate * 0.6);
    play_frames(s, s, n, rate, gate);
    if (!is_owrx()) sql_closed = gate && sql_hang <= 0;
    /* captions hear what you hear (after the noise filter); a closed KiwiSDR
     * squelch is fed as silence. Mute / volume don't matter. */
    if (st.stt) stt_feed(s, n, rate, !is_owrx() && sql_closed);
}

/* ---- FM stereo (OpenWebRX+ BCFM) ----
 * The BCFM decoder always sends L,R; a mono station (no 19 kHz pilot) comes as
 * L = R. So "the station is stereo" = clearly different L and R on a real
 * signal, for 1 s in a row. Latched until the next tune (stereo stations often
 * talk with the voice in the middle, which looks mono). */
static nr *NR2;                 /* noise filter for the right channel in stereo */
static volatile int stereo_reset; /* set on tuning: forget the detection */
static volatile int stereo_seen;  /* this station broadcasts stereo -> STR */

static void on_audio_lr(void *user, const int16_t *lr, int n, double rate)
{
    (void)user;
    if (!is_owrx() || st.mode != M_WFM || fabs(rate - 48000) > 500) return;
    static int16_t *L, *R;
    static int capn;
    if (n > capn) {
        int16_t *a = realloc(L, sizeof *a * (size_t)n), *b = a ? realloc(R, sizeof *b * (size_t)n) : NULL;
        if (a) L = a;
        if (b) R = b;
        if (!a || !b) return;
        capn = n;
    }
    static double side, mid;
    static int cnt, hits;
    if (stereo_reset) { stereo_reset = 0; side = mid = 0; cnt = hits = 0; stereo_seen = 0; }
    for (int i = 0; i < n; i++) {
        int l = lr[2 * i], r = lr[2 * i + 1];
        double d = l - r, s = l + r;
        side += d * d;
        mid += s * s;
        L[i] = (int16_t)l;
        R[i] = (int16_t)r;
    }
    cnt += n;
    if (cnt >= (int)(rate / 2)) { /* every 0.5 s */
        /* Measured on a live BCFM receiver: a stereo station has L-R 5..10 dB below
         * L+R; noise (no station, weak station) has L-R as loud as L+R (~0 dB,
         * unrelated channels) because the decoder doesn't mute L-R without a
         * pilot; a clean mono station has almost no L-R. So stereo = L-R between
         * 18 and 3 dB below L+R, for 2 s in a row. */
        int loud = mid > (double)cnt * 800.0 * 800.0;          /* not silence / dead air */
        int diff = side > mid * 0.0158 && side < mid * 0.50;   /* -18 .. -3 dB */
        hits = loud && diff ? hits + 1 : 0;
        if (hits >= 4) stereo_seen = 1;
        if (getenv("KIWI_DEBUG"))
            fprintf(stderr, "[stereo] %.3f MHz level %.0f dB  L-R vs L+R %.1f dB  -> %s\n", st.freq / 1e6,
                    10 * log10(mid / cnt + 1),
                    mid > 0 ? 10 * log10(side / mid + 1e-12) : -120.0, stereo_seen ? "STEREO" : "mono so far");
        side = mid = 0;
        cnt = 0;
    }
    /* Stereo only on a station detected as stereo: elsewhere the L-R channel is
     * just hiss (the decoder doesn't blend to mono by itself), like a car radio. */
    int stereo = st.stereo && stereo_seen;
    if (!stereo)
        for (int i = 0; i < n; i++) L[i] = (int16_t)((L[i] + R[i]) / 2);
    if (songid_state(NULL) == SID_LISTEN) { /* song recognition wants mono, before the noise filter */
        if (stereo) {
            static int16_t *M;
            static int capm;
            if (n > capm) {
                int16_t *nm = realloc(M, sizeof *nm * (size_t)n);
                if (nm) { M = nm; capm = n; }
            }
            if (n <= capm) {
                for (int i = 0; i < n; i++) M[i] = (int16_t)((L[i] + R[i]) / 2);
                songid_feed(M, n, rate);
            }
        } else songid_feed(L, n, rate);
    }
    int nrl = st.nr;
    if (nrl > 0) {
        nr_process(NR, L, n, rate, nrl);
        if (stereo) nr_process(NR2, R, n, rate, nrl);
    } else {
        nr_process(NR, NULL, 0, rate, 0);
        nr_process(NR2, NULL, 0, rate, 0);
    }
    play_frames(L, stereo ? R : L, n, rate, 0);
    if (st.stt) {
        if (stereo) /* captions want mono */
            for (int i = 0; i < n; i++) R[i] = (int16_t)((L[i] + R[i]) / 2);
        stt_feed(stereo ? R : L, n, rate, 0);
    }
}

/* Takes n stereo frames from the playback buffer (with volume), for whichever
 * output is active: the SDL callback (speaker) or the Bluetooth thread. */
static volatile int out_bt; /* the Bluetooth thread is the output */

static void fill_out(int16_t *out, int n, int rate)
{
    const int cap = (int)(sizeof ab.buf / sizeof ab.buf[0]);
    float vf = st.vol / 100.0f;
    float gain = st.muted ? 0.0f : vf * vf; /* squared: feels even across the range */
    /* On Bluetooth the headphones' own volume is VOL (netctl.c nc_hp_*): the app
     * sends full level, so the headphones get the full sound quality and the
     * volume is the same whether set on the handheld or on the AirPods. */
    if (out_bt && !st.muted) gain = 1.0f;

    pthread_mutex_lock(&ab.m);
    if (ab.count > rate * 8 / 10) { /* too much latency: drop down to 0.3 s */
        int drop = ab.count - rate * 3 / 10;
        ab.r = (ab.r + drop) % cap;
        ab.count -= drop;
    }
    if (ab.prebuf && ab.count < rate / 4) {
        memset(out, 0, sizeof *out * 2 * (size_t)n);
        pthread_mutex_unlock(&ab.m);
        return;
    }
    ab.prebuf = 0;
    for (int i = 0; i < n; i++) {
        if (ab.count == 0) {
            out[2 * i] = out[2 * i + 1] = 0;
            ab.prebuf = 1;
            continue;
        }
        for (int c = 0; c < 2; c++) {
            float v = ab.buf[ab.r][c] * gain;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[2 * i + c] = (int16_t)v;
        }
        ab.r = (ab.r + 1) % cap;
        ab.count--;
    }
    pthread_mutex_unlock(&ab.m);
}

static void audio_cb(void *user, Uint8 *stream, int len)
{
    (void)user;
    fill_out((int16_t *)stream, len / 4, audio_dev_rate);
}

/* ---- Bluetooth output: through our private PulseAudio (netctl.c starts it with
 * the Bluetooth module) to the device's "bluez_sink.<MAC>.a2dp_sink", using
 * libpulse-simple (loaded at run time). Verified on the device (AirpodsTest app,
 * 2026-11-15): AirPods and a Bluetooth speaker play. */
#include <dlfcn.h>
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_ss_;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_attr_;
static struct {
    int loaded;
    void *(*snew)(const char *server, const char *name, int dir, const char *dev, const char *stream,
                  const pa_ss_ *ss, const void *map, const pa_attr_ *attr, int *err);
    int (*write)(void *s, const void *data, size_t bytes, int *err);
    void (*free)(void *s);
    const char *(*strerror)(int err);
} PA;
static pthread_t bt_thr;
static volatile int bt_running, bt_dead;
static int bt_rate;
static void *bt_pa;

static int pa_load(void)
{
    if (PA.loaded) return PA.loaded > 0;
    PA.loaded = -1;
    void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    void *h2 = dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!h || !h2) { fprintf(stderr, "bluetooth audio: %s\n", dlerror()); return 0; }
    PA.snew = dlsym(h, "pa_simple_new");
    PA.write = dlsym(h, "pa_simple_write");
    PA.free = dlsym(h, "pa_simple_free");
    PA.strerror = dlsym(h2, "pa_strerror");
    if (PA.snew && PA.write && PA.free && PA.strerror) PA.loaded = 1;
    return PA.loaded > 0;
}

/* The radio audio (12 or 48 kHz) is resampled to 44.1 kHz here (linear
 * interpolation); PulseAudio then sends it on as it likes. */
#define BT_OUT_RATE 44100
static int16_t bt_chunk[256 * 2];
static int bt_ci = 256;

static void bt_next_in(int *l, int *r)
{
    if (bt_ci >= 256) {
        fill_out(bt_chunk, 256, bt_rate);
        bt_ci = 0;
    }
    *l = bt_chunk[2 * bt_ci];
    *r = bt_chunk[2 * bt_ci + 1];
    bt_ci++;
}

static void *bt_thread(void *u)
{
    (void)u;
    static int16_t buf[1024 * 2];
    long frames = 0;
    double step = (double)bt_rate / BT_OUT_RATE, frac = 0, sumsq = 0;
    long nsq = 0;
    Uint32 last_lvl = SDL_GetTicks();
    int al, ar, bl, br;
    bt_ci = 256;
    bt_next_in(&al, &ar);
    bt_next_in(&bl, &br);
    while (bt_running) {
        for (int i = 0; i < 1024; i++) {
            int l = (int)(al + (bl - al) * frac), r = (int)(ar + (br - ar) * frac);
            buf[2 * i] = (int16_t)l;
            buf[2 * i + 1] = (int16_t)r;
            sumsq += (double)l * l;
            frac += step;
            while (frac >= 1.0) {
                al = bl;
                ar = br;
                bt_next_in(&bl, &br);
                frac -= 1.0;
            }
        }
        nsq += 1024;
        if (SDL_GetTicks() - last_lvl > 30000) { /* audio level into Bluetooth, for the log */
            last_lvl = SDL_GetTicks();
            double rms = sqrt(sumsq / (nsq ? nsq : 1));
            fprintf(stderr, "[audio] bluetooth level: rms %.0f (%.0f dBFS), %ld frames so far\n", rms,
                    rms > 0 ? 20 * log10(rms / 32768) : -120.0, frames);
            sumsq = 0;
            nsq = 0;
        }
        int err = 0;
        if (PA.write(bt_pa, buf, sizeof buf, &err) < 0) { /* blocks: paces the playback */
            fprintf(stderr, "[audio] bluetooth write failed: %s\n", PA.strerror(err));
            bt_dead = 1;
            break;
        }
        frames += 1024;
        if (frames == 1024) fprintf(stderr, "[audio] bluetooth: first frames written\n");
    }
    fprintf(stderr, "[audio] bluetooth output stopped after %ld frames\n", frames);
    return NULL;
}

static void bt_stop(void)
{
    if (!bt_pa) return;
    bt_running = 0;
    pthread_join(bt_thr, NULL);
    out_bt = 0;
    PA.free(bt_pa);
    bt_pa = NULL;
}

/* Opens the Bluetooth device's PulseAudio output and starts the thread. */
static int bt_start(const char *mac, int rate)
{
    const char *server = nc_pulse_server();
    if (!server || !pa_load()) return 0;
    char sink[64];
    snprintf(sink, sizeof sink, "bluez_sink.%s.a2dp_sink", mac);
    for (char *p = sink + 11; *p && p < sink + 28; p++) if (*p == ':') *p = '_';
    pa_ss_ ss = { 3 /* S16LE */, BT_OUT_RATE, 2 };
    /* ~200 ms buffer (libpulse's default is ~2 s: tuning would lag) */
    pa_attr_ at = { (uint32_t)-1, BT_OUT_RATE * 4 / 5, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 };
    int err = 0;
    void *s = PA.snew(server, "RG35xx SDR", 1 /* playback */, sink, "radio", &ss, NULL, &at, &err);
    if (!s) { fprintf(stderr, "bluetooth audio open %s failed: %s\n", sink, PA.strerror(err)); return 0; }
    bt_pa = s;
    bt_rate = rate;
    bt_dead = 0;
    bt_running = 1;
    out_bt = 1;
    if (pthread_create(&bt_thr, NULL, bt_thread, NULL) != 0) {
        PA.free(s);
        bt_pa = NULL;
        bt_running = 0;
        out_bt = 0;
        return 0;
    }
    fprintf(stderr, "audio: bluetooth %s, radio %d Hz -> %d Hz (resampled in the app)\n", sink, rate, BT_OUT_RATE);
    return 1;
}

/* Where the sound goes: "" = the device's speaker / headphone jack, else the
 * Bluetooth address of a connected audio device (through bluez-alsa). */
static void show_toast(const char *s);
static Uint32 bt_test_until, bt_test_last; /* "Test sound": tone end time, last fill */
static char audio_route[18];
static char audio_bt_failed[18]; /* a device whose sound failed: retried every 8 s while it stays connected */
static Uint32 audio_bt_fail_time;
static Uint32 audio_bt_toast_time; /* "Bluetooth sound lost/failed" at most once a minute */

static void audio_bt_failed_now(const char *mac, const char *msg)
{
    snprintf(audio_bt_failed, sizeof audio_bt_failed, "%s", mac);
    audio_bt_fail_time = SDL_GetTicks();
    if (!audio_bt_toast_time || SDL_GetTicks() - audio_bt_toast_time > 60000) {
        audio_bt_toast_time = SDL_GetTicks();
        show_toast(msg);
    } else {
        fprintf(stderr, "[audio] %s (message not repeated)\n", msg);
    }
}
static void show_toast(const char *s);

/* The speaker (SDL). Bluetooth uses its own output (bt_start), see audio_update. */
static SDL_AudioDeviceID audio_open_route(SDL_AudioSpec *w, SDL_AudioSpec *have)
{
    return SDL_OpenAudioDevice(NULL, 0, w, have, 0);
}

static void audio_update(void)
{
    pthread_mutex_lock(&ab.m);
    int want = (int)lround(ab.rate);
    pthread_mutex_unlock(&ab.m);
    if (want <= 0 || want == audio_dev_rate) return;

    if (audio_dev) { SDL_CloseAudioDevice(audio_dev); audio_dev = 0; }
    bt_stop();
    if (audio_route[0]) {
        if (bt_start(audio_route, want)) {
            pthread_mutex_lock(&ab.m);
            audio_dev_rate = want;
            ab.prebuf = 1;
            pthread_mutex_unlock(&ab.m);
            return;
        }
        audio_bt_failed_now(audio_route, "Bluetooth sound failed - playing on the speaker");
        audio_route[0] = 0;
    }
    SDL_AudioSpec w, have;
    SDL_zero(w);
    w.freq = want;
    w.format = AUDIO_S16SYS;
    w.channels = 2; /* always stereo frames; mono sound is L = R */
    w.samples = 1024;
    w.callback = audio_cb;
    audio_dev = audio_open_route(&w, &have);
    if (!audio_dev) {
        fprintf(stderr, "audio open failed: %s\n", SDL_GetError());
        audio_dev_rate = want; /* don't retry every frame */
        return;
    }
    pthread_mutex_lock(&ab.m);
    audio_dev_rate = want;
    ab.prebuf = 1;
    pthread_mutex_unlock(&ab.m);
    SDL_PauseAudioDevice(audio_dev, 0);
    fprintf(stderr, "audio: %d Hz\n", want);
}

/* ------------------------------------------------------------------ waterfall data */

#define WFQ 8
static struct {
    pthread_mutex_t m;
    float dbm[WFQ][1024];
    int n[WFQ];
    double start[WFQ], span[WFQ];
    int r, w, count;
} wq = { .m = PTHREAD_MUTEX_INITIALIZER };

static void on_wf(void *user, const float *dbm, int n, double start, double span)
{
    (void)user;
    pthread_mutex_lock(&wq.m);
    if (wq.count == WFQ) { wq.r = (wq.r + 1) % WFQ; wq.count--; }
    memcpy(wq.dbm[wq.w], dbm, (size_t)n * sizeof *dbm);
    wq.n[wq.w] = n;
    wq.start[wq.w] = start;
    wq.span[wq.w] = span;
    wq.w = (wq.w + 1) % WFQ;
    wq.count++;
    pthread_mutex_unlock(&wq.m);
}

static uint32_t wf_pix[WF_H][W];
static int wf_top; /* index of the newest row */
static float spec[W];
static int spec_valid;
static double disp_start = -1, disp_span = -1;
static int disp_n; /* waterfall bins in the newest line */
static float floor_db = -110;
static uint32_t palette[256];

static void build_palette(void)
{
    static const struct { float p; int r, g, b; } stops[] = {
        { 0.00f, 0, 0, 16 }, { 0.25f, 0, 0, 160 }, { 0.50f, 0, 192, 255 },
        { 0.70f, 255, 255, 0 }, { 0.85f, 255, 64, 0 }, { 1.00f, 255, 255, 255 },
    };
    for (int i = 0; i < 256; i++) {
        float p = i / 255.0f;
        int s = 0;
        while (s < 4 && p > stops[s + 1].p) s++;
        float t = (p - stops[s].p) / (stops[s + 1].p - stops[s].p);
        int r = (int)(stops[s].r + t * (stops[s + 1].r - stops[s].r));
        int g = (int)(stops[s].g + t * (stops[s + 1].g - stops[s].g));
        int b = (int)(stops[s].b + t * (stops[s + 1].b - stops[s].b));
        palette[i] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
}

static void wf_clear(void)
{
    memset(wf_pix, 0, sizeof wf_pix);
    spec_valid = 0;
}

static void wf_shift(int dx) /* positive dx: content moves left (window moved up in freq) */
{
    if (dx >= W || dx <= -W) { wf_clear(); return; }
    for (int y = 0; y < WF_H; y++) {
        uint32_t *row = wf_pix[y];
        if (dx > 0) {
            memmove(row, row + dx, (size_t)(W - dx) * 4);
            memset(row + W - dx, 0, (size_t)dx * 4);
        } else {
            memmove(row - dx, row, (size_t)(W + dx) * 4);
            memset(row, 0, (size_t)(-dx) * 4);
        }
    }
    if (dx > 0) {
        memmove(spec, spec + dx, (size_t)(W - dx) * sizeof *spec);
        for (int x = W - dx; x < W; x++) spec[x] = floor_db;
    } else {
        memmove(spec - dx, spec, (size_t)(W + dx) * sizeof *spec);
        for (int x = 0; x < -dx; x++) spec[x] = floor_db;
    }
}

static double pix_start;          /* frequency the stored waterfall pixels line up with */
static Uint32 view_hold_until;    /* view moved ahead of the server: lines from an older position
                                   * are drawn where they belong (or skipped) until one arrives at
                                   * the new place - never adopted, so the view can't snap back.
                                   * Only if the server never gets there (8 s) is it believed. */
#define VIEW_HOLD_MS 8000
#define VIEW_MATCH_PX 3           /* server rounding: a line this close is "at the new place" */

/* Retune / zoom: move the picture at once to where the server's next lines will
 * be, so the needle and the waterfall move together (no jump + later snap). */
static void wf_view_predict(double start, double span)
{
    if (disp_span <= 0 || fabs(span - disp_span) > 1e-9) { /* zoom change: start a fresh picture */
        wf_clear();
        disp_span = span;
        pix_start = start;
    } else {
        int dx = (int)lround((start - pix_start) / span * W);
        if (dx) wf_shift(dx);
        pix_start += dx * span / W;
    }
    disp_start = start;
    view_hold_until = SDL_GetTicks() + VIEW_HOLD_MS;
    if (!view_hold_until) view_hold_until = 1;
}

static void wf_consume(void)
{
    static float d[1024];
    for (;;) {
        int n;
        double start, span;
        pthread_mutex_lock(&wq.m);
        if (!wq.count) { pthread_mutex_unlock(&wq.m); break; }
        n = wq.n[wq.r];
        memcpy(d, wq.dbm[wq.r], (size_t)n * sizeof *d);
        start = wq.start[wq.r];
        span = wq.span[wq.r];
        wq.r = (wq.r + 1) % WFQ;
        wq.count--;
        pthread_mutex_unlock(&wq.m);

        /* pix_start: the frequency the stored waterfall pixels line up with. Old rows
         * are shifted by whole pixels only, so remember where they really are and
         * shift by the remainder next time (no slow drift after many re-centres).
         * After a retune the view has already been moved (wf_view_predict); lines
         * still on their way from the old position are drawn lx pixels across, in
         * the place they belong, instead of yanking the picture back and forth. */
        int lx = 0;
        int same_span = disp_span > 0 && fabs(span - disp_span) <= 1e-9;
        if (getenv("SDR_VIEW_DEBUG"))
            fprintf(stderr, "[view] t=%u line start %.3f span %.3f view %.3f/%.3f off %+.1f px hold %d\n", SDL_GetTicks(),
                    start, span, disp_start, disp_span, same_span ? (start - disp_start) / span * W : 0.0,
                    view_hold_until != 0);
        if (view_hold_until && SDL_TICKS_PASSED(SDL_GetTicks(), view_hold_until)) view_hold_until = 0;
        if (view_hold_until && !same_span) continue; /* old zoom still on its way: skip it */
        if (!same_span) {
            wf_clear();
            disp_span = span;
            pix_start = start;
            disp_start = start;
        } else {
            int on_view = fabs((start - disp_start) / span * W) <= VIEW_MATCH_PX;
            if (view_hold_until && on_view) view_hold_until = 0;
            if (view_hold_until) {
                lx = (int)lround((start - pix_start) / span * W);
                if (lx >= W || lx <= -W) continue; /* nothing of it is in view: skip, no black row */
            } else {
                if (fabs(start - pix_start) > 1e-9) {
                    int dx = (int)lround((start - pix_start) / span * W);
                    if (dx) wf_shift(dx);
                    pix_start += dx * span / W;
                }
                disp_start = start;
            }
        }
        disp_n = n;

        /* Bin b is centred on start + b*span/n (measured: a carrier sits exactly on
         * its bin). Pixel x is centred on start + x*span/W, so it shows the bins
         * whose centres fall inside the pixel - when zoomed in far (fewer bins than
         * pixels) each bin is drawn centred on its frequency, under the needle. */
        float col[W];
        int hist[64] = { 0 };
        for (int x = 0; x < W; x++) {
            int b0 = (int)ceil((x - 0.5) * n / W), b1 = (int)ceil((x + 0.5) * n / W);
            if (b0 < 0) b0 = 0;
            if (b1 <= b0) { b0 = (int)lround((double)x * n / W); b1 = b0 + 1; }
            if (b0 >= n) { b0 = n - 1; b1 = n; }
            float m = -200;
            for (int b = b0; b < b1 && b < n; b++)
                if (d[b] > m) m = d[b];
            col[x] = m;
            int hb = (int)((m + 160) / 2.5f);
            if (hb < 0) hb = 0;
            if (hb > 63) hb = 63;
            hist[hb]++;
        }
        int acc = 0, p20 = 0;
        for (int i = 0; i < 64; i++) {
            acc += hist[i];
            if (acc >= W / 5) { p20 = i; break; }
        }
        float nf = p20 * 2.5f - 160;
        floor_db = floor_db * 0.9f + nf * 0.1f;
        if (getenv("SDR_WF_DEBUG")) { /* dev aid: where is the strongest bin near the needle? */
            static Uint32 last_dbg;
            if (SDL_GetTicks() - last_dbg > 700) {
                last_dbg = SDL_GetTicks();
                double fk = st.freq / 1000.0, bw = span / n;
                int bc = (int)floor((fk - start) / bw), bm = -1;
                for (int b = bc - n / 16; b <= bc + n / 16; b++)
                    if (b >= 0 && b < n && (bm < 0 || d[b] > d[bm])) bm = b;
                int xm = -1, xn = (int)lround((fk - start) / span * W);
                for (int x = xn - 40; x <= xn + 40; x++)
                    if (x >= 0 && x < W && (xm < 0 || col[x] > col[xm])) xm = x;
                fprintf(stderr, "[wfdbg] zoom=%d/%d span=%.3fkHz n=%d bin=%.1fHz peak bin %d: edge %+.0f Hz centre %+.0f Hz | px needle %d peak %d (%+d)\n",
                        st.zoom, st.ozoom, span, n, bw * 1000, bm, (start + bm * bw - fk) * 1000,
                        (start + (bm + 0.5) * bw - fk) * 1000, xn, xm, xm - xn);
            }
        }

        float lo = floor_db - 5, hi = floor_db + 55;
        wf_top = (wf_top + WF_H - 1) % WF_H;
        uint32_t *row = wf_pix[wf_top];
        for (int x = 0; x < W; x++) {
            int j = x - lx; /* this line's own pixel at view pixel x */
            if (j < 0 || j >= W) { /* line doesn't reach here (still at the old place) */
                row[x] = 0;
                continue;
            }
            int i = (int)((col[j] - lo) / (hi - lo) * 255);
            if (i < 0) i = 0;
            if (i > 255) i = 255;
            row[x] = palette[i];
            spec[x] = spec_valid ? spec[x] * 0.55f + col[j] * 0.45f : col[j];
        }
        spec_valid = 1;
    }
}

/* ------------------------------------------------------------------ radio control */

static owrx *O;  /* OpenWebRX client (KiwiSDR client K is declared with the audio code) */
static int pend_profile = -1, req_profile = -1; /* OpenWebRX band switch: waiting / sent */
static Uint32 pend_time;

/* OpenWebRX anti-ban spacing. OpenWebRX+ adds (10 - seconds since the last
 * change) to a per-address score on every band change, and also scores repeated
 * connections; at 30 the address is banned for about 12 minutes. Keeping band
 * changes and same-receiver reconnects at least 10 s apart adds nothing. */
#define OWRX_GAP_MS 12000 /* 10 s is the server's window; 2 s extra margin (user chose 12 s) */
static Uint32 last_switch_ticks;  /* last band change sent (0 = none on this receiver) */
static char last_conn_host[200];
static int last_conn_port;
static Uint32 last_conn_ticks;    /* last connection to last_conn_host */
static int conn_pending;          /* a reconnect is waiting for the gap */
static Uint32 conn_due;
static int xy_combo;      /* a combination (X+Y, X+A) was used during this press */
static int start_combo;   /* Start + X was used: Start's own action must not follow */
static int xy_main[A_COUNT]; /* the press started on the main screen */
static int menu_open, menu_sel, help_open;
static int quit;
static Uint32 band_msg_time;
static char band_label[64];
static int owrx_gen_seen = -1;
static int owrx_first_cfg; /* next OpenWebRX band report is the one we get on connecting */

static void show_toast(const char *m);
static Uint32 toast_time; /* (defined with show_toast) */

static int is_owrx(void) { return st.server.net == NET_OWRX; }

static kiwi_state r_status(char *msg, size_t n) { return is_owrx() ? owrx_status(O, msg, n) : kiwi_status(K, msg, n); }
static float r_smeter(void) { return is_owrx() ? owrx_smeter_db(O) : kiwi_smeter_dbm(K); }

/* Tunable range in Hz: whole HF band on a KiwiSDR, the current band (profile) on OpenWebRX. */
static void r_range(double *lo, double *hi)
{
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        if (in.samp_rate > 0) {
            *lo = in.center_hz - in.samp_rate / 2;
            *hi = in.center_hz + in.samp_rate / 2;
            return;
        }
        *lo = 0;
        *hi = 6e9;
        return;
    }
    *lo = 10000;
    *hi = kiwi_max_khz(K) * 1000.0;
}

static int mode_ok(int m)
{
    if (is_owrx()) {
        if (!modes[m].owrx) return 0;
        if (m == M_SAM) {
            owrx_info in;
            owrx_get_info(O, &in);
            return in.has_sam;
        }
        return 1;
    }
    return modes[m].kiwi != NULL;
}

static double cur_span_khz(void) { return kiwi_max_khz(K) / (double)(1 << st.zoom); }

/* OpenWebRX squelches on the server: send the level that applies to the current
 * mode (off outside AM/LSB/USB/NFM) whenever it changes. */
static void sql_sync(void)
{
    static double sent = -150;
    double want = sql_active() ? sql_db[st.sql] : -150;
    if (want != sent) {
        sent = want;
        owrx_set_squelch(O, want);
    }
}

/* ATS (auto scan, src/ats.inc): while on, the waterfall view stays still as long
 * as the dial is inside it, so the scan covers exactly the view on screen */
static int ats_on;
static int ats_keep_view(double fk)
{
    return ats_on && disp_span > 0 && fk > disp_start + disp_span * 0.02 && fk < disp_start + disp_span * 0.98;
}
static void ats_toggle(void);
static void ats_seek(int dir);
static void ats_poll(void);
static void ats_draw_badge(int bx, int by);

static Uint32 wf_last_send;  /* last Kiwi waterfall move sent */
static int wf_send_pending;   /* a newer one is waiting (rate limit) */
#define VIEW_EDGE 0.08        /* needle kept at least this fraction of the view from its edges */

/* Where the view centre should go for dial fk (kHz); 0 = leave the view alone. */
static int view_follow(double fk, int force, double *vc)
{
    double span = is_owrx() ? 0 : cur_span_khz();
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        span = in.samp_rate / 1000.0 / (double)(1 << st.ozoom);
    }
    int have_view = disp_span > 0 && span > 0 && fabs(span - disp_span) < span * 1e-6;
    if (force || !have_view) { *vc = fk; return 1; }
    if (ats_keep_view(fk)) return 0; /* ATS scans what is on screen */
    double a = disp_start, b = disp_start + disp_span, m = disp_span * VIEW_EDGE, c = a + disp_span / 2;
    if (fk < a || fk > b) *vc = fk;               /* landed outside the view: show it in the middle */
    else if (fk < a + m) *vc = c - (a + m - fk);  /* near the left edge: slide just enough */
    else if (fk > b - m) *vc = c + (fk - (b - m));
    else return 0;                                /* inside: only the needle moves */
    if (fabs(*vc - c) < disp_span / W * 0.5) return 0; /* less than a pixel */
    return 1;
}

static void apply_tune(int force_wf)
{
    sql_sync();
    { /* new mode or a jump of more than 5 kHz: the noise filter relearns the noise */
        static int last_mode = -1;
        static long long last_freq;
        if (st.mode != last_mode || llabs(st.freq - last_freq) > 5000) { nr_reset(NR); nr_reset(NR2); }
        if (st.mode != last_mode || st.freq != last_freq) stereo_reset = 1; /* new station: detect STR again */
        last_mode = st.mode;
        last_freq = st.freq;
    }
    double lo_hz, hi_hz;
    r_range(&lo_hz, &hi_hz);
    if (st.freq < (long long)lo_hz) st.freq = (long long)ceil(lo_hz);
    if (st.freq > (long long)hi_hz) st.freq = (long long)hi_hz;
    if (!mode_ok(st.mode)) { st.mode = M_AM; st.bwi = 0; }
    int lo, hi;
    passband(st.mode, st.bwi, &lo, &hi);
    double fk = st.freq / 1000.0;

    /* The view stays still and the needle moves across it. Only when the dial
     * gets near an edge does the view slide, just far enough to keep the needle
     * VIEW_EDGE from the edge (holding Left/Right scrolls smoothly). A jump that
     * lands outside the view (L1/R1 to a far band) centres the view on it; one that
     * lands inside just moves the needle. The view is moved locally at once
     * (wf_view_predict), so needle and waterfall never get out of step. */
    double ps, pspan, vc;
    if (!view_follow(fk, force_wf, &vc)) {
        if (is_owrx()) owrx_tune(O, fk, modes[st.mode].owrx, lo, hi);
        else kiwi_tune(K, fk, modes[st.mode].kiwi, lo, hi);
        return;
    }
    if (is_owrx()) {
        owrx_tune(O, fk, modes[st.mode].owrx, lo, hi);
        st.wf_center_req = vc;
        owrx_set_view(O, st.ozoom, vc * 1000); /* client-side crop: no network traffic */
        if (owrx_view_predict(O, st.ozoom, vc * 1000, &ps, &pspan)) wf_view_predict(ps, pspan);
        return;
    }
    kiwi_tune(K, fk, modes[st.mode].kiwi, lo, hi);
    {
        st.wf_center_req = vc;
        if (kiwi_wf_predict(K, st.zoom, vc, &ps, &pspan)) wf_view_predict(ps, pspan);
        /* holding Left/Right retunes up to 30 times a second: the server gets at
         * most one waterfall move per 100 ms (the last one is sent by wf_send_poll) */
        if (force_wf || SDL_GetTicks() - wf_last_send >= 100) {
            kiwi_set_wf(K, st.zoom, vc);
            wf_last_send = SDL_GetTicks();
            wf_send_pending = 0;
        } else wf_send_pending = 1;
    }
}

static void wf_send_poll(void)
{
    if (!wf_send_pending || is_owrx() || SDL_GetTicks() - wf_last_send < 100) return;
    kiwi_set_wf(K, st.zoom, st.wf_center_req);
    wf_last_send = SDL_GetTicks();
    wf_send_pending = 0;
}

static void server_country_lookup(void);

/* ---- per-receiver memory (rx_memory.txt) ----
 * Each receiver remembers its own frequency, mode, filter and waterfall zoom;
 * connecting to it again puts you back where you were. One line per receiver,
 * most recent first:  key|freq|mode|filter|zoom|band
 * KiwiSDR: restored straight away. OpenWebRX: the band (profile) is shared by all
 * listeners and switching it is rate-limited, so the app never switches it by
 * itself - the saved frequency is used only if it lies inside the band the
 * receiver is on now; otherwise you get the band's default and a hint to use
 * L1/R1 to go back to your band. */
#define MEM_MAX 300
typedef struct { char key[300]; long long freq; int mode, bwi, zoom; char band[64]; } rx_mem;
static rx_mem mem[MEM_MAX];
static int mem_n, mem_loaded, mem_dirty;
static char mem_key[300]; /* receiver being tracked ("" = none) */
static int mem_live;      /* its frequency is the user's (not left over from the previous receiver) */
static int mem_owrx;      /* the tracked receiver is an OpenWebRX one */
static Uint32 mem_save_t;

static void mem_key_of(const server_def *s, char *k, size_t n)
{
    snprintf(k, n, "%s %s:%d%s", s->net == NET_OWRX ? "owrx" : "kiwi", s->host, s->port,
             s->net != NET_OWRX ? "" : s->path[0] ? s->path : "/");
    for (char *p = k; *p; p++) if (*p == '|' || *p == '\n') *p = '_';
}

static void mem_load(void)
{
    if (mem_loaded) return;
    mem_loaded = 1;
    FILE *f = fopen("rx_memory.txt", "r");
    if (!f) return;
    char line[512];
    while (mem_n < MEM_MAX && fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        line[strcspn(line, "\r\n")] = 0;
        char *fld[6] = { 0 };
        int nf = 0;
        for (char *sv, *t = strtok_r(line, "|", &sv); t && nf < 6; t = strtok_r(NULL, "|", &sv)) fld[nf++] = t;
        if (nf < 5) continue;
        rx_mem *m = &mem[mem_n];
        memset(m, 0, sizeof *m);
        snprintf(m->key, sizeof m->key, "%s", fld[0]);
        m->freq = atoll(fld[1]);
        m->mode = atoi(fld[2]);
        m->bwi = atoi(fld[3]);
        m->zoom = atoi(fld[4]);
        if (nf > 5) snprintf(m->band, sizeof m->band, "%s", fld[5]);
        if (m->freq > 0 && m->mode >= 0 && m->mode < M_COUNT) mem_n++;
    }
    fclose(f);
}

static void mem_write(void)
{
    if (!mem_dirty) return;
    FILE *f = fopen("rx_memory.txt", "w");
    if (!f) return;
    fprintf(f, "# Last frequency per receiver (written by the app): key|freq Hz|mode|filter|zoom|band\n");
    for (int i = 0; i < mem_n; i++)
        fprintf(f, "%s|%lld|%d|%d|%d|%s\n", mem[i].key, mem[i].freq, mem[i].mode, mem[i].bwi, mem[i].zoom, mem[i].band);
    fclose(f);
    mem_dirty = 0;
    mem_save_t = SDL_GetTicks();
}

static rx_mem *mem_find(const char *key)
{
    mem_load();
    for (int i = 0; i < mem_n; i++)
        if (!strcmp(mem[i].key, key)) return &mem[i];
    return NULL;
}

/* Stores the current tuning for the tracked receiver (moved to the top of the list). */
static void mem_track(void)
{
    if (!mem_key[0] || !mem_live) return;
    mem_load();
    char band[64] = "";
    if (mem_owrx) { /* (st.server may already be the next receiver; the tracked one decides) */
        int c = owrx_profile_current(O);
        if (c >= 0) owrx_profile_name(O, c, band, sizeof band);
        for (char *p = band; *p; p++) if (*p == '|') *p = '/';
    }
    int zoom = mem_owrx ? st.ozoom : st.zoom;
    rx_mem *m = mem_find(mem_key);
    if (m && m == &mem[0] && m->freq == st.freq && m->mode == st.mode && m->bwi == st.bwi && m->zoom == zoom &&
        !strcmp(m->band, band))
        return;
    rx_mem n;
    memset(&n, 0, sizeof n);
    snprintf(n.key, sizeof n.key, "%s", mem_key);
    n.freq = st.freq;
    n.mode = st.mode;
    n.bwi = st.bwi;
    n.zoom = zoom;
    snprintf(n.band, sizeof n.band, "%s", band);
    int at = m ? (int)(m - mem) : (mem_n < MEM_MAX ? mem_n++ : MEM_MAX - 1);
    memmove(&mem[1], &mem[0], sizeof mem[0] * (size_t)at);
    mem[0] = n;
    mem_dirty = 1;
}

/* Removing a favourite forgets its memory (the user's rule). If it is the
 * receiver playing now, nothing more is remembered for it until you connect
 * to it again. */
static void mem_forget(const server_def *s)
{
    char k[300];
    mem_key_of(s, k, sizeof k);
    rx_mem *m = mem_find(k);
    if (m) {
        int i = (int)(m - mem);
        memmove(&mem[i], &mem[i + 1], sizeof mem[0] * (size_t)(mem_n - i - 1));
        mem_n--;
        mem_dirty = 1;
        mem_write();
        fprintf(stderr, "[memory] %s forgotten (removed from favourites)\n", k);
    }
    if (!strcmp(k, mem_key)) mem_live = 0;
}

/* every frame: remember changes, write the file at most every 5 s */
static void mem_poll(void)
{
    mem_track();
    if (mem_dirty && SDL_GetTicks() - mem_save_t > 5000) mem_write();
}

static void connect_server_now(void)
{
    if (!st.server.host[0]) return;
    mem_track(); /* the receiver we are leaving keeps its frequency */
    mem_key_of(&st.server, mem_key, sizeof mem_key);
    mem_owrx = is_owrx();
    mem_live = 0;
    conn_pending = 0;
    server_country_lookup();
    if (!is_owrx()) { /* KiwiSDR: back to where you were on this receiver */
        rx_mem *m = mem_find(mem_key);
        if (m) {
            st.freq = m->freq;
            st.mode = m->mode;
            st.bwi = m->bwi;
            if (m->zoom >= 0 && m->zoom <= 14) st.zoom = m->zoom > KIWI_MAX_ZOOM ? KIWI_MAX_ZOOM : m->zoom;
            fprintf(stderr, "[memory] %s: back to %lld Hz mode %d\n", mem_key, st.freq, st.mode);
        }
        mem_live = 1;
    }
    if (is_owrx()) {
        if (strcmp(last_conn_host, st.server.host) || last_conn_port != st.server.port) last_switch_ticks = 0;
        snprintf(last_conn_host, sizeof last_conn_host, "%s", st.server.host);
        last_conn_port = st.server.port;
        last_conn_ticks = SDL_GetTicks();
    }
    kiwi_stop(K);
    owrx_stop(O);
    pthread_mutex_lock(&ab.m);
    ab.count = ab.r = ab.w = 0;
    pthread_mutex_unlock(&ab.m);
    disp_span = -1;
    wf_clear();
    st.wf_center_req = -1e12;
    pend_profile = req_profile = -1;
    sql_hang = 0;
    if (is_owrx()) {
        st.ozoom = 0;
        owrx_first_cfg = 1;
        owrx_set_view(O, 0, 0);
        owrx_start(O, st.server.host, st.server.port, st.server.path, st.server.tls);
    } else {
        if (st.mode == M_WFM) st.mode = M_AM;
        apply_tune(1);
        kiwi_start(K, st.server.host, st.server.port, st.ident);
    }
}

/* Auto reconnect (Settings): state of the current run of retries. */
static int rc_attempts;   /* retries made since the connection dropped */
static Uint32 rc_due;     /* next retry time (0 = none waiting) */
static int rc_gave_up;    /* all retries used: wait until the user connects again */
static int rc_auto;       /* connect_server() call made by the auto reconnect itself */
static Uint32 rc_ok_since;/* connected since (0 = not connected) */

/* Connects now, or after the anti-ban gap when reconnecting to the same OpenWebRX receiver. */
static void connect_server(void)
{
    if (!st.server.host[0]) return;
    if (!rc_auto) { rc_attempts = 0; rc_gave_up = 0; } /* a connection you asked for: fresh retries */
    rc_due = 0;
    stereo_reset = 1;
    Uint32 now = SDL_GetTicks();
    if (st.server.net == NET_OWRX && last_conn_ticks && !strcmp(last_conn_host, st.server.host) &&
        last_conn_port == st.server.port && now - last_conn_ticks < OWRX_GAP_MS) {
        conn_pending = 1;
        conn_due = last_conn_ticks + OWRX_GAP_MS;
        return;
    }
    connect_server_now();
}

static void connect_pending_poll(void)
{
    if (conn_pending && (Sint32)(SDL_GetTicks() - conn_due) >= 0) connect_server_now();
}

/* Errors where trying again can't help (or would make things worse). */
static int rc_hopeless(const char *msg)
{
    return strstr(msg, "Banned") || strstr(msg, "badp") || strstr(msg, "password") || strstr(msg, "Redirected");
}

/* Waits before retry n (1, 2, ...): 3, 5, 10, 20, then every 30 s. (An OpenWebRX
 * receiver also keeps its own 12 s gap between connections, see connect_server.) */
static Uint32 rc_delay(int n)
{
    static const Uint32 d[] = { 3000, 5000, 10000, 20000 };
    return n >= 1 && n <= 4 ? d[n - 1] : 30000;
}

/* Settings > Auto reconnect: when the connection drops, connects again by
 * itself up to the chosen number of times (or always). The count starts again
 * once a connection has stayed up for 20 s, or when you connect yourself. */
static void auto_reconnect_poll(void)
{
    Uint32 now = SDL_GetTicks();
    char msg[160];
    kiwi_state s = r_status(msg, sizeof msg);
    if (s == KIWI_CONNECTED) {
        if (!rc_ok_since) rc_ok_since = now;
        if (now - rc_ok_since > 20000) rc_attempts = 0;
        rc_gave_up = 0;
        rc_due = 0;
        return;
    }
    rc_ok_since = 0;
    if (!st.autorc || !st.server.host[0] || conn_pending || bt_test_until) { rc_due = 0; return; }
    if (s != KIWI_ERROR) { if (s == KIWI_IDLE) rc_due = 0; return; }
    if (rc_gave_up || rc_hopeless(msg)) { rc_due = 0; return; }
    if (!rc_due) {
        if (st.rc_tries != RC_ALWAYS && rc_attempts >= st.rc_tries) {
            rc_gave_up = 1;
            char t[96];
            snprintf(t, sizeof t, "Auto reconnect gave up after %d %s", rc_attempts, rc_attempts == 1 ? "try" : "tries");
            show_toast(t);
            fprintf(stderr, "[reconnect] gave up after %d tries (%s)\n", rc_attempts, msg);
            return;
        }
        rc_due = now + rc_delay(rc_attempts + 1);
        if (!rc_due) rc_due = 1;
        fprintf(stderr, "[reconnect] connection lost (%s) - retry %d in %u s\n", msg, rc_attempts + 1,
                (unsigned)(rc_delay(rc_attempts + 1) / 1000));
        return;
    }
    if ((Sint32)(now - rc_due) < 0) return;
    rc_attempts++;
    char t[96];
    if (st.rc_tries == RC_ALWAYS) snprintf(t, sizeof t, "Reconnecting (try %d)", rc_attempts);
    else snprintf(t, sizeof t, "Reconnecting (try %d of %d)", rc_attempts, st.rc_tries);
    show_toast(t);
    fprintf(stderr, "[reconnect] %s\n", t);
    rc_auto = 1;
    connect_server();
    rc_auto = 0;
}

static int mode_from_name(const char *m)
{
    for (int i = 0; i < M_COUNT; i++)
        if (modes[i].owrx && !strcmp(modes[i].owrx, m)) return i;
    return M_AM;
}

/* OpenWebRX: when the receiver reports a new band (on connect or after a band
 * switch), jump to the frequency and mode it suggests. */
static void owrx_poll(void)
{
    if (!is_owrx()) return;
    owrx_info in;
    owrx_get_info(O, &in);
    { /* dev aid: SDR_OWRX_PROFILE=<part of a band name> selects that band once after connecting */
        static int done;
        const char *want = getenv("SDR_OWRX_PROFILE");
        int np = owrx_profile_count(O);
        if (want && !done && np > 0 && in.center_hz > 0) {
            done = 1;
            for (int i = 0; i < np; i++) {
                char nm[64];
                owrx_profile_name(O, i, nm, sizeof nm);
                if (strstr(nm, want)) {
                    fprintf(stderr, "[dev] selecting band %d: %s\n", i, nm);
                    owrx_select_profile(O, i);
                    break;
                }
            }
        }
    }
    if (in.gen == owrx_gen_seen || in.center_hz <= 0) return;
    owrx_gen_seen = in.gen;
    /* Who moved the receiver? On connect it's just the current band; after our own
     * L1/R1 it's ours; otherwise another listener (or the receiver's schedule)
     * switched the shared radio. */
    int first = owrx_first_cfg, ours = req_profile >= 0;
    owrx_first_cfg = 0;
    req_profile = -1;
    double lo = in.center_hz - in.samp_rate / 2, hi = in.center_hz + in.samp_rate / 2;
    int still_inside = st.freq >= lo && st.freq <= hi;
    int restored = 0;
    if (first) { /* per-receiver memory: only if it fits the band the receiver is on now */
        rx_mem *m = mem_find(mem_key);
        if (m && m->freq >= lo && m->freq <= hi && mode_ok(m->mode)) {
            st.freq = m->freq;
            st.mode = m->mode;
            st.bwi = m->bwi;
            int mz = owrx_max_zoom(O);
            st.ozoom = m->zoom < 0 ? 0 : m->zoom > mz ? mz : m->zoom;
            restored = 1;
            fprintf(stderr, "[memory] %s: back to %lld Hz mode %d\n", mem_key, st.freq, st.mode);
        } else if (m) {
            char t[120], fq[24];
            if (m->freq < 1800000) snprintf(fq, sizeof fq, "%g kHz", m->freq / 1e3); /* LW/MW in kHz, as on the dial */
            else snprintf(fq, sizeof fq, "%.3f MHz", m->freq / 1e6);
            if (m->band[0]) snprintf(t, sizeof t, "Your last frequency %s is on band %.30s - L1/R1 to switch", fq, m->band);
            else snprintf(t, sizeof t, "Your last frequency %s is on another band - L1/R1 to switch", fq);
            show_toast(t);
            fprintf(stderr, "[memory] %s: saved %lld Hz not in the current band (%.0f..%.0f)\n", mem_key, m->freq, lo, hi);
        }
        mem_live = 1;
    }
    if (!restored && (first || ours || !still_inside)) st.freq = (long long)in.start_hz; /* else keep your frequency */
    if (!first && !ours) {
        char nm[64] = "", m[96];
        int c = owrx_profile_current(O);
        if (c >= 0) owrx_profile_name(O, c, nm, sizeof nm);
        snprintf(m, sizeof m, "Another listener switched the band%s%.40s", nm[0] ? " to " : "", nm);
        show_toast(m);
        fprintf(stderr, "owrx: band changed by someone else (%s)\n", nm);
    }
    if (!restored && (st.automode || !mode_ok(st.mode))) {
        st.mode = mode_from_name(in.start_mod);
        st.bwi = 0;
        /* the tuning step is never changed by a band switch (user preference) */
    }
    int cur = owrx_profile_current(O);
    if (cur >= 0) owrx_profile_name(O, cur, band_label, sizeof band_label);
    else snprintf(band_label, sizeof band_label, "%.1f MHZ", in.center_hz / 1e6);
    band_msg_time = SDL_GetTicks();
    apply_tune(1);
}

/* dir: +1 = zoom in (R2), -1 = zoom out (L2) */
static void zoom_step(int dir)
{
    int *z = is_owrx() ? &st.ozoom : &st.zoom;
    int maxz = is_owrx() ? owrx_max_zoom(O) : KIWI_MAX_ZOOM;
    if (*z > maxz) *z = maxz;
    int nz = *z + dir;
    if (nz < 0 || nz > maxz) {
        show_toast(nz < 0 ? "Zoomed out fully" : "Maximum zoom");
        return;
    }
    *z = nz;
    apply_tune(1); /* zooming re-centres the view on the needle (user's choice) */
    if (getenv("SDR_VIEW_DEBUG"))
        fprintf(stderr, "[view] zoom %d: dial %.3f -> view %.3f/%.3f\n", nz, st.freq / 1000.0, disp_start, disp_span);
    double span_khz = is_owrx() ? 0 : cur_span_khz();
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        span_khz = in.samp_rate / 1000.0 / (double)(1 << nz);
    }
    char m[64];
    if (span_khz >= 1000) snprintf(m, sizeof m, "Zoom %d/%d  -  %.1f MHz wide", nz, maxz, span_khz / 1000);
    else snprintf(m, sizeof m, "Zoom %d/%d  -  %.0f kHz wide", nz, maxz, span_khz);
    show_toast(m);
}

/* OpenWebRX band switching. Each L1/R1 press shows the next band name at once;
 * the switch is sent when the buttons have been idle for 0.7 s, so flipping
 * through several bands sends one request (servers ban rapid switching). */
static void owrx_band_step(int dir)
{
    int n = owrx_profile_count(O);
    if (n <= 1) { show_toast("This receiver has only one band"); return; }
    int cur = owrx_profile_current(O);
    int base = pend_profile >= 0 ? pend_profile : req_profile >= 0 ? req_profile : (cur < 0 ? 0 : cur);
    int next = (base + dir + n) % n;
    owrx_profile_name(O, next, band_label, sizeof band_label);
    band_msg_time = SDL_GetTicks();
    pend_profile = next == cur && req_profile < 0 ? -1 : next;
    pend_time = SDL_GetTicks();
    if (getenv("KIWI_DEBUG"))
        fprintf(stderr, "[band] t=%u n=%d cur=%d req=%d -> pend=%d\n", (unsigned)pend_time, n, cur, req_profile, pend_profile);
}

/* ms until the pending band change may be sent (0 = now) */
static Uint32 band_wait_ms(void)
{
    Uint32 now = SDL_GetTicks();
    if (!last_switch_ticks || now - last_switch_ticks >= OWRX_GAP_MS) return 0;
    return OWRX_GAP_MS - (now - last_switch_ticks);
}

static void owrx_band_pending(void)
{
    if (pend_profile < 0 || !is_owrx() || SDL_GetTicks() - pend_time < 700) return;
    if (band_wait_ms()) { band_msg_time = SDL_GetTicks(); return; } /* keep the name + countdown shown */
    owrx_select_profile(O, pend_profile);
    if (getenv("KIWI_DEBUG")) fprintf(stderr, "[band] t=%u SEND %d\n", (unsigned)SDL_GetTicks(), pend_profile);
    last_switch_ticks = SDL_GetTicks();
    req_profile = pend_profile;
    pend_profile = -1;
}

static void squelch_set(int level)
{
    if (level < 0) level = 0;
    if (level > NSQL - 1) level = NSQL - 1;
    st.sql = level;
    sql_sync();
    sql_hang = 0;
    char m[64];
    if (!st.sql) snprintf(m, sizeof m, "SQL 0 - squelch off");
    else if (!sql_mode_ok(st.mode)) snprintf(m, sizeof m, "SQL %d - works in AM/SSB/NFM only", st.sql);
    else snprintf(m, sizeof m, "SQL %d - opens above %d dBm", st.sql, sql_db[st.sql]);
    show_toast(m);
}

/* Start + X: FM stereo / mono (WFM on OpenWebRX+ receivers with the BCFM decoder). */
static void stereo_toggle(void)
{
    owrx_info in;
    if (is_owrx()) owrx_get_info(O, &in);
    if (!is_owrx() || st.mode != M_WFM) {
        show_toast("Stereo is for FM broadcast (WFM) on OpenWebRX receivers");
        return;
    }
    if (!in.has_bcfm) {
        show_toast("This receiver sends mono only (stereo needs OpenWebRX+ with BCFM)");
        return;
    }
    st.stereo = !st.stereo;
    if (st.stereo) show_toast(stereo_seen ? "STEREO" : "STEREO - plays in stereo when STR lights up");
    else show_toast("MONO");
}

static void noise_filter_set(int level)
{
    if (level < 0) level = 0;
    if (level > NR_LEVELS - 1) level = NR_LEVELS - 1;
    st.nr = level;
    char m[64];
    if (!level) snprintf(m, sizeof m, "NR 0 - noise filter off");
    else snprintf(m, sizeof m, "NR %d - noise filter %s", level, nr_level_name(level));
    show_toast(m);
}

/* ---- speech to text (captions) ---- */
static void menu_open_page(int page);
static int stt_cur_lang(void) { return stt_lang_find(st.stt_lang); }
static void stt_open_page(void);

/* Language in use, or the first downloaded one if the saved one is gone. */
static int stt_pick_lang(void)
{
    int li = stt_cur_lang();
    if (li >= 0 && stt_installed(li)) return li;
    for (int i = 0; i < stt_lang_count(); i++)
        if (stt_installed(i)) {
            snprintf(st.stt_lang, sizeof st.stt_lang, "%s", stt_lang_at(i)->model);
            return i;
        }
    return -1;
}

/* X: captions on / off. */
static void stt_toggle(void)
{
    if (st.stt) {
        st.stt = 0;
        stt_set_active(0, stt_cur_lang());
        show_toast("Captions off");
        return;
    }
    if (!stt_engine_present()) {
        show_toast("Speech engine missing - copy the stt folder to the card");
        return;
    }
    int li = stt_pick_lang();
    if (li < 0) {
        show_toast("Download a language first (A on it)");
        stt_open_page();
        return;
    }
    stt_clear();
    st.stt = 1;
    stt_set_active(1, li);
    char m[96];
    snprintf(m, sizeof m, "Captions ON - %s  (SELECT + X: big text)", stt_lang_at(li)->name);
    show_toast(m);
}

/* Select + X: big / normal captions. */
static void stt_size_toggle(void)
{
    if (!st.stt) { /* big text only means something while captions show */
        show_toast("Turn captions on first (X)");
        return;
    }
    st.stt_large = !st.stt_large;
    show_toast(st.stt_large ? "Big captions" : "Normal captions");
}

/* Sleep timer (Select + Y): Off -> 30 -> 60 -> 120 min -> Off. The
 * radio exits when it runs out. Off at every start (not saved). */
static int sleep_min;        /* preset chosen (0 = off) */
static Uint32 sleep_end;     /* exit time (SDL ticks) */
static int sleep_warned;     /* "1 minute left" toast shown */

static int sleep_left_ms(void)
{
    if (!sleep_min) return 0;
    Sint32 l = (Sint32)(sleep_end - SDL_GetTicks());
    return l > 0 ? l : 0;
}

static void sleep_timer_cycle(void)
{
    static const int pre[] = { 0, 30, 60, 120 };
    enum { NPRE = sizeof pre / sizeof pre[0] };
    int i = 0;
    while (i < NPRE && pre[i] != sleep_min) i++;
    sleep_min = pre[(i + 1) % NPRE];
    sleep_end = SDL_GetTicks() + (Uint32)sleep_min * 60000u;
    sleep_warned = 0;
    char t[64];
    if (sleep_min) snprintf(t, sizeof t, "Sleep timer: radio exits in %d min", sleep_min);
    else snprintf(t, sizeof t, "Sleep timer OFF");
    show_toast(t);
    fprintf(stderr, "[timer] %s\n", t);
}

static void sleep_timer_poll(void)
{
    if (!sleep_min) return;
    int left = sleep_left_ms();
    if (!sleep_warned && left <= 60000 && sleep_min > 1) {
        sleep_warned = 1;
        show_toast("Radio exits in 1 minute - SELECT + Y to change");
    }
    if (left <= 0) {
        fprintf(stderr, "[timer] sleep timer finished - exiting\n");
        quit = 1;
    }
}

static void automode_toggle(void)
{
    st.automode = !st.automode;
    show_toast(st.automode ? "Auto mode ON - each band sets its mode" : "Auto mode OFF - mode stays on band change");
}

/* Morse decoder: keeps the current frequency and switches to CW with the 500 Hz
 * filter, so only one signal gets through; switching off restores the previous
 * mode and filter. The decoder follows whichever tone is strongest, so it also
 * works if you change to USB/LSB while it runs. */
static struct { int mode, bwi; } cw_prev;
static void sstv_toggle(void);

static void cwdec_toggle(void)
{
    if (!st.cwdec) {
        if (st.sstv) sstv_toggle(); /* one decoder at a time */
        cw_prev.mode = st.mode;
        cw_prev.bwi = st.bwi;
        morse_reset(MD);
        st.mode = M_CW;
        st.bwi = 0; /* 500 Hz */
        apply_tune(0);
        st.cwdec = 1;
        show_toast("Morse decoder ON - START for its settings");
    } else {
        st.cwdec = 0;
        st.mode = cw_prev.mode;
        st.bwi = cw_prev.bwi;
        apply_tune(0);
        show_toast("Morse decoder off");
    }
}

/* SSTV picture mode: keeps the current frequency (tune to the SSTV signal
 * yourself, e.g. 14.230 MHz USB) and switches to USB with the 2.8 kHz filter,
 * which passes the whole 1100-2300 Hz SSTV band; switching off restores the
 * previous mode and filter. Pictures replace the spectrum and waterfall and are
 * saved to pictures/ when complete. */
static struct { int mode, bwi; } sstv_prev;

static void sstv_toggle(void)
{
    if (!st.sstv) {
        if (st.cwdec) cwdec_toggle(); /* one decoder at a time */
        sstv_prev.mode = st.mode;
        sstv_prev.bwi = st.bwi;
        sstv_reset(SV);
        st.mode = M_USB;
        st.bwi = 1; /* 2800 Hz */
        apply_tune(0);
        st.sstv = 1;
        show_toast("SSTV ON (USB 2.8K) - START for its settings");
    } else {
        st.sstv = 0;
        st.mode = sstv_prev.mode;
        st.bwi = sstv_prev.bwi;
        apply_tune(0);
        show_toast("SSTV picture mode off");
    }
}

/* Local date/time for file names: internet clock if known, else the device clock. */
static void local_stamp(char *out, size_t n)
{
    struct tm tm;
    if (!app_local_tm(&tm)) {
        time_t t = time(NULL);
        localtime_r(&t, &tm);
    }
    snprintf(out, n, "%04d%02d%02d_%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec);
}

static uint32_t sstv_img[SSTV_MAX_W * SSTV_MAX_H];

/* Saves the picture as pictures/sstv_<date>_<mode>.bmp. A picture still coming
 * in (Save picture now) is saved as far as it has been received. */
static void sstv_save(void)
{
    int w, h;
    sstv_copy_image(SV, sstv_img, &w, &h);
    sstv_status ss;
    sstv_get_status(SV, &ss);
    if (ss.lines > 0 && ss.line < ss.lines) h = ss.line * h / ss.lines; /* received part only */
    if (w <= 0 || h <= 0) { show_toast("No picture to save yet"); return; }
    char stamp[32], mode[16], path[96];
    local_stamp(stamp, sizeof stamp);
    snprintf(mode, sizeof mode, "%s", ss.mode[0] ? ss.mode : "SSTV");
    for (char *p = mode; *p; p++)
        if (*p == ' ') *p = '_';
    mkdir("pictures", 0755);
    snprintf(path, sizeof path, "pictures/sstv_%s_%s.bmp", stamp, mode);
    SDL_Surface *s = SDL_CreateRGBSurfaceFrom(sstv_img, w, h, 32, SSTV_MAX_W * 4, 0xFF0000, 0xFF00, 0xFF, 0);
    int ok = s && SDL_SaveBMP(s, path) == 0;
    if (s) SDL_FreeSurface(s);
    char m[96];
    snprintf(m, sizeof m, ok ? "Picture saved: %.60s" : "Could not save %.60s", path);
    show_toast(m);
    fprintf(stderr, "sstv: %s %s (%dx%d)\n", ok ? "saved" : "FAILED to save", path, w, h);
}

/* ---- Morse decoder settings ---- */

static void cw_apply(void)
{
    morse_set_sensitivity(MD, st.cw_sens);
    morse_set_wpm(MD, st.cw_wpm);
    morse_set_auto_spacing(MD, st.cw_spacing);
}

/* Tunes so the followed CW signal lands on the 500 Hz pitch (the middle of the
 * CW filter). quiet: no message when there is nothing to do (auto-centre). */
static void cw_centre_now(int quiet)
{
    morse_status ms;
    morse_get_status(MD, &ms);
    if (!st.cwdec) { if (!quiet) show_toast("Turn the Morse decoder on first (A + B)"); return; }
    if (st.mode != M_CW) { if (!quiet) show_toast("Centring works in CW mode"); return; }
    if (!ms.locked) { if (!quiet) show_toast("No CW signal to centre on"); return; }
    int off = (int)lroundf((ms.pitch_hz - 500) / 10) * 10;
    if (abs(off) < 20) { if (!quiet) show_toast("Signal already centred"); return; }
    st.freq += off;
    apply_tune(0);
    char m[48];
    snprintf(m, sizeof m, "Centred on signal: %+d Hz", off);
    show_toast(m);
}

static Uint32 user_tune_time; /* last Left / Right tuning press */

/* Auto-centre: keeps a steady signal in the middle of the CW filter. Waits until
 * it has been off-centre for 1.5 s, at most one move per 3 s, and leaves the
 * dial alone for 3 s after you tune by hand. */
static void cw_afc_poll(void)
{
    static Uint32 off_since, last_move;
    Uint32 now = SDL_GetTicks();
    morse_status ms;
    if (!st.cwdec || !st.cw_afc || st.mode != M_CW || pressed[A_LEFT] || pressed[A_RIGHT] ||
        now - user_tune_time < 3000) {
        off_since = 0;
        return;
    }
    morse_get_status(MD, &ms);
    if (!ms.locked || ms.snr_db < 12 || fabsf(ms.pitch_hz - 500) < 60) { off_since = 0; return; }
    if (!off_since) off_since = now;
    if (now - off_since >= 1500 && now - last_move >= 3000) {
        cw_centre_now(1);
        last_move = now;
        off_since = 0;
    }
}

/* ---- menu ----
 * Pages: main menu, Favourites, Morse decoder, the two receiver lists and the
 * controls help. The page you were on is remembered: Menu / Start on the radio
 * screen reopens it with the same line highlighted, B goes back one level
 * (page -> main menu -> radio), Menu / Start on any page closes the menu. */

enum {
    MI_RESUME, MI_BROWSE_KIWI, MI_BROWSE_OWRX, MI_FAVS, MI_CW, MI_FAV, MI_NOFAV, MI_RECONNECT, MI_HELP, MI_EXIT,
    /* (menu / settings items stay before MI_CW_DEC: the ranges below are checked with >=) */
    MI_SETTINGS, MI_CLOCK, MI_TIMESYNC, MI_TOASTS, MI_AUTORC, MI_RC_TRIES, MI_WIFI, MI_BT,
    MI_WIFI_POWER, MI_WIFI_SCAN, MI_WIFI_NET, MI_WIFI_NONE,
    MI_BT_POWER, MI_BT_SOUND, MI_BT_SCAN, MI_BT_DEV, MI_BT_NONE, MI_BT_UNINSTALL,
    MI_BT_TEST,
    MI_AP_BATT, MI_AP_EARS, MI_AP_MODE, MI_AP_CA, MI_AP_DISCONNECT,
    MI_STT, MI_STT_ON, MI_STT_SIZE, MI_STT_LANG,
    MI_CW_DEC, MI_CW_CENTRE, MI_CW_AFC, MI_CW_SENS, MI_CW_WPM, MI_CW_SPACING, MI_CW_FILTER, MI_CW_TEXT, MI_CW_CLEAR,
    MI_SS_OFF, MI_SS_SAVE, MI_SS_AUTOSAVE, MI_SS_GALLERY, MI_SS_SIZE, MI_SS_MODE, MI_SS_START, MI_SS_CLEAR,
};
typedef struct { int kind, arg; } menu_item;

/* PG_CW and PG_SSTV are the decoders' own settings pages (Start on the decoder
 * screen); they are not part of the menu and never reopened by Menu. */
enum { PG_MAIN, PG_FAVS, PG_CW, PG_SSTV, PG_BROWSE, PG_HELP, PG_SETTINGS, PG_WIFI, PG_BT, PG_AIRPODS, PG_STT, PG_COUNT };
static char ap_page_mac[18]; /* the AirPods the AirPods page is about */
static int menu_page;          /* the menu page showing while the menu is open (not BROWSE / HELP) */
static int last_page = PG_MAIN; /* page to reopen */
static int page_sel[PG_COUNT]; /* highlighted line per menu page */
static nc_state ns;            /* Wi-Fi / Bluetooth state (refreshed every frame from netctl) */

static int app_utc(double *utc)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    double dev = tv.tv_sec + tv.tv_usec / 1e6;
    if (ns.ntp_ok) { *utc = dev + ns.ntp_offset; return 3; }
    if (clk.ok) { *utc = clk.utc0 + (SDL_GetTicks() - clk.t0) / 1000.0; return 2; }
    if (dev > 1735689600) { *utc = dev; return 1; } /* after 2025-01-01: the device clock was set */
    return 0;
}
static int gallery_open;       /* SSTV saved-pictures viewer */

static void fav_countries_fill(void);

static int build_menu(menu_item *it)
{
    int n = 0;
    if (menu_page == PG_FAVS) {
        fav_countries_fill();
        for (int i = 0; i < st.nlist; i++) it[n++] = (menu_item){ MI_FAV, i };
        if (!n) it[n++] = (menu_item){ MI_NOFAV, 0 };
        return n;
    }
    if (menu_page == PG_CW) {
        static const int k[] = { MI_CW_DEC, MI_CW_CENTRE, MI_CW_AFC, MI_CW_SENS, MI_CW_WPM,
                                 MI_CW_SPACING, MI_CW_FILTER, MI_CW_TEXT, MI_CW_CLEAR };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) it[n++] = (menu_item){ k[i], 0 };
        return n;
    }
    if (menu_page == PG_SSTV) {
        static const int k[] = { MI_SS_OFF, MI_SS_SAVE, MI_SS_AUTOSAVE, MI_SS_GALLERY, MI_SS_SIZE,
                                 MI_SS_MODE, MI_SS_START, MI_SS_CLEAR };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) it[n++] = (menu_item){ k[i], 0 };
        return n;
    }
    if (menu_page == PG_SETTINGS) {
        static const int k[] = { MI_CLOCK, MI_TIMESYNC, MI_TOASTS, MI_AUTORC, MI_RC_TRIES, MI_WIFI, MI_BT, MI_STT };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++)
            if ((k[i] != MI_BT || BT_ENABLED) && (k[i] != MI_RC_TRIES || st.autorc)) it[n++] = (menu_item){ k[i], 0 };
        return n;
    }
    if (menu_page == PG_STT) {
        it[n++] = (menu_item){ MI_STT_ON, 0 };
        it[n++] = (menu_item){ MI_STT_SIZE, 0 };
        for (int i = 0; i < stt_lang_count() && n < 64; i++) it[n++] = (menu_item){ MI_STT_LANG, i };
        return n;
    }
    if (menu_page == PG_WIFI) {
        it[n++] = (menu_item){ MI_WIFI_POWER, 0 };
        if (ns.has_wifi && ns.wifi_on == 1) {
            it[n++] = (menu_item){ MI_WIFI_SCAN, 0 };
            for (int i = 0; i < ns.nwifi; i++) it[n++] = (menu_item){ MI_WIFI_NET, i };
            if (!ns.nwifi) it[n++] = (menu_item){ MI_WIFI_NONE, 0 };
        }
        return n;
    }
    if (menu_page == PG_BT) {
        it[n++] = (menu_item){ MI_BT_POWER, 0 };
        if (ns.has_bt && ns.bt_on == 1) {
            it[n++] = (menu_item){ MI_BT_SOUND, 0 };
            if (audio_route[0]) it[n++] = (menu_item){ MI_BT_TEST, 0 };
            it[n++] = (menu_item){ MI_BT_SCAN, 0 };
            for (int i = 0; i < ns.nbt; i++) it[n++] = (menu_item){ MI_BT_DEV, i };
            if (!ns.nbt) it[n++] = (menu_item){ MI_BT_NONE, 0 };
        }
        /* no "Remove Bluetooth audio support" item: the user keeps the permission file */
        return n;
    }
    if (menu_page == PG_AIRPODS) {
        static const int k[] = { MI_AP_BATT, MI_AP_EARS, MI_AP_MODE, MI_AP_CA, MI_AP_DISCONNECT };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) it[n++] = (menu_item){ k[i], 0 };
        return n;
    }
    it[n++] = (menu_item){ MI_RESUME, 0 };
    it[n++] = (menu_item){ MI_BROWSE_KIWI, 0 };
    it[n++] = (menu_item){ MI_BROWSE_OWRX, 0 };
    it[n++] = (menu_item){ MI_FAVS, 0 };
    it[n++] = (menu_item){ MI_RECONNECT, 0 };
    it[n++] = (menu_item){ MI_SETTINGS, 0 };
    it[n++] = (menu_item){ MI_HELP, 0 };
    it[n++] = (menu_item){ MI_EXIT, 0 };
    return n;
}

/* line of an item on a menu page */
static int menu_pos_on(int page, int kind)
{
    int save = menu_page;
    menu_page = page;
    menu_item it[64];
    int n = build_menu(it), pos = 0;
    menu_page = save;
    for (int i = 0; i < n; i++)
        if (it[i].kind == kind) pos = i;
    return pos;
}

static int menu_pos(int kind) { return menu_pos_on(PG_MAIN, kind); }

/* CW filter widths in order (the mode table lists them default-first) */
static int cw_filter_rank(int bwi) { return bwi == 1 ? 0 : bwi == 0 ? 1 : 2; } /* 250, 500, 1000 */
static const int cw_rank_bwi[3] = { 1, 0, 2 };

static int menu_count(void)
{
    menu_item it[64];
    return build_menu(it);
}

static void menu_label(const menu_item *m, char *out, size_t n)
{
    switch (m->kind) {
    case MI_RESUME: snprintf(out, n, "Resume"); break;
    case MI_BROWSE_KIWI: snprintf(out, n, "Browse KiwiSDRs (HF 0-30 MHz)"); break;
    case MI_BROWSE_OWRX: snprintf(out, n, "Browse OpenWebRX (HF+VHF+UHF)"); break;
    case MI_FAVS: snprintf(out, n, "Favourites (%d)  >", st.nlist); break;
    case MI_CW: snprintf(out, n, "Morse decoder  >\t%s", st.cwdec ? "ON" : "OFF"); break;
    case MI_CW_DEC: snprintf(out, n, "Turn decoder off"); break;
    case MI_CW_CENTRE: snprintf(out, n, "Centre on signal now"); break;
    case MI_CW_AFC: snprintf(out, n, "Auto-centre\t< %s >", st.cw_afc ? "ON" : "OFF"); break;
    case MI_CW_SENS: {
        static const char *s[] = { "LOW", "NORMAL", "HIGH" };
        snprintf(out, n, "Sensitivity\t< %s >", s[st.cw_sens]);
        break;
    }
    case MI_CW_WPM:
        if (st.cw_wpm) snprintf(out, n, "Speed\t< %d WPM >", st.cw_wpm);
        else snprintf(out, n, "Speed\t< AUTO >");
        break;
    case MI_CW_SPACING: snprintf(out, n, "Word spacing\t< %s >", st.cw_spacing ? "AUTO" : "STANDARD"); break;
    case MI_CW_FILTER:
        if (st.mode == M_CW) snprintf(out, n, "Filter\t< %d HZ >", modes[M_CW].bw[st.bwi]);
        else snprintf(out, n, "Filter\tCW MODE ONLY");
        break;
    case MI_CW_TEXT: snprintf(out, n, "Text size\t< %s >", st.cw_large ? "LARGE" : "NORMAL"); break;
    case MI_CW_CLEAR: snprintf(out, n, "Clear decoded text"); break;
    case MI_SS_OFF: snprintf(out, n, "Turn SSTV off"); break;
    case MI_SS_SAVE: snprintf(out, n, "Save picture now"); break;
    case MI_SS_AUTOSAVE: snprintf(out, n, "Auto-save\t< %s >", st.sstv_autosave ? "ON" : "OFF"); break;
    case MI_SS_GALLERY: snprintf(out, n, "Saved pictures  >"); break;
    case MI_SS_SIZE: snprintf(out, n, "Picture size\t< %s >", st.sstv_full ? "FULL SCREEN" : "FIT"); break;
    case MI_SS_MODE:
        snprintf(out, n, "Mode\t< %s >", st.sstv_mode < 0 ? "AUTO" : sstv_mode_name(st.sstv_mode));
        break;
    case MI_SS_START: snprintf(out, n, "Start receiving now"); break;
    case MI_SS_CLEAR: snprintf(out, n, "Clear and wait for next picture"); break;
    case MI_FAV: { /* "[KIWI] name\tCOUNTRY": country right-aligned, name shortened to fit */
        const server_def *s = &st.list[m->arg];
        char cn[25];
        snprintf(cn, sizeof cn, "%s", s->country);
        cn[16] = 0; /* very long country names are cut, so the name keeps >= 16 letters */
        int room = 41 - 7 - (cn[0] ? (int)strlen(cn) + 2 : 0); /* 7 = "[KIWI] " */
        snprintf(out, n, "%s %.*s%s%s", s->net == NET_OWRX ? "[OWRX]" : "[KIWI]", room, s->name,
                 cn[0] ? "\t" : "", cn);
        break;
    }
    case MI_NOFAV: snprintf(out, n, "No favourites yet"); break;
    case MI_RECONNECT: snprintf(out, n, "Reconnect"); break;
    case MI_SETTINGS: snprintf(out, n, "Settings  >"); break;
    case MI_CLOCK: snprintf(out, n, "Clock format\t< %s >", st.clock24 ? "24-HOUR" : "12-HOUR"); break;
    case MI_TIMESYNC: snprintf(out, n, "Set device clock from internet\t< %s >", st.timesync ? "ON" : "OFF"); break;
    case MI_TOASTS: snprintf(out, n, "Pop-up messages\t< %s >", st.toasts ? "ON" : "OFF"); break;
    case MI_AUTORC: snprintf(out, n, "Auto reconnect\t< %s >", st.autorc ? "ON" : "OFF"); break;
    case MI_RC_TRIES:
        if (st.rc_tries == RC_ALWAYS) snprintf(out, n, "    Retries\t< ALWAYS >");
        else snprintf(out, n, "    Retries\t< %d >", st.rc_tries);
        break;
    case MI_WIFI:
        if (!ns.has_wifi) snprintf(out, n, "Wi-Fi  >\tN/A");
        else if (ns.wifi_on == 0) snprintf(out, n, "Wi-Fi  >\tOFF");
        else snprintf(out, n, "Wi-Fi  >\t%.18s", ns.wifi_active[0] ? ns.wifi_active : "ON");
        break;
    case MI_BT:
        if (!ns.has_bt) snprintf(out, n, "Bluetooth  >\tN/A");
        else if (ns.bt_on == 0) snprintf(out, n, "Bluetooth  >\tOFF");
        else snprintf(out, n, "Bluetooth  >\t%.18s", ns.audio_name[0] ? ns.audio_name : "ON");
        break;
    case MI_WIFI_POWER:
        if (!ns.has_wifi) snprintf(out, n, "Wi-Fi control not available here");
        else snprintf(out, n, "Wi-Fi\t< %s >", ns.wifi_on == 1 ? "ON" : ns.wifi_on == 0 ? "OFF" : "...");
        break;
    case MI_WIFI_SCAN: snprintf(out, n, "Scan for networks"); break;
    case MI_WIFI_NET: {
        const nc_wifi *w = &ns.wifi[m->arg];
        char v[32];
        if (w->active) snprintf(v, sizeof v, "CONNECTED %d%%", w->signal < 0 ? 0 : w->signal);
        else if (w->signal >= 0) snprintf(v, sizeof v, "%d%%", w->signal);
        else snprintf(v, sizeof v, "OUT OF RANGE");
        snprintf(out, n, "%.*s\t%s", 39 - (int)strlen(v), w->name, v);
        break;
    }
    case MI_WIFI_NONE: snprintf(out, n, "No saved networks"); break;
    case MI_BT_POWER:
        if (!ns.has_bt) snprintf(out, n, "Bluetooth control not available here");
        else snprintf(out, n, "Bluetooth\t< %s >", ns.bt_on == 1 ? "ON" : ns.bt_on == 0 ? "OFF" : "...");
        break;
    case MI_BT_SOUND: snprintf(out, n, "Radio sound to Bluetooth\t< %s >", st.bt_sound ? "ON" : "OFF"); break;
    case MI_BT_SCAN: snprintf(out, n, ns.scanning ? "Scanning... (15 s)" : "Scan for devices (pair new)"); break;
    case MI_BT_DEV: {
        const nc_bt *d = &ns.bt[m->arg];
        const char *v = d->connected ? (!strcasecmp(d->mac, audio_route) ? (d->airpods ? "SOUND HERE  >" : "SOUND HERE")
                                                                          : (d->airpods ? "CONNECTED  >" : "CONNECTED"))
                        : d->paired ? "PAIRED" : "NEW - A PAIRS";
        snprintf(out, n, "%.*s\t%s", 39 - (int)strlen(v), d->name, v);
        break;
    }
    case MI_BT_NONE: snprintf(out, n, "No devices - scan to find one"); break;
    case MI_BT_TEST: snprintf(out, n, bt_test_until ? "Test tone playing - listen..." : "Test sound (5 s tone, radio paused)"); break;
    case MI_AP_BATT: {
        ap_state a;
        ap_get(&a);
        char l[12] = "--", r[12] = "--", c[12] = "--";
        if (a.left >= 0) snprintf(l, sizeof l, "%d%%%s", a.left, a.left_chg ? "+" : "");
        if (a.right >= 0) snprintf(r, sizeof r, "%d%%%s", a.right, a.right_chg ? "+" : "");
        if (a.box >= 0) snprintf(c, sizeof c, "%d%%%s", a.box, a.box_chg ? "+" : "");
        if (!a.linked) snprintf(out, n, "Battery\t%s", a.status[0] ? "WAITING..." : "...");
        else snprintf(out, n, "Battery\tL %s  R %s  CASE %s", l, r, c);
        break;
    }
    case MI_AP_EARS: {
        ap_state a;
        ap_get(&a);
        int in = (a.ear1 == AP_EAR_IN) + (a.ear2 == AP_EAR_IN);
        int incase = (a.ear1 == AP_EAR_CASE) + (a.ear2 == AP_EAR_CASE);
        const char *v = !a.linked || (a.ear1 == AP_EAR_UNKNOWN && a.ear2 == AP_EAR_UNKNOWN) ? "..."
                        : in == 2 ? "BOTH IN EARS" : in == 1 ? "ONE IN EAR" : incase ? "IN THE CASE" : "NOT IN EARS";
        snprintf(out, n, "Wearing\t%s", v);
        break;
    }
    case MI_AP_MODE: {
        ap_state a;
        ap_get(&a);
        snprintf(out, n, "Noise control\t< %s >", a.linked ? ap_mode_name(a.mode) : "...");
        break;
    }
    case MI_AP_CA: {
        ap_state a;
        ap_get(&a);
        snprintf(out, n, "Conversation awareness\t< %s >", !a.linked || a.ca < 0 ? "..." : a.ca ? "ON" : "OFF");
        break;
    }
    case MI_AP_DISCONNECT: snprintf(out, n, "Disconnect"); break;
    case MI_STT: {
        int li = stt_pick_lang();
        snprintf(out, n, "Speech to text  >\t%.18s", li >= 0 ? stt_lang_at(li)->name : "NO LANGUAGE");
        break;
    }
    case MI_STT_ON: snprintf(out, n, "Captions (X)\t< %s >", st.stt ? "ON" : "OFF"); break;
    case MI_STT_SIZE: snprintf(out, n, "Caption size (SELECT+X)\t< %s >", st.stt_large ? "BIG" : "NORMAL"); break;
    case MI_STT_LANG: {
        const stt_lang *L = stt_lang_at(m->arg);
        stt_dl_info d;
        stt_dl_get(&d);
        char v[32];
        if (d.phase != STT_DL_NONE && d.lang == m->arg)
            snprintf(v, sizeof v, d.phase == STT_DL_GET ? "GETTING %d%%" : d.phase == STT_DL_CHECK ? "CHECKING" : "UNPACKING",
                     d.pct);
        else if (stt_installed(m->arg)) snprintf(v, sizeof v, m->arg == stt_pick_lang() ? "IN USE" : "DOWNLOADED");
        else snprintf(v, sizeof v, "%lld MB", (L->bytes + (1 << 19)) >> 20);
        snprintf(out, n, "%.*s\t%s", 39 - (int)strlen(v), L->name, v);
        break;
    }
    case MI_BT_UNINSTALL: snprintf(out, n, "Remove Bluetooth audio support"); break;
    case MI_HELP: snprintf(out, n, "Controls help"); break;
    default: snprintf(out, n, "Exit"); break;
    }
}

static void browse_open(net_type t);
static void menu_close(void);

static void menu_open_page(int page)
{
    if (menu_open && menu_page < PG_COUNT) page_sel[menu_page] = menu_sel;
    menu_open = 1;
    menu_page = page;
    menu_sel = page_sel[page];
    int n = menu_count();
    if (menu_sel >= n) menu_sel = n - 1;
    if (menu_sel < 0) menu_sel = 0;
}

/* Morse page: dir 0 = A pressed, -1 / +1 = Left / Right. */
static void cw_item(int kind, int dir)
{
    switch (kind) {
    case MI_CW_DEC: /* the page belongs to the decoder, so it closes too */
        if (dir == 0) { menu_close(); if (st.cwdec) cwdec_toggle(); }
        break;
    case MI_CW_CENTRE:
        if (dir == 0) { menu_close(); cw_centre_now(0); } /* close so the result can be seen */
        break;
    case MI_CW_AFC: st.cw_afc = dir == 0 ? !st.cw_afc : dir > 0; break;
    case MI_CW_SENS:
        if (dir == 0) st.cw_sens = (st.cw_sens + 1) % 3;
        else st.cw_sens = st.cw_sens + dir < 0 ? 0 : st.cw_sens + dir > 2 ? 2 : st.cw_sens + dir;
        break;
    case MI_CW_WPM: {
        morse_status ms;
        morse_get_status(MD, &ms);
        int cur = st.cw_wpm ? st.cw_wpm : (int)lroundf(ms.wpm);
        if (cur < 5) cur = 5;
        if (cur > 50) cur = 50;
        if (dir == 0) st.cw_wpm = st.cw_wpm ? 0 : cur; /* A: lock the current speed / back to auto */
        else if (!st.cw_wpm) st.cw_wpm = cur;           /* first step from AUTO starts at the estimate */
        else {
            int v = st.cw_wpm + dir;
            st.cw_wpm = v < 5 ? 0 : v > 50 ? 50 : v;      /* below 5 goes back to AUTO */
        }
        break;
    }
    case MI_CW_SPACING: st.cw_spacing = dir == 0 ? !st.cw_spacing : dir > 0; break;
    case MI_CW_FILTER:
        if (st.mode == M_CW) {
            int r = cw_filter_rank(st.bwi);
            r = dir == 0 ? (r + 1) % 3 : r + dir < 0 ? 0 : r + dir > 2 ? 2 : r + dir;
            st.bwi = cw_rank_bwi[r];
            apply_tune(0);
        }
        break;
    case MI_CW_TEXT: st.cw_large = dir == 0 ? !st.cw_large : dir > 0; break;
    case MI_CW_CLEAR:
        if (dir == 0) { morse_clear_text(MD); show_toast("Decoded text cleared"); }
        break;
    }
    cw_apply();
    save_settings();
}

static void gallery_enter(void);

/* SSTV page: dir 0 = A pressed, -1 / +1 = Left / Right. */
static void sstv_item(int kind, int dir)
{
    switch (kind) {
    case MI_SS_OFF: /* the page belongs to SSTV, so it closes too */
        if (dir == 0) { menu_close(); if (st.sstv) sstv_toggle(); }
        break;
    case MI_SS_SAVE:
        if (dir == 0) { menu_close(); sstv_save(); }
        break;
    case MI_SS_AUTOSAVE: st.sstv_autosave = dir == 0 ? !st.sstv_autosave : dir > 0; break;
    case MI_SS_GALLERY:
        if (dir == 0) gallery_enter();
        break;
    case MI_SS_SIZE: st.sstv_full = dir == 0 ? !st.sstv_full : dir > 0; break;
    case MI_SS_MODE: { /* AUTO, then every mode; A steps forward and wraps */
        int n = sstv_mode_count(), v = st.sstv_mode + (dir == 0 ? 1 : dir);
        if (dir == 0 && v >= n) v = -1;
        st.sstv_mode = v < -1 ? -1 : v >= n ? n - 1 : v;
        break;
    }
    case MI_SS_START:
        if (dir == 0) {
            int m = st.sstv_mode >= 0 ? st.sstv_mode : sstv_last_mode(SV);
            if (m < 0) m = 0; /* nothing heard yet: Martin M1, the most common */
            menu_close();
            sstv_start_now(SV, m);
            char t[64];
            snprintf(t, sizeof t, "Receiving now as %s", sstv_mode_name(m));
            show_toast(t);
        }
        break;
    case MI_SS_CLEAR:
        if (dir == 0) { menu_close(); sstv_clear(SV); show_toast("Picture cleared - waiting for the next one"); }
        break;
    }
    save_settings();
}

/* Menu > Clock format: A toggles, Left = 12-hour, Right = 24-hour. Saved at once. */
static void clock_item(int dir)
{
    st.clock24 = dir == 0 ? !st.clock24 : dir > 0;
    save_settings();
}

/* Second press within 4 s confirms (Wi-Fi off, forget a device, remove BT audio). */
static int confirm_press(int what, const char *ask)
{
    static int armed_what = -1;
    static Uint32 armed_t;
    Uint32 now = SDL_GetTicks();
    if (armed_what == what && now - armed_t < 4000) {
        armed_what = -1;
        return 1;
    }
    armed_what = what;
    armed_t = now;
    show_toast(ask);
    return 0;
}

static void menu_open_page(int page);
static void menu_back(void);

/* Settings / Wi-Fi / Bluetooth items. dir 0 = A, -1 / +1 = Left / Right. */
static void settings_item(int kind, int arg, int dir)
{
    switch (kind) {
    case MI_CLOCK: clock_item(dir); break;
    case MI_TIMESYNC:
        st.timesync = dir == 0 ? !st.timesync : dir > 0;
        save_settings();
        if (st.timesync && !ns.time_synced) nc_time_check(1);
        break;
    case MI_TOASTS:
        st.toasts = dir == 0 ? !st.toasts : dir > 0;
        if (!st.toasts) toast_time = 0; /* hide one that is up now */
        save_settings();
        break;
    case MI_AUTORC:
        st.autorc = dir == 0 ? !st.autorc : dir > 0;
        if (!st.autorc) rc_due = 0;
        rc_gave_up = 0;
        save_settings();
        break;
    case MI_RC_TRIES: /* 1 -> 2 -> 3 -> ALWAYS (A goes round) */
        if (dir == 0) st.rc_tries = st.rc_tries % RC_ALWAYS + 1;
        else if (dir > 0 && st.rc_tries < RC_ALWAYS) st.rc_tries++;
        else if (dir < 0 && st.rc_tries > 1) st.rc_tries--;
        rc_gave_up = 0;
        save_settings();
        break;
    case MI_WIFI: if (dir == 0) { menu_open_page(PG_WIFI); nc_request(NC_WIFI_REFRESH, NULL); } break;
    case MI_BT: if (dir == 0) { menu_open_page(PG_BT); nc_request(NC_BT_REFRESH, NULL); } break;
    case MI_WIFI_POWER: {
        if (!ns.has_wifi || ns.busy) break;
        int on = dir == 0 ? ns.wifi_on != 1 : dir > 0;
        if (on == (ns.wifi_on == 1)) break;
        if (!on && !confirm_press(MI_WIFI_POWER, "Wi-Fi off stops the radio - press again to confirm")) break;
        nc_request(on ? NC_WIFI_ON : NC_WIFI_OFF, NULL);
        break;
    }
    case MI_WIFI_SCAN: if (dir == 0 && !ns.busy) nc_request(NC_WIFI_RESCAN, NULL); break;
    case MI_WIFI_NET:
        if (dir != 0 || ns.busy || arg >= ns.nwifi) break;
        if (ns.wifi[arg].active) { show_toast("Already connected"); break; }
        nc_request(NC_WIFI_CONNECT, ns.wifi[arg].name);
        break;
    case MI_BT_POWER: {
        if (!ns.has_bt || ns.busy) break;
        int on = dir == 0 ? ns.bt_on != 1 : dir > 0;
        if (on == (ns.bt_on == 1)) break;
        nc_request(on ? NC_BT_ON : NC_BT_OFF, NULL);
        break;
    }
    case MI_BT_SOUND:
        st.bt_sound = dir == 0 ? !st.bt_sound : dir > 0;
        save_settings();
        break;
    case MI_BT_SCAN:
        if (dir != 0 || ns.busy) break;
        show_toast("Put the device in pairing mode now (AirPods: hold the case button)");
        nc_request(NC_BT_SCAN, NULL);
        break;
    case MI_BT_DEV:
        if (dir != 0 || arg >= ns.nbt) break;
        if (ns.bt[arg].connected && ns.bt[arg].airpods && st.ap_extras) { /* AirPods: their own page (battery, noise control) */
            snprintf(ap_page_mac, sizeof ap_page_mac, "%s", ns.bt[arg].mac);
            menu_open_page(PG_AIRPODS);
            break;
        }
        if (ns.busy) break;
        nc_request(NC_BT_TAP, ns.bt[arg].mac);
        break;
    case MI_AP_MODE: {
        ap_state a;
        ap_get(&a);
        if (!a.linked) { show_toast("AirPods controls not connected yet"); break; }
        /* AirPods Pro (1st gen, A2083/A2084) have no Adaptive mode */
        int maxm = !strncmp(a.model, "A208", 4) ? AP_MODE_TRANSPARENCY : AP_MODE_ADAPTIVE;
        int cur = a.mode >= AP_MODE_OFF && a.mode <= maxm ? a.mode : AP_MODE_ANC;
        int nm = dir < 0 ? (cur > AP_MODE_OFF ? cur - 1 : maxm) : (cur < maxm ? cur + 1 : AP_MODE_OFF);
        ap_set_mode(nm);
        break;
    }
    case MI_AP_CA: {
        ap_state a;
        ap_get(&a);
        if (!a.linked) { show_toast("AirPods controls not connected yet"); break; }
        int on = dir == 0 ? a.ca != 1 : dir > 0;
        ap_set_ca(on);
        show_toast(on ? "Conversation awareness on" : "Conversation awareness off");
        break;
    }
    case MI_AP_DISCONNECT:
        if (dir != 0 || ns.busy) break;
        nc_request(NC_BT_TAP, ap_page_mac); /* connected -> disconnects */
        menu_back();
        break;
    case MI_BT_TEST:
        if (dir != 0 || bt_test_until) break;
        if (!audio_route[0]) { show_toast("No Bluetooth sound yet - connect the headphones first"); break; }
        kiwi_stop(K); /* radio paused: Wi-Fi quiet while the tone plays */
        owrx_stop(O);
        bt_test_until = SDL_GetTicks() + 5000;
        bt_test_last = 0;
        fprintf(stderr, "[audio] test tone start (radio paused)\n");
        show_toast("Playing a 5 s test tone - listen now");
        break;
    case MI_STT: if (dir == 0) menu_open_page(PG_STT); break;
    case MI_STT_ON:
        if (dir == 0 || (dir > 0) != (st.stt != 0)) stt_toggle();
        break;
    case MI_STT_SIZE:
        if (dir == 0 || (dir > 0) != (st.stt_large != 0)) stt_size_toggle();
        save_settings();
        break;
    case MI_STT_LANG: {
        if (dir != 0) break;
        const stt_lang *L = stt_lang_at(arg);
        stt_dl_info d;
        stt_dl_get(&d);
        char m[96];
        if (d.phase != STT_DL_NONE) {
            if (d.lang != arg) { show_toast("Wait for the download running now (A on it cancels)"); break; }
            if (!confirm_press(MI_STT_LANG, "Cancel this download? Press A again")) break;
            stt_cancel();
            break;
        }
        if (stt_installed(arg)) { /* use this language */
            snprintf(st.stt_lang, sizeof st.stt_lang, "%s", L->model);
            save_settings();
            if (st.stt) { stt_clear(); stt_set_active(1, arg); }
            snprintf(m, sizeof m, "%s selected%s", L->name, st.stt ? "" : " - X turns captions on");
            show_toast(m);
            break;
        }
        if (!L->repo) { show_toast("Copy this model to stt/models over FTP"); break; }
        if (!stt_engine_present()) { show_toast("Speech engine missing - copy the stt folder to the card"); break; }
        if (stt_download(arg) == 0) {
            snprintf(m, sizeof m, "Downloading %s (%lld MB)...", L->name, (L->bytes + (1 << 19)) >> 20);
            show_toast(m);
        }
        break;
    }
    case MI_BT_UNINSTALL:
        if (dir != 0 || ns.busy) break;
        if (!confirm_press(MI_BT_UNINSTALL, "Removes the permission file - press A again to confirm")) break;
        nc_request(NC_BTAUDIO_REMOVE, NULL);
        break;
    }
}

/* L2 on a downloaded language: delete it (asks first). */
static void stt_delete_item(int arg)
{
    if (!stt_installed(arg)) return;
    const stt_lang *L = stt_lang_at(arg);
    char m[96];
    snprintf(m, sizeof m, "Delete %s? Press L2 again", L->name);
    if (!confirm_press(2000 + arg, m)) return;
    if (!strcmp(st.stt_lang, L->model)) { /* the one in use */
        if (st.stt) { st.stt = 0; show_toast("Captions off"); }
        stt_set_active(0, -1); /* unload it first */
        st.stt_lang[0] = 0;
        save_settings();
    }
    snprintf(m, sizeof m, stt_delete(arg) == 0 ? "%s deleted" : "Could not delete %s", L->name);
    show_toast(m);
}

static void stt_open_page(void)
{
    menu_open = 0; /* opened from the radio screen */
    menu_open_page(PG_SETTINGS);
    menu_sel = menu_pos_on(PG_SETTINGS, MI_STT);
    menu_open_page(PG_STT);
}

/* L2 on a Bluetooth device: forget it (asks first). */
static void bt_forget(int arg)
{
    if (arg >= ns.nbt || ns.busy) return;
    char m[80];
    snprintf(m, sizeof m, "Forget %.30s? Press L2 again", ns.bt[arg].name);
    if (!confirm_press(1000 + arg, m)) return;
    if (!strcasecmp(ns.bt[arg].mac, st.bt_last)) { st.bt_last[0] = 0; save_settings(); }
    nc_request(NC_BT_REMOVE, ns.bt[arg].mac);
}

static void menu_choose(int i)
{
    menu_item it[64];
    int n = build_menu(it);
    if (i < 0 || i >= n) return;
    int k = it[i].kind;
    if (k >= MI_SS_OFF) { sstv_item(k, 0); return; }
    if (k >= MI_CW_DEC) { cw_item(k, 0); return; }
    switch (k) {
    case MI_FAVS: menu_open_page(PG_FAVS); return;
    case MI_CW: menu_open_page(PG_CW); return;
    case MI_NOFAV: return;
    case MI_SETTINGS: menu_open_page(PG_SETTINGS); return;
    }
    if (k >= MI_CLOCK && k <= MI_STT_LANG) { settings_item(k, it[i].arg, 0); return; } /* in place */
    page_sel[menu_page] = menu_sel;
    menu_open = 0;
    switch (k) {
    case MI_BROWSE_KIWI: browse_open(NET_KIWI); break; /* the list is now the page to reopen */
    case MI_BROWSE_OWRX: browse_open(NET_OWRX); break;
    case MI_HELP: help_open = 1; break;
    case MI_FAV: /* connect; Menu brings you back to Favourites */
        last_page = PG_FAVS;
        st.server = st.list[it[i].arg];
        connect_server();
        save_settings();
        break;
    case MI_RECONNECT: last_page = PG_MAIN; connect_server(); break;
    case MI_RESUME: last_page = PG_MAIN; break;
    case MI_EXIT: fprintf(stderr, "[quit] Exit chosen in the menu\n"); quit = 1; break;
    }
}

/* ---- receiver browser ---- */

static directory kiwi_dir, owrx_dir;
static directory *bdir = &kiwi_dir; /* list shown in the browser */
static int browse_open_flag, browse_sel, browse_free_only = 1;
static int browse_idx[4096], browse_n;
static char toast[96];
static int toast_hold; /* dev aid: keep the toast up for a screenshot */

static void show_toast(const char *m)
{
    fprintf(stderr, "[toast] %s%s\n", m, st.toasts ? "" : " (hidden)"); /* for the log */
    if (!st.toasts) return; /* Settings > Pop-up messages OFF */
    snprintf(toast, sizeof toast, "%s", m);
    toast_time = SDL_GetTicks();
}

/* safety questions ("press again to delete") show even with pop-ups off */
static void show_prompt(const char *m)
{
    int t = st.toasts;
    st.toasts = 1;
    show_toast(m);
    st.toasts = t;
}

/* Browse sort order (X cycles). Distance is the directory's own order. */
/* X cycles Country -> Distance -> Name -> Country. */
enum { SORT_COUNTRY, SORT_DIST, SORT_NAME, SORT_COUNT };
static const char *sort_label[SORT_COUNT] = { "COUNTRY A-Z", "DISTANCE", "NAME A-Z" };
static int browse_sort = SORT_COUNTRY; /* default: by country (user preference) */
static const dir_entry *sort_base;

static int cmp_name(const void *a, const void *b)
{
    const dir_entry *x = &sort_base[*(const int *)a], *y = &sort_base[*(const int *)b];
    int c = strcasecmp(x->name, y->name);
    return c ? c : *(const int *)a - *(const int *)b;
}

static int cmp_country(const void *a, const void *b)
{
    const dir_entry *x = &sort_base[*(const int *)a], *y = &sort_base[*(const int *)b];
    int cx = x->country[0] != 0, cy = y->country[0] != 0;
    if (cx != cy) return cy - cx; /* unknown country last */
    int c = strcmp(x->country, y->country);
    if (!c) c = strcasecmp(x->name, y->name);
    return c ? c : *(const int *)a - *(const int *)b;
}

static void browse_filter(void) /* call with directory locked */
{
    browse_n = 0;
    for (int i = 0; i < bdir->n && browse_n < 4096; i++) {
        const dir_entry *e = &bdir->e[i];
        if (browse_free_only && e->users_max > 0 && e->users >= e->users_max) continue;
        browse_idx[browse_n++] = i;
    }
    if (browse_sort != SORT_DIST) {
        sort_base = bdir->e;
        qsort(browse_idx, (size_t)browse_n, sizeof browse_idx[0], browse_sort == SORT_NAME ? cmp_name : cmp_country);
    }
    if (browse_sel >= browse_n) browse_sel = browse_n ? browse_n - 1 : 0;
}

static void browse_sort_cycle(void)
{
    browse_sort = (browse_sort + 1) % SORT_COUNT;
    if (browse_sort == SORT_DIST && !st.my_place[0]) browse_sort = SORT_NAME; /* no location: skip */
    browse_sel = 0;
    char m[48];
    snprintf(m, sizeof m, "Sorted by %s", sort_label[browse_sort]);
    show_toast(m);
}

static void browse_open(net_type t)
{
    directory *d = t == NET_OWRX ? &owrx_dir : &kiwi_dir;
    if (d != bdir) browse_sel = 0;
    bdir = d;
    if (browse_sort == SORT_DIST && !st.my_place[0]) browse_sort = SORT_COUNTRY; /* no location yet */
    browse_open_flag = 1;
    dir_refresh(bdir, st.my_lat, st.my_lon, 0, t == NET_OWRX ? 24 * 3600 : 30 * 60);
}

/* Closes whatever menu page is showing and remembers it for menu_reopen. */
static void menu_close(void)
{
    if (browse_open_flag) last_page = PG_BROWSE;
    else if (help_open) last_page = PG_HELP;
    else if (menu_open) {
        page_sel[menu_page] = menu_sel;
        if (menu_page != PG_CW && menu_page != PG_SSTV) last_page = menu_page; /* decoder pages aren't menu */
    }
    menu_open = help_open = browse_open_flag = gallery_open = 0;
}

/* Start on the radio screen while the Morse decoder or SSTV runs: its settings page. */
static void decoder_settings_open(int page)
{
    menu_open = 1;
    menu_page = page;
    menu_sel = page_sel[page];
    int n = menu_count();
    if (menu_sel >= n) menu_sel = n - 1;
}

/* Menu / Start on the radio screen: back to the page you left. */
static void menu_reopen(void)
{
    switch (last_page) {
    case PG_BROWSE: browse_open(bdir->type == NET_OWRX ? NET_OWRX : NET_KIWI); break; /* same list keeps its line */
    case PG_HELP: help_open = 1; break;
    default:
        menu_open = 0; /* menu_open_page must not overwrite the remembered line */
        menu_open_page(last_page);
        break;
    }
}

/* B: one level up. Pages go to the main menu (on the line that opened them);
 * the main menu goes back to the radio. */
static void menu_back(void)
{
    int kind = -1;
    if (browse_open_flag) kind = bdir->type == NET_OWRX ? MI_BROWSE_OWRX : MI_BROWSE_KIWI;
    else if (help_open) kind = MI_HELP;
    else if (menu_open && menu_page == PG_FAVS) kind = MI_FAVS;
    else if (menu_open && menu_page == PG_SETTINGS) kind = MI_SETTINGS;
    if (menu_open && (menu_page == PG_CW || menu_page == PG_SSTV)) { menu_close(); return; } /* back to the decoder */
    if (menu_open && menu_page == PG_AIRPODS) { /* back to the Bluetooth page, on the AirPods line */
        page_sel[menu_page] = menu_sel;
        menu_page = PG_BT;
        menu_item it[64];
        int n = build_menu(it);
        menu_sel = 0;
        for (int i = 0; i < n; i++)
            if (it[i].kind == MI_BT_DEV && !strcasecmp(ns.bt[it[i].arg].mac, ap_page_mac)) menu_sel = i;
        return;
    }
    if (menu_open && (menu_page == PG_WIFI || menu_page == PG_BT || menu_page == PG_STT)) { /* back to Settings, on that line */
        int k = menu_page == PG_WIFI ? MI_WIFI : menu_page == PG_BT ? MI_BT : MI_STT;
        page_sel[menu_page] = menu_sel;
        menu_page = PG_SETTINGS;
        menu_sel = menu_pos_on(PG_SETTINGS, k);
        return;
    }
    if (kind < 0) { /* main menu */
        menu_close();
        last_page = PG_MAIN;
        return;
    }
    if (menu_open) page_sel[menu_page] = menu_sel;
    browse_open_flag = help_open = 0;
    menu_open = 1;
    menu_page = PG_MAIN;
    menu_sel = menu_pos(kind);
}

static void entry_to_server(const dir_entry *e, server_def *s)
{
    memset(s, 0, sizeof *s);
    s->net = e->type;
    snprintf(s->host, sizeof s->host, "%s", e->host);
    s->port = e->port;
    s->tls = e->tls;
    snprintf(s->path, sizeof s->path, "%s", e->path[0] ? e->path : "/");
    snprintf(s->name, sizeof s->name, "%s", e->name);
    snprintf(s->country, sizeof s->country, "%s", e->country);
    if (e->has_pos) { s->has_pos = 1; s->lat = e->lat; s->lon = e->lon; }
    snprintf(s->loc, sizeof s->loc, "%s", e->loc);
}

/* Fills in the connected receiver's country (shown on the main screen) by
 * finding it in the receiver lists cached on the SD card - no download. Covers
 * favourites and servers.txt entries, which don't store a country. */
static void find_country(server_def *s)
{
    if ((s->country[0] && s->has_pos) || !s->host[0]) return;
    directory *d = s->net == NET_OWRX ? &owrx_dir : &kiwi_dir;
    if (d->n == 0) { /* distances for the browser, if this list gets loaded now */
        d->my_lat = st.my_lat;
        d->my_lon = st.my_lon;
    }
    dir_load_cache(d);
    dir_lock(d);
    int best = -1;
    for (int i = 0; i < d->n; i++) {
        const dir_entry *e = &d->e[i];
        if ((!e->country[0] && !e->has_pos) || strcasecmp(e->host, s->host)) continue;
        best = i;
        if (e->port == s->port) break; /* exact match; otherwise same host, other port */
    }
    if (best >= 0) {
        const dir_entry *e = &d->e[best];
        if (!s->country[0]) snprintf(s->country, sizeof s->country, "%s", e->country);
        if (e->has_pos) { s->has_pos = 1; s->lat = e->lat; s->lon = e->lon; }
        if (!s->loc[0]) snprintf(s->loc, sizeof s->loc, "%s", e->loc);
    }
    dir_unlock(d);
}

static void server_country_lookup(void) { find_country(&st.server); }

/* Countries for the Favourites page, from the cached receiver lists (servers.txt
 * doesn't store them). Retried at most every 3 s for ones still unknown, so a
 * list downloaded later in Browse fills them in too. */
static void fav_countries_fill(void)
{
    static Uint32 last;
    Uint32 now = SDL_GetTicks();
    if (last && now - last < 3000) return;
    last = now;
    for (int i = 0; i < st.nlist; i++) find_country(&st.list[i]);
}

static void add_favourite_server(const server_def *s)
{
    if (!s->host[0]) { show_toast("Not connected to a receiver"); return; }
    for (int i = 0; i < st.nlist; i++)
        if (!strcmp(st.list[i].host, s->host) && st.list[i].port == s->port) {
            show_toast("Already in favourites");
            return;
        }
    FILE *f = fopen("servers.txt", "a");
    if (!f) { show_toast("Could not write servers.txt"); return; }
    char line[400];
    format_server(s, line, sizeof line);
    fprintf(f, "%s\n", line);
    fclose(f);
    load_servers();
    show_toast("Saved to favourites (START > Favourites)");
}

static void add_favourite(const dir_entry *e)
{
    server_def s;
    entry_to_server(e, &s);
    add_favourite_server(&s);
}

/* Deletes every receiver line from servers.txt, keeping the comments. */
static void clear_favourites(void)
{
    for (int i = 0; i < st.nlist; i++) mem_forget(&st.list[i]); /* their remembered frequencies go too */
    FILE *f = fopen("servers.txt", "r");
    char *out = NULL;
    size_t olen = 0;
    FILE *mem = open_memstream(&out, &olen);
    char line[400];
    while (f && fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || !*p) fputs(line, mem);
    }
    if (f) fclose(f);
    fclose(mem);
    f = fopen("servers.txt", "w");
    if (f) {
        fwrite(out, 1, olen, f);
        fclose(f);
    }
    free(out);
    load_servers();
    menu_sel = 0;
    show_toast(st.nlist ? "Could not write servers.txt" : "All favourites cleared");
}

/* L2 + R2 on the Favourites page: asks first, clears on a second L2 + R2 within 4 s. */
static void clear_favourites_request(void)
{
    static Uint32 armed;
    Uint32 now = SDL_GetTicks();
    if (!st.nlist) { show_toast("No favourites to clear"); return; }
    if (armed && now - armed < 4000) {
        armed = 0;
        clear_favourites();
        return;
    }
    armed = now;
    char m[64];
    snprintf(m, sizeof m, "Clear ALL %d favourites? L2 + R2 again", st.nlist);
    show_toast(m);
}

/* Deletes the k-th receiver line from servers.txt, keeping comments. */
static void remove_favourite(int k)
{
    FILE *f = fopen("servers.txt", "r");
    if (!f) return;
    char *out = NULL;
    size_t olen = 0;
    FILE *mem = open_memstream(&out, &olen);
    char line[400], name[64] = "";
    int idx = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        int is_entry = !(*p == '#' || *p == '\r' || *p == '\n' || !*p);
        if (is_entry && idx++ == k) {
            server_def s;
            parse_server(p, &s);
            snprintf(name, sizeof name, "%s", s.name);
            mem_forget(&s); /* its remembered frequency goes too */
            continue;
        }
        fputs(line, mem);
    }
    fclose(f);
    fclose(mem);
    f = fopen("servers.txt", "w");
    if (f) {
        fwrite(out, 1, olen, f);
        fclose(f);
    }
    free(out);
    load_servers();
    int n = menu_count();
    if (menu_sel >= n) menu_sel = n - 1;
    char m[96];
    snprintf(m, sizeof m, "Removed %.40s", name);
    show_toast(m);
}

static void browse_action(int a, int repeat)
{
    dir_lock(bdir);
    browse_filter();
    const int page = 11;
    switch (a) {
    case A_UP: if (browse_sel > 0) browse_sel--; break;
    case A_DOWN: if (browse_sel < browse_n - 1) browse_sel++; break;
    case A_L1: browse_sel = browse_sel > page ? browse_sel - page : 0; break;
    case A_R1: browse_sel = browse_sel + page < browse_n ? browse_sel + page : (browse_n ? browse_n - 1 : 0); break;
    case A_X:
        if (repeat) break;
        browse_sort_cycle();
        browse_filter();
        break;
    case A_Y:
        if (!repeat && browse_n) add_favourite(&bdir->e[browse_idx[browse_sel]]);
        break;
    case A_A:
        if (!repeat && browse_n) {
            entry_to_server(&bdir->e[browse_idx[browse_sel]], &st.server);
            dir_unlock(bdir);
            menu_close(); /* Menu brings you back to this list, on the same line */
            connect_server();
            save_settings();
            return;
        }
        break;
    case A_START:
        if (!repeat) {
            dir_unlock(bdir);
            dir_refresh(bdir, st.my_lat, st.my_lon, 1, 0);
            return;
        }
        break;
    case A_B:
        if (!repeat) { dir_unlock(bdir); menu_back(); return; }
        break;
    case A_MENU:
        if (!repeat) { dir_unlock(bdir); menu_close(); return; }
        break;
    }
    dir_unlock(bdir);
}

/* Select in the browser (acts on release, see set_pressed): free slots only / all. */
static void browse_select(void)
{
    if (bdir->type != NET_KIWI) return; /* only KiwiSDR reports free slots */
    dir_lock(bdir);
    browse_free_only = !browse_free_only;
    browse_filter();
    dir_unlock(bdir);
    show_toast(browse_free_only ? "Showing receivers with free slots" : "Showing all receivers");
}

static volatile int screen_off; /* display switched off with Select + B (radio keeps playing) */
static int wake_hold; /* screen was just woken: ignore buttons until all are released */
static void screen_set(int on);
static int fav_combo;  /* L2 + R2 (clear favourites) was used during this press */
static int sel_combo;  /* Select was part of a combination during this press */
static int sel_screen; /* screen Select was pressed on: 0 main, 1 browse, 2 other */

/* ---- saved SSTV pictures (SSTV settings > Saved pictures) ---- */

#include <dirent.h>

static char gal_files[512][96];
static int gal_n, gal_i, gal_loaded = -1;
static SDL_Surface *gal_surf;
static Uint32 gal_del_armed;

static int gal_cmp(const void *a, const void *b) { return strcmp((const char *)b, (const char *)a); }

static void gallery_scan(void)
{
    gal_n = 0;
    DIR *d = opendir("pictures");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && gal_n < 512) {
            size_t l = strlen(e->d_name);
            if (l > 4 && l < sizeof gal_files[0] && !strcasecmp(e->d_name + l - 4, ".bmp"))
                snprintf(gal_files[gal_n++], sizeof gal_files[0], "%s", e->d_name);
        }
        closedir(d);
    }
    qsort(gal_files, (size_t)gal_n, sizeof gal_files[0], gal_cmp); /* names start with the date: newest first */
    if (gal_i >= gal_n) gal_i = gal_n ? gal_n - 1 : 0;
    gal_loaded = -1;
}

static void gallery_enter(void)
{
    if (menu_open) page_sel[menu_page] = menu_sel;
    menu_open = 0; /* B comes back to the SSTV settings */
    gallery_open = 1;
    gal_i = 0;
    gal_del_armed = 0;
    gallery_scan();
}

static void gallery_action(int a, int repeat)
{
    switch (a) {
    case A_LEFT: case A_UP: if (gal_i > 0) gal_i--; break;
    case A_RIGHT: case A_DOWN: if (gal_i < gal_n - 1) gal_i++; break;
    case A_L1: gal_i = 0; break;
    case A_R1: gal_i = gal_n ? gal_n - 1 : 0; break;
    case A_X:
    case A_Y:
        if (repeat || !gal_n) break;
        if ((a == A_X && pressed[A_Y]) || (a == A_Y && pressed[A_X])) { /* Y + X: delete ALL, asks first */
            static Uint32 all_armed;
            gal_del_armed = 0;
            if (all_armed && SDL_GetTicks() - all_armed < 4000) {
                int ok = 0;
                for (int i = 0; i < gal_n; i++) {
                    char p[128];
                    snprintf(p, sizeof p, "pictures/%s", gal_files[i]);
                    ok += remove(p) == 0;
                }
                char m[64];
                snprintf(m, sizeof m, "Deleted %d picture%s", ok, ok == 1 ? "" : "s");
                show_toast(m);
                all_armed = 0;
                gal_i = 0;
                gallery_scan();
            } else {
                all_armed = SDL_GetTicks();
                char m[64];
                snprintf(m, sizeof m, "Delete ALL %d pictures? Press Y + X again", gal_n);
                show_toast(m);
            }
            break;
        }
        if (a == A_Y) break;
        /* X alone: delete this picture, press twice */
        if (gal_del_armed && SDL_GetTicks() - gal_del_armed < 3000) {
            char p[128];
            snprintf(p, sizeof p, "pictures/%s", gal_files[gal_i]);
            show_toast(remove(p) == 0 ? "Picture deleted" : "Could not delete the picture");
            gal_del_armed = 0;
            gallery_scan();
        } else {
            gal_del_armed = SDL_GetTicks();
            show_prompt("Press X again to delete this picture");
        }
        break;
    case A_B: /* back to the SSTV settings */
        if (repeat) break;
        gallery_open = 0;
        decoder_settings_open(PG_SSTV);
        break;
    case A_START: case A_MENU:
        if (!repeat) menu_close();
        break;
    }
}

static void draw_gallery(void)
{
    fill(0, 0, W, H, 0xFF000000u);
    if (!gal_n) {
        static const char *m[] = { "NO SAVED PICTURES YET.", "FINISHED SSTV PICTURES ARE SAVED IN RG35XXSDR/PICTURES.",
                                   "B BACK" };
        for (int i = 0; i < 3; i++) text(W / 2 - text_w(m[i], 1) / 2, H / 2 - 20 + i * 20, 1, C_DIM, m[i]);
        return;
    }
    if (gal_loaded != gal_i) {
        if (gal_surf) SDL_FreeSurface(gal_surf);
        gal_surf = NULL;
        char p[128];
        snprintf(p, sizeof p, "pictures/%s", gal_files[gal_i]);
        SDL_Surface *s = SDL_LoadBMP(p);
        if (s) {
            gal_surf = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ARGB8888, 0);
            SDL_FreeSurface(s);
        }
        gal_loaded = gal_i;
    }
    const int top = 20, bot = 18, ah = H - top - bot;
    if (gal_surf && gal_surf->w > 0 && gal_surf->h > 0) {
        int iw = gal_surf->w, ih = gal_surf->h;
        float sc = (float)W / iw;
        if ((float)ah / ih < sc) sc = (float)ah / ih;
        int dw = (int)(iw * sc), dh = (int)(ih * sc), x0 = (W - dw) / 2, y0 = top + (ah - dh) / 2;
        SDL_LockSurface(gal_surf);
        for (int dy = 0; dy < dh; dy++) {
            const uint32_t *src = (const uint32_t *)((const uint8_t *)gal_surf->pixels + (size_t)(dy * ih / dh) * gal_surf->pitch);
            uint32_t *dst = fb + (size_t)(y0 + dy) * W + x0;
            for (int dx = 0; dx < dw; dx++) dst[dx] = 0xFF000000u | src[dx * iw / dw];
        }
        SDL_UnlockSurface(gal_surf);
    } else text(W / 2 - text_w("CANNOT OPEN THIS PICTURE", 1) / 2, H / 2, 1, C_WARN, "CANNOT OPEN THIS PICTURE");
    char hdr[160];
    snprintf(hdr, sizeof hdr, "SAVED PICTURES  %d/%d   %s", gal_i + 1, gal_n, gal_files[gal_i]);
    fill(0, 0, W, top, C_PANEL);
    text(8, 6, 1, C_TEXT, hdr);
    fill(0, H - bot, W, bot, C_PANEL);
    text(8, H - bot + 5, 1, C_DIM, "LEFT/RIGHT PREV/NEXT  L1/R1 NEWEST/OLDEST  X X DELETE  Y+X Y+X DELETE ALL  B BACK  START CLOSE");
}

static int cur_screen(void) { return browse_open_flag ? 1 : (menu_open || help_open || gallery_open) ? 2 : 0; }

/* Marks a press as used up, so the button's own action doesn't run on release. */
static void swallow(int a)
{
    if (a == A_SELECT) sel_combo = 1;
    else if (a == A_X || a == A_Y || a == A_A || a == A_B) xy_combo = 1;
    else if (a == A_L2 || a == A_R2) fav_combo = 1;
    else if (a == A_START) start_combo = 1;
}

static void worldclock_toggle(void);
static int song_open; /* song recognition page (songs.inc) */
static void songpage_toggle(void);
static int songpage_action(int a, int repeat);
static int songpage_release(int a);

static void do_action(int a, int repeat)
{
    int vol = a == A_VOLUP || a == A_VOLDN;
    /* Screen off: any button turns it back on. That press does nothing else
     * (except volume, which also changes the volume), and neither does any
     * other button until all are released - so Select + B pressed to wake the
     * screen doesn't switch it straight off again. Locking is not changed. */
    if (screen_off) {
        wake_hold = 1;
        screen_set(1);
    }
    if (wake_hold && !vol) {
        if (!repeat) swallow(a);
        return;
    }
    /* Select + Menu locks / unlocks the buttons, Select + Start exits. Checked
     * first so they work on every screen and in either order. */
    if (!repeat && ((a == A_MENU && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_MENU]))) {
        sel_combo = 1;
        st.locked = !st.locked;
        if (st.locked) menu_close(); /* Menu pressed first may have opened the menu */
        show_toast(st.locked ? "LOCKED - SELECT mutes, SELECT + MENU unlocks" : "Buttons unlocked");
        return;
    }
    /* Select + B: screen off / on (works while locked too) */
    if (!repeat && ((a == A_B && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_B]))) {
        sel_combo = 1;
        xy_combo = 1; /* B's own action (mode) must not follow on release */
        screen_set(0); /* (the screen is always on here: any press wakes it, above) */
        return;
    }
    /* Select + L2: world clock on / off (radio screen) */
    if (!repeat && !st.locked && cur_screen() == 0 &&
        ((a == A_L2 && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_L2]))) {
        sel_combo = 1;
        fav_combo = 1; /* L2's own release action must not follow */
        worldclock_toggle();
        return;
    }
    /* Select + R2: song recognition page on / off (radio screen) */
    if (!repeat && !st.locked && cur_screen() == 0 &&
        ((a == A_R2 && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_R2]))) {
        sel_combo = 1;
        fav_combo = 1;
        songpage_toggle();
        return;
    }
    /* Select + Y: sleep timer Off / 30 / 60 / 120 min (radio screen) */
    if (!repeat && !st.locked && cur_screen() == 0 &&
        ((a == A_Y && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_Y]))) {
        sel_combo = 1;
        xy_combo = 1; /* Y's own release action (auto mode) must not follow */
        sleep_timer_cycle();
        return;
    }
    if (st.locked) {
        /* volume keeps working while locked; Select (mute) acts on release, in set_pressed */
        if (a != A_VOLUP && a != A_VOLDN) {
            if (!repeat && a != A_SELECT) show_toast("LOCKED - SELECT mutes, SELECT + MENU unlocks");
            return;
        }
    } else if (!repeat && ((a == A_START && pressed[A_SELECT]) || (a == A_SELECT && pressed[A_START]))) {
        sel_combo = 1;
        fprintf(stderr, "[quit] Select + Start\n");
        quit = 1;
        return;
    }
    if (a == A_VOLUP || a == A_VOLDN) { /* works on every screen */
        st.vol = a == A_VOLUP ? (st.vol <= 95 ? st.vol + 5 : 100) : (st.vol >= 5 ? st.vol - 5 : 0);
        vol_time = SDL_GetTicks();
        nc_hp_volume_set(st.vol); /* one volume: Bluetooth headphones follow */
        return;
    }
    if (gallery_open) {
        gallery_action(a, repeat);
        return;
    }
    if (help_open) { /* Menu / Start close, any other button goes back to the menu */
        if (!repeat) {
            if (a == A_MENU || a == A_START) menu_close();
            else menu_back();
        }
        return;
    }
    if (browse_open_flag) {
        browse_action(a, repeat);
        return;
    }
    if (menu_open) {
        int n = menu_count();
        switch (a) {
        case A_UP: menu_sel = (menu_sel + n - 1) % n; break;
        case A_DOWN: menu_sel = (menu_sel + 1) % n; break;
        case A_A: if (!repeat) menu_choose(menu_sel); break;
        case A_LEFT: /* Morse page: change the highlighted setting (hold repeats) */
        case A_RIGHT:
            if (menu_page == PG_CW || menu_page == PG_SSTV) {
                menu_item it[64];
                build_menu(it);
                int k = it[menu_sel].kind;
                if (menu_page == PG_SSTV) { if (!repeat || k == MI_SS_MODE) sstv_item(k, a == A_RIGHT ? 1 : -1); }
                else if (!repeat || k == MI_CW_WPM) cw_item(k, a == A_RIGHT ? 1 : -1);
            } else if ((menu_page == PG_SETTINGS || menu_page == PG_WIFI || menu_page == PG_BT ||
                        menu_page == PG_AIRPODS || menu_page == PG_STT) && !repeat) {
                menu_item it[64];
                int n = build_menu(it);
                if (menu_sel < n) {
                    int k = it[menu_sel].kind;
                    /* only the on/off style items; Left/Right never connect or open pages */
                    if (k == MI_CLOCK || k == MI_TIMESYNC || k == MI_TOASTS || k == MI_AUTORC || k == MI_RC_TRIES || k == MI_WIFI_POWER || k == MI_BT_POWER || k == MI_BT_SOUND ||
                        k == MI_AP_MODE || k == MI_AP_CA || k == MI_STT_ON || k == MI_STT_SIZE)
                        settings_item(k, it[menu_sel].arg, a == A_RIGHT ? 1 : -1);
                }
            }
            break;
        case A_B: if (!repeat) menu_back(); break;
        case A_START: case A_MENU: if (!repeat) menu_close(); break;
        case A_L2: /* L2 alone (remove one) acts on release, in set_pressed */
        case A_R2:
            if (!repeat && menu_page == 1 && pressed[A_L2] && pressed[A_R2]) {
                fav_combo = 1;
                clear_favourites_request();
            }
            break;
        }
        return;
    }
    if (song_open && songpage_action(a, repeat)) return;
    switch (a) {
    case A_X:
    case A_Y:
    case A_A:
    case A_B:
        /* Combinations: X + Y saves the current receiver as a favourite,
         * X + A is unused (swallowed), A + B toggles the
         * Morse decoder, Select + X big / normal captions.
         * X alone (captions), Y alone (auto mode), A alone (filter width) and
         * B alone (mode) act on release, in set_pressed, so starting a
         * combination doesn't also trigger them. */
        if (repeat) break;
        if (a == A_X && pressed[A_SELECT]) { /* Select + X (Select first) */
            xy_combo = 1;
            sel_combo = 1;
            stt_size_toggle();
        } else if (a == A_X && pressed[A_START]) { /* Start + X (Start pressed first): FM stereo / mono */
            xy_combo = 1;
            start_combo = 1;
            stereo_toggle();
        } else if ((a == A_X && pressed[A_Y]) || (a == A_Y && pressed[A_X])) {
            xy_combo = 1;
            add_favourite_server(&st.server);
        } else if (a == A_A && pressed[A_SELECT]) { /* Select + A (Select first): auto scan */
            xy_combo = 1;
            sel_combo = 1;
            ats_toggle();
        } else if ((a == A_X && pressed[A_A]) || (a == A_A && pressed[A_X])) {
            xy_combo = 1; /* X + A does nothing now (clock format is in the menu);
                           * still swallowed so X and A don't both fire on release */
        } else if ((a == A_A && pressed[A_B]) || (a == A_B && pressed[A_A])) {
            xy_combo = 1;
            cwdec_toggle();
        } else if ((a == A_Y && pressed[A_B]) || (a == A_B && pressed[A_Y])) {
            xy_combo = 1;
            sstv_toggle();
        }
        break;
    case A_LEFT:
    case A_RIGHT:
    case A_UP:
    case A_DOWN:
        /* Select + Left / Right: squelch down / up; Select + Up / Down: noise
         * filter up / down. Holding repeats, slowly enough to read each level. */
        if (pressed[A_SELECT]) {
            static Uint32 last_lvl;
            sel_combo = 1; /* Select's own action (mute) must not follow on release */
            Uint32 now = SDL_GetTicks();
            if (repeat && now - last_lvl < 300) break;
            last_lvl = now;
            if (a == A_LEFT || a == A_RIGHT) squelch_set(st.sql + (a == A_RIGHT ? 1 : -1));
            else noise_filter_set(st.nr + (a == A_UP ? 1 : -1));
            break;
        }
        if ((a == A_LEFT || a == A_RIGHT) && ats_on) { /* ATS: previous / next station (hold repeats slowly) */
            static Uint32 last_seek;
            Uint32 now = SDL_GetTicks();
            if (repeat && now - last_seek < 400) break;
            last_seek = now;
            ats_seek(a == A_RIGHT ? 1 : -1);
            break;
        }
        if (a == A_LEFT || a == A_RIGHT) { /* tune */
            user_tune_time = SDL_GetTicks(); /* auto-centre leaves the dial alone for a while */
            long long s = steps[st.step];
            long long f = st.freq;
            if (a == A_RIGHT) f = (f / s + 1) * s;
            else f = ((f + s - 1) / s - 1) * s;
            st.freq = f;
            apply_tune(0);
        } else if (a == A_UP) {
            if (st.step < NSTEPS - 1) st.step++;
        } else {
            if (st.step > 0) st.step--;
        }
        break;
    case A_L1:
    case A_R1:
        if (repeat) break;
        if (is_owrx()) { owrx_band_step(a == A_R1 ? 1 : -1); break; }
        { /* the next band above / below where the dial is now (not a stored band
           * number, which can be stale after tuning or a receiver's memory), and
           * no wrap-around from LW to 10 m or back: that was a jump across 28 MHz */
            int nb = -1;
            if (a == A_R1) {
                for (int i = 0; i < NBANDS; i++)
                    if (bands[i].hz > st.freq + 500) { nb = i; break; }
            } else {
                for (int i = NBANDS - 1; i >= 0; i--)
                    if (bands[i].hz < st.freq - 500) { nb = i; break; }
            }
            if (nb < 0) {
                show_toast(a == A_R1 ? "Highest band" : "Lowest band");
                break;
            }
            st.band = nb;
        }
        snprintf(band_label, sizeof band_label, "%s", bands[st.band].name);
        st.freq = bands[st.band].hz;
        if (st.automode) {
            st.mode = bands[st.band].mode;
            st.bwi = 0;
            /* the tuning step is never changed by a band switch (user preference) */
        }
        apply_tune(0); /* band inside the view: only the needle moves; outside: the view goes there */
        band_msg_time = SDL_GetTicks();
        break;
    case A_L2: if (!repeat) zoom_step(-1); break;
    case A_R2: if (!repeat) zoom_step(+1); break;
    /* A_SELECT (mute) acts on release, in set_pressed */
    case A_SELECT:
        if (!repeat && pressed[A_X]) { /* X + Select (X pressed first): big / normal captions */
            xy_combo = 1;
            sel_combo = 1;
            stt_size_toggle();
        } else if (!repeat && pressed[A_A]) { /* A + Select (A pressed first): auto scan */
            xy_combo = 1;
            sel_combo = 1;
            ats_toggle();
        }
        break;
    case A_START:
        /* Start acts on release (in set_pressed), so Start + X can be used */
        if (!repeat && pressed[A_X]) { /* X pressed first */
            xy_combo = 1;
            start_combo = 1;
            stereo_toggle();
        }
        break;
    case A_MENU:
        if (repeat) break;
        menu_reopen();
        break;
    }
}

static void set_pressed(int a, int down)
{
    if (down && !pressed[a]) {
        pressed[a] = 1;
        press_time[a] = repeat_time[a] = SDL_GetTicks();
        xy_main[a] = !menu_open && !browse_open_flag && !help_open && !gallery_open;
        if (a == A_SELECT) sel_screen = cur_screen();
        do_action(a, 0);
    } else if (!down && pressed[a]) {
        pressed[a] = 0;
        if (wake_hold) { /* wake gesture over once every button is up */
            int any = 0;
            for (int i = 0; i < A_COUNT; i++) any |= pressed[i];
            if (!any) wake_hold = 0;
        }
        if (a == A_SELECT) { /* Select alone acts on release, so Select + Menu / Start don't also trigger it */
            if (sel_combo) sel_combo = 0;
            else if (st.locked || screen_off) st.muted = !st.muted; /* mute stays usable while locked / dark */
            else if (sel_screen == cur_screen()) {
                if (sel_screen == 0) st.muted = !st.muted;
                else if (sel_screen == 1) browse_select();
            }
            return;
        }
        if (a == A_START) { /* radio screen: Start alone opens the menu (or a running decoder's settings) */
            if (start_combo) {
                if (!pressed[A_X]) start_combo = 0;
            } else if (xy_main[A_START] && !menu_open && !browse_open_flag && !help_open && !gallery_open &&
                       !st.locked && !screen_off && !wake_hold) {
                if (st.sstv) decoder_settings_open(PG_SSTV);
                else if (st.cwdec) decoder_settings_open(PG_CW);
                else menu_reopen();
            }
            return;
        }
        if (a == A_L2 || a == A_R2) { /* Favourites: L2 alone removes the highlighted one */
            if (fav_combo) {
                if (!pressed[A_L2] && !pressed[A_R2]) fav_combo = 0;
            } else if (a == A_L2 && menu_open && (menu_page == PG_FAVS || menu_page == PG_BT || menu_page == PG_STT) &&
                       !st.locked && !screen_off) {
                menu_item it[64];
                int n = build_menu(it);
                if (menu_sel < n && it[menu_sel].kind == MI_FAV) remove_favourite(it[menu_sel].arg);
                else if (menu_sel < n && it[menu_sel].kind == MI_BT_DEV) bt_forget(it[menu_sel].arg);
                else if (menu_sel < n && it[menu_sel].kind == MI_STT_LANG) stt_delete_item(it[menu_sel].arg);
            }
            return;
        }
        if ((a == A_X || a == A_Y || a == A_A || a == A_B) && xy_main[a] && !menu_open && !browse_open_flag &&
            !help_open) {
            if (xy_combo) {
                if (!pressed[A_X] && !pressed[A_Y] && !pressed[A_A] && !pressed[A_B]) xy_combo = 0;
            } else if (st.locked || screen_off) {
                /* ignored while locked or with the screen off */
            } else if (song_open && songpage_release(a)) {
                /* song page: X recognises, A details, B closes */
            } else if (a == A_X) {
                stt_toggle();
            } else if (a == A_Y) {
                automode_toggle();
            } else if (a == A_A) { /* filter width */
                st.bwi = (st.bwi + 1) % modes[st.mode].nbw;
                apply_tune(0);
            } else { /* B: mode */
                do st.mode = (st.mode + 1) % M_COUNT; while (!mode_ok(st.mode));
                st.bwi = 0;
                apply_tune(0);
            }
        }
    }
}

static void process_repeat(void)
{
    static const int rep[] = { A_LEFT, A_RIGHT, A_UP, A_DOWN, A_VOLUP, A_VOLDN };
    Uint32 now = SDL_GetTicks();
    for (unsigned i = 0; i < sizeof rep / sizeof rep[0]; i++) {
        int a = rep[i];
        if (!pressed[a]) continue;
        Uint32 held = now - press_time[a];
        Uint32 interval = held > 2500 ? 30 : 90;
        if (held > 350 && now - repeat_time[a] >= interval) {
            repeat_time[a] = now;
            do_action(a, 1);
        }
    }
}

static void handle_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_QUIT: /* also SIGTERM / SIGINT from the system (SDL turns them into SDL_QUIT) */
        fprintf(stderr, "[quit] the system asked the app to close (SDL_QUIT: SIGTERM/SIGINT or window close)\n");
        quit = 1;
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        if (e->key.repeat) break;
        int down = e->type == SDL_KEYDOWN, a = -1;
        switch (e->key.keysym.sym) {
        case SDLK_LEFT: a = A_LEFT; break;
        case SDLK_RIGHT: a = A_RIGHT; break;
        case SDLK_UP: a = A_UP; break;
        case SDLK_DOWN: a = A_DOWN; break;
        case SDLK_z: a = A_A; break;
        case SDLK_x: a = A_B; break;
        case SDLK_s: a = A_X; break;
        case SDLK_a: a = A_Y; break;
        case SDLK_q: a = A_L1; break;
        case SDLK_w: a = A_R1; break;
        case SDLK_1: a = A_L2; break;
        case SDLK_2: a = A_R2; break;
        case SDLK_BACKSPACE: case SDLK_RSHIFT: a = A_SELECT; break;
        case SDLK_RETURN: a = A_START; break;
        case SDLK_ESCAPE: a = A_MENU; break;
        case SDLK_MINUS: a = A_VOLDN; break;
        case SDLK_EQUALS: case SDLK_PLUS: a = A_VOLUP; break;
        }
        if (a >= 0) set_pressed(a, down);
        break;
    }
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYBUTTONUP: {
        int down = e->type == SDL_JOYBUTTONDOWN;
        if (down) fprintf(stderr, "joy button %d down\n", e->jbutton.button); /* log only, not shown */
        for (int a = A_A; a < A_COUNT; a++)
            if (btn_map[a] == e->jbutton.button) set_pressed(a, down);
        break;
    }
    case SDL_JOYHATMOTION: {
        int v = e->jhat.value;
        set_pressed(A_UP, (v & SDL_HAT_UP) != 0);
        set_pressed(A_DOWN, (v & SDL_HAT_DOWN) != 0);
        set_pressed(A_LEFT, (v & SDL_HAT_LEFT) != 0);
        set_pressed(A_RIGHT, (v & SDL_HAT_RIGHT) != 0);
        break;
    }
    case SDL_JOYAXISMOTION: {
        int v = e->jaxis.value;
        if (e->jaxis.axis == 0) {
            set_pressed(A_LEFT, v < -16000);
            set_pressed(A_RIGHT, v > 16000);
        } else if (e->jaxis.axis == 1) {
            set_pressed(A_UP, v < -16000);
            set_pressed(A_DOWN, v > 16000);
        }
        break;
    }
    }
}

/* ------------------------------------------------------------------ battery */

#include <dirent.h>

static char bat_dir[256];
static int bat_pct = -1, bat_charging;

static int read_sys(const char *dir, const char *name, char *out, size_t n)
{
    char p[300];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    char *nl = strpbrk(out, "\r\n");
    if (nl) *nl = 0;
    return 0;
}

static void battery_find(void)
{
    DIR *d = opendir("/sys/class/power_supply");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char dir[256], type[32];
        snprintf(dir, sizeof dir, "/sys/class/power_supply/%.200s", e->d_name);
        if (read_sys(dir, "type", type, sizeof type) == 0 && !strcmp(type, "Battery")) {
            snprintf(bat_dir, sizeof bat_dir, "%s", dir);
            fprintf(stderr, "battery: %s\n", bat_dir);
            break;
        }
    }
    closedir(d);
}

static void battery_update(void)
{
    static Uint32 last;
    Uint32 now = SDL_GetTicks();
    if (!bat_dir[0] || (last && now - last < 10000)) return;
    last = now;
    char v[32];
    if (read_sys(bat_dir, "capacity", v, sizeof v) == 0) bat_pct = atoi(v);
    if (read_sys(bat_dir, "status", v, sizeof v) == 0) bat_charging = !strcmp(v, "Charging") || !strcmp(v, "Full");
}

static void draw_battery(int right, int y)
{
    if (bat_pct < 0) return;
    char t[16];
    snprintf(t, sizeof t, "%d%%", bat_pct);
    int tw = text_w(t, 2);
    int bw = 28, bh = 14;
    int bx = right - bw - 3 - 6 - tw;
    uint32_t c = bat_charging ? C_ACCENT : bat_pct <= 15 ? C_BAD : bat_pct <= 30 ? C_WARN : C_GOOD;
    /* outline + terminal */
    fill(bx, y, bw, 1, C_DIM);
    fill(bx, y + bh - 1, bw, 1, C_DIM);
    fill(bx, y, 1, bh, C_DIM);
    fill(bx + bw - 1, y, 1, bh, C_DIM);
    fill(bx + bw, y + 4, 3, bh - 8, C_DIM);
    int lvl = (bw - 4) * (bat_pct > 100 ? 100 : bat_pct) / 100;
    fill(bx + 2, y + 2, lvl, bh - 4, c);
    if (bat_charging) { /* small lightning mark */
        fill(bx + bw / 2 - 1, y + 3, 2, 4, C_PANEL);
        fill(bx + bw / 2 - 3, y + 6, 6, 2, C_PANEL);
        fill(bx + bw / 2 + 1, y + 7, 2, 4, C_PANEL);
    }
    text(right - tw, y, 2, C_TEXT, t);
}

/* Bluetooth output battery, under the handheld's battery: AirPods from their own
 * protocol (L / R), speakers and other headsets from BlueZ ("Battery Percentage",
 * when the device reports it). Re-read every 60 s. */
static void draw_bt_battery(int right, int y)
{
    static nc_state ns;
    static Uint32 last_get, last_req;
    Uint32 now = SDL_GetTicks();
    if (!last_get || now - last_get > 500) {
        nc_get(&ns);
        last_get = now;
        if (getenv("SDR_FAKE_BTBAT")) { /* dev aid: PC screenshot */
            snprintf(ns.audio_mac, sizeof ns.audio_mac, "00:11:22:33:44:55");
            ns.audio_battery = atoi(getenv("SDR_FAKE_BTBAT"));
            ns.audio_airpods = 0;
        }
    }
    if (!BT_ENABLED || !ns.audio_mac[0]) return;
    char t[24] = "";
    int low = -1;
    ap_state a;
    ap_get(&a);
    if (ns.audio_airpods && a.linked && !strcasecmp(a.mac, ns.audio_mac) && (a.left >= 0 || a.right >= 0)) {
        if (a.left >= 0 && a.right >= 0 && a.left != a.right) snprintf(t, sizeof t, "L%d R%d", a.left, a.right);
        else snprintf(t, sizeof t, "%d%%", a.left >= 0 ? a.left : a.right);
        low = a.left >= 0 && (a.right < 0 || a.left < a.right) ? a.left : a.right;
    } else {
        if (!last_req || now - last_req > 60000) { /* ask BlueZ again now and then */
            last_req = now;
            nc_request(NC_BT_BATTERY, ns.audio_mac);
        }
        if (ns.audio_battery >= 0) { snprintf(t, sizeof t, "%d%%", ns.audio_battery); low = ns.audio_battery; }
    }
    if (!t[0]) return;
    uint32_t c = low >= 0 && low <= 20 ? C_BAD : C_TEXT, ic = C_ACCENT;
    int sc = strlen(t) > 4 ? 1 : 2; /* "L80 R75" small so it never reaches STEP */
    int tw = text_w(t, sc), x = right - tw;
    text(x, sc == 1 ? y + 4 : y, sc, c, t);
    x -= 16;
    if (ns.audio_airpods) { /* two earbuds */
        for (int s = 0; s < 2; s++) {
            int bx = x + s * 7;
            fill(bx, y, 5, 5, ic);
            fill(bx + (s ? 3 : 0), y + 4, 2, 9, ic);
        }
    } else { /* speaker box with a cone */
        fill(x, y, 11, 14, ic);
        fill(x + 2, y + 2, 7, 1, C_PANEL);
        fill(x + 3, y + 5, 5, 6, C_PANEL);
        fill(x + 5, y + 7, 1, 2, ic);
    }
}

/* ------------------------------------------------------------------ screen power */

/* Select + B turns the display off while the radio keeps playing. The
 * backlight is what uses the power, so it is switched off with every method
 * this kernel may offer (each one that works is logged to log.txt):
 *   1. /sys/class/backlight/<dev>/brightness (+ bl_power)
 *   2. Allwinner /dev/disp brightness ioctls (sunxi disp2: GET 0x103, SET 0x102)
 *   3. framebuffer blanking (FBIOBLANK)
 * Drawing also stops, which saves CPU. The backlight is always restored on exit. */

#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>

#ifdef RG35XX
static struct { char dir[200]; int saved; } bl_sys[4];
static int bl_nsys = -1;          /* -1 = not scanned yet */
static unsigned long disp_saved;  /* /dev/disp brightness before switching off */

static int sys_write_int(const char *dir, const char *name, int v)
{
    char p[300], b[16];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    int fd = open(p, O_WRONLY);
    if (fd < 0) return -1;
    int l = snprintf(b, sizeof b, "%d\n", v);
    int ok = write(fd, b, (size_t)l) == l;
    close(fd);
    return ok ? 0 : -1;
}
#endif

static void backlight_set(int on)
{
#ifdef RG35XX
    if (bl_nsys < 0) { /* find the backlight devices once */
        bl_nsys = 0;
        DIR *d = opendir("/sys/class/backlight");
        struct dirent *e;
        while (d && (e = readdir(d)) && bl_nsys < 4) {
            if (e->d_name[0] == '.') continue;
            snprintf(bl_sys[bl_nsys].dir, sizeof bl_sys[0].dir, "/sys/class/backlight/%.150s", e->d_name);
            bl_sys[bl_nsys++].saved = -1;
        }
        if (d) closedir(d);
    }
    for (int i = 0; i < bl_nsys; i++) {
        char v[32];
        if (!on && read_sys(bl_sys[i].dir, "brightness", v, sizeof v) == 0) bl_sys[i].saved = atoi(v);
        int val = on ? bl_sys[i].saved : 0;
        if (on && val <= 0 && read_sys(bl_sys[i].dir, "max_brightness", v, sizeof v) == 0) val = atoi(v) / 2;
        int r1 = val >= 0 ? sys_write_int(bl_sys[i].dir, "brightness", val) : -1;
        int r2 = sys_write_int(bl_sys[i].dir, "bl_power", on ? 0 : 4);
        fprintf(stderr, "screen: %s brightness=%d %s, bl_power %s\n", bl_sys[i].dir, val, r1 ? "failed" : "ok",
                r2 ? "failed" : "ok");
    }
    int fd = open("/dev/disp", O_RDWR);
    if (fd >= 0) {
        unsigned long args[4] = { 0, 0, 0, 0 }; /* screen 0 */
        if (!on) {
            int cur = ioctl(fd, 0x103, args); /* DISP_LCD_GET_BRIGHTNESS */
            if (cur > 0 && cur <= 255) disp_saved = (unsigned long)cur;
        }
        args[1] = on ? (disp_saved ? disp_saved : 128) : 0;
        int r = ioctl(fd, 0x102, args); /* DISP_LCD_SET_BRIGHTNESS */
        fprintf(stderr, "screen: /dev/disp brightness=%lu %s\n", args[1], r < 0 ? "failed" : "ok");
        close(fd);
    }
    fd = open("/dev/fb0", O_RDWR);
    if (fd >= 0) {
        int r = ioctl(fd, FBIOBLANK, on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN);
        fprintf(stderr, "screen: fb0 %s %s\n", on ? "unblank" : "blank", r < 0 ? "failed" : "ok");
        close(fd);
    }
#else
    fprintf(stderr, "screen: %s (PC build: backlight not touched)\n", on ? "on" : "off");
#endif
}

static void screen_restore_on_exit(void)
{
    if (screen_off) {
        screen_off = 0;
        backlight_set(1);
    }
}

static void screen_fatal_signal(int sig)
{
    screen_restore_on_exit(); /* never leave the device with a dark screen */
    signal(sig, SIG_DFL);
    raise(sig);
}

static void screen_set(int on)
{
    if (on == !screen_off) return;
    static int hooks;
    if (!hooks) {
        hooks = 1;
        atexit(screen_restore_on_exit);
        signal(SIGSEGV, screen_fatal_signal);
        signal(SIGABRT, screen_fatal_signal);
        signal(SIGTERM, screen_fatal_signal);
        signal(SIGINT, screen_fatal_signal);
    }
    screen_off = !on;
    menu_close(); /* nothing invisible left open to press into (Menu reopens it) */
    backlight_set(on);
    if (on) show_toast(st.locked ? "Screen on - buttons still LOCKED" : "Screen on - SELECT + B turns it off");
}

/* ------------------------------------------------------------------ screen */

/* 14 x 18 padlock icon, top-left at (x, y) */
static void draw_padlock(int x, int y, uint32_t c, uint32_t bg)
{
    fill(x + 3, y, 8, 2, c);      /* shackle */
    fill(x + 2, y + 1, 2, 7, c);
    fill(x + 10, y + 1, 2, 7, c);
    fill(x, y + 8, 14, 10, c);    /* body */
    fill(x + 6, y + 11, 2, 4, bg); /* keyhole */
}

/* 14 x 18 stopwatch: crown on top, round face with a hand (sleep timer) */
static void draw_stopwatch(int x, int y, uint32_t c)
{
    fill(x + 5, y, 4, 2, c);         /* crown */
    fill(x + 6, y + 2, 2, 2, c);
    int cx = x + 7, cy = y + 11;     /* face, radius ~6.5 */
    for (int dy = -7; dy <= 7; dy++)
        for (int dx = -7; dx <= 7; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 >= 30 && d2 <= 49) fill(cx + dx, cy + dy, 1, 1, c);
        }
    fill(cx, cy - 4, 1, 5, c);       /* hand to 12 */
    fill(cx, cy, 3, 1, c);           /* and to 3 */
}

/* LW/MW (below the 160 m band) reads in kHz like on any broadcast radio:
 * "1215.000 KHZ"; everything above in MHz: "14.230.000 MHZ". The last three
 * digits are Hz either way, so the step underline still lines up. */
static int freq_in_khz(long long hz) { return hz < 1800000; }

static void fmt_freq(long long hz, char *out, size_t n)
{
    long long mhz = hz / 1000000, khz = (hz / 1000) % 1000, h = hz % 1000;
    if (freq_in_khz(hz)) snprintf(out, n, "%lld.%03lld", hz / 1000, h);
    else snprintf(out, n, "%lld.%03lld.%03lld", mhz, khz, h);
}

/* S-meter scale: dBm -> position in segments (S0 = 0, S9 = 27, S9+60 = 45). */
static float meter_seg(float dbm)
{
    float s = dbm <= -73 ? (dbm + 127) / 6.0f * 3 : 27 + (dbm + 73) / 10.0f * 3;
    return s < 0 ? 0 : s > 45 ? 45 : s;
}

/* a + (b - a) * t/255, per channel */
static uint32_t mix_colour(uint32_t a, uint32_t b, int t)
{
    uint32_t out = 0xFF000000u;
    for (int sh = 0; sh <= 16; sh += 8) {
        int ca = (a >> sh) & 255, cb = (b >> sh) & 255;
        out |= (uint32_t)(ca + (cb - ca) * t / 255) << sh;
    }
    return out;
}

/* Lit segment colour: cyan -> green -> yellow-green up to S9, then yellow -> orange -> red. */
static uint32_t meter_colour(int i, int s9, int n)
{
    if (i < s9) {
        int t = i * 510 / (s9 - 1); /* 0..510 */
        return t <= 255 ? mix_colour(0xFF22D3EEu, 0xFF4ADE80u, t) : mix_colour(0xFF4ADE80u, 0xFFC8F55Au, t - 255);
    }
    int t = (i - s9) * 510 / (n - s9 - 1);
    return t <= 255 ? mix_colour(0xFFFFD23Fu, 0xFFFF8A30u, t) : mix_colour(0xFFFF8A30u, 0xFFFF4A4Au, t - 255);
}

static void draw_header(void)
{
    fill(0, 0, W, HDR_H, C_PANEL);

    char f[32];
    fmt_freq(st.freq, f, sizeof f);
    const char *unit = freq_in_khz(st.freq) ? FONT_k "H" FONT_z : "MH" FONT_z;
    /* frequency + unit must end at the S-meter's right edge (frame at x 279):
     * long frequencies (135.575.000) get smaller digits, centred on the same
     * middle line so nothing else moves */
    /* digits start where the meter's segments start (x 8) and the unit ends where
     * they end, so the block lines up with the bar under it */
    const int FREQ_RIGHT = 8 + 45 * 6 - 1; /* = right edge of the last S-meter segment */
    /* tries, until it fits: full size, full size with narrow dots, then smaller */
    int sc = 4, x0 = 8, narrow = 0, len = (int)strlen(f), fw = 0;
    for (;;) {
        fw = 0;
        for (int i = 0; i < len; i++) fw += f[i] == '.' && narrow ? 3 * sc : 6 * sc;
        fw -= sc;
        if (x0 + fw + 8 + text_w(unit, 2) <= FREQ_RIGHT || sc == 2) break;
        if (!narrow) narrow = 1;
        else { sc--; narrow = 0; }
    }
    int y0 = 6 + (7 * 4 - 7 * sc) / 2;
    /* justify: spread the spare width over the gaps between the characters
     * (at most 2 * sc each) so digits + unit span the meter end to end */
    int spare = FREQ_RIGHT - text_w(unit, 2) - 8 - (x0 + fw);
    int gaps = len > 1 ? len - 1 : 1;
    if (spare < 0) spare = 0;
    if (spare > gaps * 2 * sc) spare = gaps * 2 * sc;
    int cx[32];
    {
        int x = x0;
        char one[2] = { 0, 0 };
        for (int i = 0; i < len; i++) {
            if (i) x += spare * i / gaps - spare * (i - 1) / gaps;
            cx[i] = x;
            if (f[i] == '.' && narrow) {
                fill(x + sc, y0 + 6 * sc, sc, sc, C_FREQ); /* dot in a half-width cell */
                x += 3 * sc;
            } else {
                one[0] = f[i];
                text(x, y0, sc, C_FREQ, one);
                x += 6 * sc;
            }
        }
    }
    /* underline the digit that the current step changes */
    int decade = (int)floor(log10((double)steps[st.step]) + 1e-9);
    int seen = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (f[i] == '.') continue;
        seen++;
        if (seen == decade) {
            fill(cx[i], y0 + 7 * sc + 2, 5 * sc, 3, C_ACCENT);
            break;
        }
    }
    int fx = FREQ_RIGHT - text_w(unit, 2); /* unit right-aligned to the meter */
    text(fx, y0 + 7 * sc - 14, 2, C_DIM, unit);
    { /* between the frequency and the mode: padlock (buttons locked), then the
       * sleep timer (stopwatch + minutes left) */
        /* the group is centred in the gap between "MHZ" and the mode, and each
         * part is centred on the frequency digits' middle line (y 20) */
        const int GAP = 6, cy = 20;
        int left = sleep_left_ms(), tsc = 2;
        char m[12] = "";
        if (sleep_min) snprintf(m, sizeof m, "%d", (left + 59999) / 60000);
        int x0g = fx + text_w(unit, 2) + 4, x1g = 368; /* free space */
        int wl = st.locked ? 14 : 0;
        int wt = sleep_min ? 14 + 3 + text_w(m, tsc) : 0;
        int wg = wl + wt + (wl && wt ? GAP : 0);
        if (wg > x1g - x0g && sleep_min) { /* very long frequency: small digits */
            tsc = 1;
            wt = 14 + 3 + text_w(m, tsc);
            wg = wl + wt + (wl && wt ? GAP : 0);
        }
        int lx = x0g + (x1g - x0g - wg) / 2;
        if (lx < x0g) lx = x0g;
        if (st.locked) {
            draw_padlock(lx, cy - 9, C_BAD, C_PANEL); /* 18 px tall */
            lx += wl + GAP;
        }
        if (sleep_min) {
            uint32_t tc = left <= 5 * 60000 ? C_WARN : C_ACCENT;
            draw_stopwatch(lx, cy - 10, tc);          /* 19 px tall, face centred at +11 */
            text(lx + 17, cy - 7 * tsc / 2 + 1, tsc, tc, m);
        }
    }

    /* mode / bandwidth / step block */
    char buf[64];
    int bw = modes[st.mode].bw[st.bwi];
    /* mode (big) with bandwidth and step under it; battery in the top-right corner */
    text(372, 6, 3, C_ACCENT, modes[st.mode].name);
    /* row under the mode (x 373..436): AUTO, ATS badge, STR badge. When all three
     * don't fit, the grey (off) ATS badge goes first, then AUTO. */
    int show_str = st.mode == M_WFM && is_owrx() && stereo_seen;
    int show_ats = 1, show_auto = st.automode;
    if (show_str && show_auto && !ats_on) show_ats = 0;
    else if (show_str && show_auto && ats_on) show_auto = 0;
    int rx = 373;
    if (show_auto) { text(rx, 30, 1, C_GOOD, "AUTO"); rx += 30; }
    if (show_ats) { ats_draw_badge(rx, 28); rx += 27; }
    if (show_str) {
        /* STR: this station broadcasts stereo. Filled green = playing stereo,
         * outlined = stereo station played as mono (Start + X switches). */
        int bx = rx, by = 28, bw = 23, bh = 11;
        if (st.stereo) {
            fill(bx, by, bw, bh, C_GOOD);
            text(bx + 3, by + 2, 1, C_PANEL, "STR");
        } else {
            fill(bx, by, bw, 1, C_GOOD);
            fill(bx, by + bh - 1, bw, 1, C_GOOD);
            fill(bx, by, 1, bh, C_GOOD);
            fill(bx + bw - 1, by, 1, bh, C_GOOD);
            text(bx + 3, by + 2, 1, C_GOOD, "STR");
        }
    }
    char sbuf[32];
    if (bw >= 1000) snprintf(buf, sizeof buf, "BW %.1fK", bw / 1000.0);
    else snprintf(buf, sizeof buf, "BW %d", bw);
    int s = steps[st.step];
    if (s >= 1000000) snprintf(sbuf, sizeof sbuf, "STEP %dM", s / 1000000);
    else if (s >= 1000) snprintf(sbuf, sizeof sbuf, "STEP %dK", s / 1000);
    else snprintf(sbuf, sizeof sbuf, "STEP %d", s);
    { /* BW + STEP grouped in a frame (same colour as the S-meter's); fixed width
       * for up to 8 characters, wider only for the longest values */
        int tw = text_w("STEP 10K", 2), w1 = text_w(buf, 2), w2 = text_w(sbuf, 2);
        if (w1 > tw) tw = w1;
        if (w2 > tw) tw = w2;
        int fx0 = 435, fy0 = 5, fw = tw + 10, fh = 41;
        uint32_t fc = 0xFF46557Eu;
        fill(fx0, fy0, fw, 1, fc);
        fill(fx0, fy0 + fh - 1, fw, 1, fc);
        fill(fx0, fy0, 1, fh, fc);
        fill(fx0 + fw - 1, fy0, 1, fh, fc);
    }
    text(440, 10, 2, C_GOOD, buf);
    /* orange while ATS is on: Left/Right jump between stations, the step is not used */
    text(440, 28, 2, ats_on ? C_WARN : C_GOOD, sbuf);
    draw_battery(W - 6, 6);
    draw_bt_battery(W - 6, 28);

    /* S-meter: segmented LED bar. 45 segments: S0..S9 = 27 (3 per S-unit, 2 dB
     * each), S9..S9+60 = 18 (3 per 10 dB). Lit segments shade cyan -> green ->
     * yellow up to S9, then yellow -> orange -> red; unlit ones stay faintly
     * visible. Falls back smoothly; a white peak-hold segment stays 1.5 s. */
    float dbm = r_smeter();
    enum { NSEG = 45, SEG_S9 = 27, PITCH = 6, SEGW = 5 };
    int mx = 8, my = 46, by = 43, mh = 10, mw = NSEG * PITCH - 1;
    float seg = meter_seg(dbm);
    {
        static float shown, peak;
        static Uint32 last_t, peak_t;
        Uint32 now = SDL_GetTicks();
        float dt = last_t ? (now - last_t) / 1000.0f : 0;
        last_t = now;
        shown -= dt * 25; /* falls ~25 segments/s, rises at once */
        if (seg > shown) shown = seg;
        if (shown >= peak) { peak = shown; peak_t = now; }
        else if (now - peak_t > 1500) peak -= dt * 15;
        if (peak < shown) peak = shown;
        seg = shown;
        int lit = (int)(seg + 0.5f), pk = (int)(peak + 0.5f) - 1;
        fill(mx - 2, by - 2, mw + 4, mh + 4, 0xFF46557Eu); /* frame */
        fill(mx - 1, by - 1, mw + 2, mh + 2, 0xFF141A2Au);
        for (int i = 0; i < NSEG; i++) {
            uint32_t c;
            if (i == pk && pk >= lit) c = 0xFFF4FCE7u;
            else if (i < lit) c = meter_colour(i, SEG_S9, NSEG);
            else c = 0xFF262F48u;
            int x = mx + i * PITCH;
            fill(x, by, SEGW, mh, c);
            fill(x + 1, by + 1, 1, mh - 2, mix_colour(c, 0xFFFFFFFFu, i < lit || i == pk ? 90 : 20)); /* sheen */
        }
    }
    /* scale under the bar */
    static const char *sl[] = { "1", "3", "5", "7", "9", "+20", "+40", "+60" };
    static const int ss[] = { 3, 9, 15, 21, 27, 33, 39, 45 };
    for (int i = 0; i < 8; i++) {
        int cx = mx + ss[i] * PITCH - PITCH / 2 - 1;
        int tw = text_w(sl[i], 1);
        int tx = i == 7 ? mx + mw - tw : cx - tw / 2;
        text(tx, by + mh + 3, 1, i < 5 ? C_DIM : 0xFFFF8A60u, sl[i]);
    }
    if (dbm <= -73) {
        int su = (int)((dbm + 127) / 6);
        if (su < 0) su = 0;
        snprintf(buf, sizeof buf, "S%d", su);
    } else {
        snprintf(buf, sizeof buf, "S9+%d", (int)(dbm + 73));
    }
    char dbuf[16];
    snprintf(dbuf, sizeof dbuf, "%.0f" FONT_d "B" FONT_m, dbm);
    { /* 1.75x, smoothed, on the bar's middle line, centred between the meter and
       * the BW / STEP frame: the S level ends just left of the centre point and
       * dBm starts just right of it, so the pair stays centred and the point
       * never moves while the numbers change. */
        /* dBm is centred under the mode name (user); the S level is centred in
         * the space between the meter and the widest dBm reading */
        const int NUM = 7, DEN = 4, th = (7 * NUM + DEN - 1) / DEN;
        int left = mx - 2 + mw + 4; /* meter frame */
        int mcx = 372 + text_w(modes[st.mode].name, 3) / 2; /* mode name's middle */
        int wmax_d = text_aa_w("-127" FONT_d "B" FONT_m, NUM, DEN);
        int dslot = mcx - wmax_d / 2; /* left end of the widest dBm reading */
        int ty = by + mh / 2 - th / 2;
        int ws = text_aa_w(buf, NUM, DEN), wd = text_aa_w(dbuf, NUM, DEN);
        text_aa(left + (dslot - left - ws) / 2, ty, NUM, DEN, C_TEXT, C_PANEL, buf);
        text_aa(mcx - wd / 2, ty, NUM, DEN, C_TEXT, C_PANEL, dbuf);
    }

    /* squelch: threshold marker on the meter and state on the right */
    int active = sql_active();
    if (active) { /* orange line at the squelch level */
        int tx = mx + (int)(meter_seg(sql_db[st.sql]) * PITCH) - 1;
        fill(tx - 1, by - 4, 2, mh + 8, C_WARN);
    }
    int closed = active && (is_owrx() ? dbm < sql_db[st.sql] : sql_closed);
    /* dim when off, or when set but the mode doesn't use it (CW, NFM, ...) */
    snprintf(buf, sizeof buf, "SQL %d", st.sql);
    /* row order (user): SQL (column of BW / STEP), NR, STT (right edge);
     * fixed slots so nothing shifts when the numbers change */
    int sqx = 440;
    text(sqx, my + 2, 2, !active ? C_DIM : closed ? C_WARN : C_GOOD, buf);
    /* noise filter level, left of the squelch (green when on) */
    char nb[16];
    snprintf(nb, sizeof nb, "NR %d", st.nr);
    int nrx = sqx + text_w("SQL 15", 2) + 14;
    text(nrx, my + 2, 2, st.nr ? C_GOOD : C_DIM, nb);
    /* speech to text, left of the noise filter (only while captions are on):
     * orange = listening (no words), green = hearing words (held 1.5 s so it
     * doesn't flicker between words), blinking orange = loading, red = failed */
    if (st.stt) {
        static Uint32 words_at;
        int ss = stt_state(NULL, 0);
        char pt[8];
        stt_text(NULL, 0, pt, sizeof pt);
        Uint32 now = SDL_GetTicks();
        if (pt[0]) words_at = now ? now : 1;
        int hearing = words_at && now - words_at < 1500;
        uint32_t c = ss == STT_FAILED ? C_BAD : ss == STT_LOADING ? ((now / 400) % 2 ? C_WARN : C_DIM)
                     : hearing ? C_GOOD : C_WARN;
        text(W - 8 - text_w("STT", 2), my + 2, 2, c, "STT"); /* right end of the row */
    }
}

static double nice_step(double span)
{
    double raw = span / 6, p = pow(10, floor(log10(raw)));
    double m = raw / p;
    return (m < 1.5 ? 1 : m < 3.5 ? 2 : m < 7.5 ? 5 : 10) * p;
}

static int freq_to_x(double khz) { return (int)lround((khz - disp_start) / disp_span * W); }

#include "ats.inc"

static void draw_spectrum(void)
{
    fill(0, SCALE_Y, W, SCALE_H, C_BG);
    fill(0, SPEC_Y, W, SPEC_H, C_BG);
    if (disp_span <= 0) {
        static Uint32 connected_since;
        const char *m = "WAITING FOR SPECTRUM";
        if (r_status(NULL, 0) == KIWI_CONNECTED) {
            if (!connected_since) connected_since = SDL_GetTicks();
            if (SDL_GetTicks() - connected_since > 6000) {
                const char *m2 = "(ALL WATERFALL SLOTS IN USE - AUDIO STILL WORKS)";
                text(W / 2 - text_w(m2, 1) / 2, SPEC_Y + SPEC_H / 2 + 14, 1, C_DIM, m2);
                m = "NO WATERFALL ON THIS RECEIVER";
            }
        } else {
            connected_since = 0;
        }
        text(W / 2 - text_w(m, 2) / 2, SPEC_Y + SPEC_H / 2 - 7, 2, C_DIM, m);
        return;
    }

    double gs = nice_step(disp_span);
    for (double g = ceil(disp_start / gs) * gs; g <= disp_start + disp_span; g += gs) {
        int x = freq_to_x(g);
        fill(x, SPEC_Y, 1, SPEC_H, C_GRID);
        char lb[24];
        if (gs >= 1) snprintf(lb, sizeof lb, "%.0f", g);
        else snprintf(lb, sizeof lb, "%.1f", g);
        int tw = text_w(lb, 1);
        if (x - tw / 2 > 0 && x + tw / 2 < W) text(x - tw / 2, SCALE_Y + 4, 1, C_DIM, lb);
    }

    float lo = floor_db - 10, hi = floor_db + 70;
    for (int i = 1; i < 4; i++) fill(0, SPEC_Y + SPEC_H * i / 4, W, 1, C_GRID);

    /* passband */
    int plo, phi;
    passband(st.mode, st.bwi, &plo, &phi);
    double fk = st.freq / 1000.0;
    double pb0 = fk + plo / 1000.0, pb1 = fk + phi / 1000.0;
    if (st.mode == M_CW) { pb0 -= (plo + phi) / 2000.0; pb1 -= (plo + phi) / 2000.0; }
    int x0 = freq_to_x(pb0), x1 = freq_to_x(pb1);
    if (x1 - x0 < 2) { x0--; x1++; }
    tint(x0, SPEC_Y, x1 - x0, SPEC_H, C_ACCENT, 50);

    if (spec_valid) {
        int prev = -1;
        for (int x = 0; x < W; x++) {
            float v = (spec[x] - lo) / (hi - lo);
            if (v < 0) v = 0;
            if (v > 1) v = 1;
            int y = SPEC_Y + SPEC_H - 1 - (int)(v * (SPEC_H - 1));
            fill(x, y, 1, SPEC_Y + SPEC_H - y, 0xFF123A4Au);
            if (prev >= 0) {
                int a = prev < y ? prev : y, b = prev < y ? y : prev;
                fill(x, a, 1, b - a + 1, C_SPEC);
            } else {
                fill(x, y, 1, 1, C_SPEC);
            }
            prev = y;
        }
    }

    ats_draw_marks();
    int mx = freq_to_x(fk);
    fill(mx, SPEC_Y, 1, SPEC_H, C_MARK);
    fill(mx - 3, SCALE_Y + SCALE_H - 3, 7, 3, C_MARK);
}

static void draw_waterfall(void)
{
    for (int y = 0; y < WF_H; y++)
        memcpy(fb + (WF_Y + y) * W, wf_pix[(wf_top + y) % WF_H], W * 4);
    if (disp_span > 0) {
        int mx = freq_to_x(st.freq / 1000.0);
        for (int y = 0; y < WF_H; y += 6) fill(mx, WF_Y + y, 1, 3, C_MARK);
    }
}

/* ---- captions (speech to text) ----
 * Drawn with GNU Unifont (stt/unifont.bin, made by tools/make_unifont.py) so
 * every language's letters show: 8x16 / 16x16 pixel glyphs, doubled for big
 * captions. They sit at the bottom of the waterfall, above the status bar. */

static uint8_t *uf_data;
static const uint16_t *uf_index, *uf_glyph;
static const uint8_t *uf_wide;
static int uf_tried;

static int uf_load(void)
{
    if (uf_data) return 1;
    if (uf_tried) return 0;
    uf_tried = 1;
    FILE *f = fopen("stt/unifont.bin", "rb");
    if (!f) { fprintf(stderr, "[stt] stt/unifont.bin missing - captions use the small font\n"); return 0; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    const long hdr = 4 + 65536 * 2 + 8192;
    uint8_t *d = sz > hdr ? malloc((size_t)sz) : NULL;
    if (!d || fread(d, 1, (size_t)sz, f) != (size_t)sz || memcmp(d, "UFN1", 4)) {
        free(d);
        fclose(f);
        return 0;
    }
    fclose(f);
    uf_data = d;
    uf_index = (const uint16_t *)(d + 4);
    uf_wide = d + 4 + 65536 * 2;
    uf_glyph = (const uint16_t *)(d + hdr);
    return 1;
}

/* next code point of a UTF-8 string (bad bytes come out as '?') */
static uint32_t utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = s[0];
    int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (n < 0) { *ps += 1; return '?'; }
    if (n) c &= 0x3F >> n;
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *ps += i; return '?'; }
        c = c << 6 | (s[i] & 0x3F);
    }
    *ps += n + 1;
    return c;
}

/* width in pixels at scale 1 (0 = zero-width combining mark) */
static int uf_w(uint32_t cp)
{
    if (!uf_data) return 6;
    if (cp > 0xFFFF || uf_index[cp] == 0xFFFF) cp = '?';
    /* combining marks (accents, Arabic vowel marks, Indic vowel signs) are drawn
     * over the letter before them - a rough stand-in for real text shaping */
    int o = (int)(cp & 0x7F);
    if ((cp >= 0x300 && cp < 0x370) || (cp >= 0x64B && cp <= 0x65F) || cp == 0x670 ||
        (cp >= 0x900 && cp < 0xD80 && (o <= 2 || o == 0x3C || (o >= 0x41 && o <= 0x48) || o == 0x4D ||
                                       (o >= 0x51 && o <= 0x57) || o == 0x62 || o == 0x63)))
        return 0;
    return uf_wide[cp >> 3] & (1 << (cp & 7)) ? 16 : 8;
}

/* hs = scale in halves: 2 = 1x, 3 = 1.5x, 4 = 2x (nearest-neighbour) */
static void uf_draw(int x, int y, int hs, uint32_t col, uint32_t cp)
{
    if (!uf_data) {
        int sc = hs / 2;
        char s[2] = { cp < 128 ? (char)toupper((int)cp) : '?', 0 };
        text(x, y + 4 * sc, sc, col, s);
        return;
    }
    if (cp > 0xFFFF || uf_index[cp] == 0xFFFF) cp = '?';
    const uint16_t *g = uf_glyph + (size_t)uf_index[cp] * 16;
    int w = uf_wide[cp >> 3] & (1 << (cp & 7)) ? 16 : 8;
    int adv = uf_w(cp);
    if (adv == 0) x -= 8 * hs / 2; /* combining: drawn over the previous letter */
    if (hs & 1) {
        /* odd half-steps (1.5x): smooth the edges instead of making some font
         * pixels 1 and others 2 wide. Each font pixel = hs x hs sub-pixels, each
         * screen pixel = 2 x 2 sub-pixels; colour by coverage over the black
         * caption background. */
        int ow = w * hs / 2, oh = 16 * hs / 2;
        for (int oy = 0; oy < oh; oy++)
            for (int ox = 0; ox < ow; ox++) {
                int cov = 0;
                for (int sy = 2 * oy; sy < 2 * oy + 2; sy++)
                    for (int sx = 2 * ox; sx < 2 * ox + 2; sx++) {
                        int r = sy / hs, b = sx / hs;
                        if (r < 16 && b < w && (g[r] & (0x8000 >> b))) cov++;
                    }
                if (cov) fill(x + ox, y + oy, 1, 1, cov == 4 ? col : mix_colour(0xFF000000u, col, cov * 255 / 4));
            }
        return;
    }
    for (int r = 0; r < 16; r++) {
        uint16_t bits = g[r];
        if (!bits) continue;
        int py = y + r * hs / 2, ph = (r + 1) * hs / 2 - r * hs / 2;
        for (int b = 0; b < w; b++)
            if (bits & (0x8000 >> b)) {
                int px = x + b * hs / 2, pw = (b + 1) * hs / 2 - b * hs / 2;
                fill(px, py, pw, ph, col);
            }
    }
}

static int uf_word_w(const char *s, int len)
{
    int w = 0;
    const char *e = s + len;
    while (s < e) w += uf_w(utf8_next(&s));
    return w;
}

static void draw_captions(void)
{
    static char done[1200], part[400];
    static unsigned seq = ~0u;
    static Uint32 changed;
    unsigned sq = stt_text(done, sizeof done, part, sizeof part);
    Uint32 now = SDL_GetTicks();
    if (sq != seq) { seq = sq; changed = now; }
    char msg[96];
    int ss = stt_state(msg, sizeof msg);
    int li = stt_cur_lang();
    const stt_lang *L = stt_lang_at(li);
    uf_load();

    /* normal: 1.5x text, up to the lower half of the waterfall (4 lines);
     * big (Select + X): the whole waterfall is the caption screen, 2x text */
    const int big = st.stt_large;
    const int hs = big ? 4 : 3, lh = 17 * hs / 2 + 3, maxw = W - 20;
    const int NL = big ? (WF_H - 12) / lh : (WF_H / 2) / lh;
    if (big) fill(0, WF_Y, W, BAR_Y - WF_Y, 0xFF000000u);
    /* status instead of captions while loading / after a failure */
    if (ss == STT_LOADING || ss == STT_FAILED) {
        char m[160];
        if (ss == STT_LOADING) snprintf(m, sizeof m, "LOADING %s SPEECH MODEL...", L ? L->name : "");
        else snprintf(m, sizeof m, "CAPTIONS: %s", msg);
        for (char *p = m; *p; p++) *p = (char)toupper((unsigned char)*p);
        int y = BAR_Y - 22;
        fill(0, y - 4, W, BAR_Y - y + 4, 0xFF000000u);
        text(10, y + 3, 1, ss == STT_FAILED ? C_BAD : C_WARN, m);
        return;
    }
    int quiet = (!done[0] && !part[0]) || (!part[0] && now - changed > 20000); /* 20 s: captions go away */
    if (quiet) {
        /* nothing heard: say so, so it's clear captions are on and waiting for speech */
        char m[96];
        snprintf(m, sizeof m, "LISTENING FOR SPEECH%s", sql_active() ? "   (SQUELCH IS ON)" : "");
        if (big) text(W / 2 - text_w(m, 2) / 2, WF_Y + WF_H / 2 - 7, 2, C_DIM, m);
        else {
            fill(0, BAR_Y - 18, text_w(m, 1) + 16, 18, 0xFF000000u);
            text(8, BAR_Y - 13, 1, C_DIM, m);
        }
        return;
    }

    /* words of the finished text, then the words being heard (other colour) */
    struct { const char *s; int len, w, partial; } wd[400];
    int nw = 0;
    for (int pass = 0; pass < 2; pass++) {
        const char *p = pass ? part : done;
        while (*p && nw < 400) {
            while (*p == ' ') p++;
            if (!*p) break;
            const char *b = p;
            while (*p && *p != ' ') p++;
            wd[nw].s = b;
            wd[nw].len = (int)(p - b);
            wd[nw].w = uf_word_w(b, wd[nw].len) * hs / 2;
            wd[nw].partial = pass;
            nw++;
        }
    }
    if (!nw) return;
    /* word-wrap into lines (a word wider than a line gets a line of its own and is cut) */
    int line_of[400], nlines = 0, lw = 0;
    const int space = 3 * hs;
    for (int i = 0; i < nw; i++) {
        if (i == 0) { line_of[i] = 0; lw = wd[i].w; nlines = 1; continue; }
        if (lw + space + wd[i].w > maxw) { nlines++; lw = wd[i].w; }
        else lw += space + wd[i].w;
        line_of[i] = nlines - 1;
    }
    int first = nlines > NL ? nlines - NL : 0;
    int shown = nlines - first;
    int y0;
    if (big) y0 = WF_Y + 8; /* fills from the top, then scrolls */
    else {
        y0 = BAR_Y - shown * lh - 4;
        fill(0, y0 - 6, W, BAR_Y - y0 + 6, 0xFF000000u);
    }
    int rtl = L && L->rtl;
    int cur = -1, x = 0;
    for (int i = 0; i < nw; i++) {
        if (line_of[i] < first) continue;
        if (line_of[i] != cur) {
            cur = line_of[i];
            x = rtl ? W - 10 : 10;
        }
        int y = y0 + (cur - first) * lh;
        uint32_t c = wd[i].partial ? 0xFFB8C4D0u : C_TEXT;
        const char *s = wd[i].s, *e = s + wd[i].len;
        while (s < e) {
            uint32_t cp = utf8_next(&s);
            int w = uf_w(cp) * hs / 2;
            if (rtl) { /* right to left: letters placed leftwards (not joined) */
                x -= w;
                if (x < 4) break;
                uf_draw(x, y, hs, c, cp);
            } else {
                if (x + w > W - 4) break;
                uf_draw(x, y, hs, c, cp);
                x += w;
            }
        }
        x += rtl ? -space : space;
    }
}

/* ---- Morse decoder panel (replaces the spectrum while the decoder is on;
 * the waterfall stays so CW signals can still be found and tuned) ---- */

static void draw_cwdec(void)
{
    const int y0 = SPEC_Y, info_h = 22;
    fill(0, y0, W, SPEC_H, C_BG);
    fill(0, y0, W, info_h, C_PANEL);
    morse_status ms;
    morse_get_status(MD, &ms);
    text(8, y0 + 4, 2, C_ACCENT, "CW");
    char info[96];
    snprintf(info, sizeof info, "TONE %.0f HZ   %.0f WPM%s   SNR %.0f DB%s", ms.pitch_hz, ms.wpm,
             st.cw_wpm ? " FIXED" : "", ms.snr_db, st.cw_afc ? "   AUTO-CENTRE" : "");
    text(44, y0 + 8, 1, ms.locked ? C_TEXT : C_DIM, info);
    int lx = W - 8 - 14; /* key lamp: lights with each dot / dash */
    fill(lx, y0 + 4, 14, 14, ms.key ? C_GOOD : 0xFF1A232Du);
    if (!ms.locked) text(lx - 8 - text_w("NO CW SIGNAL", 1), y0 + 8, 1, C_WARN, "NO CW SIGNAL");
    else if (st.mode == M_CW && fabsf(ms.pitch_hz - 500) >= 100) {
        /* CW mode hears a signal at 500 Hz + (signal - dial). Off-centre signals sit
         * at the filter edge and decode badly: say which way to tune. */
        char hint[32];
        int off = (int)lroundf((ms.pitch_hz - 500) / 50) * 50;
        snprintf(hint, sizeof hint, "TUNE %+d HZ", off);
        text(lx - 8 - text_w(hint, 1), y0 + 8, 1, C_WARN, hint);
    }

    static char buf[2048];
    int len = morse_get_text(MD, buf, sizeof buf);
    /* normal: 6 lines of 52 characters; large: 4 lines of 34 */
    const int sc = st.cw_large ? 3 : 2, lh = st.cw_large ? 28 : 19;
    const int NL = st.cw_large ? 4 : 6;
    const int cols = (W - 16) / (6 * sc), ty = y0 + info_h + 8;
    if (len == 0) {
        static const char *tips[] = {
            "LISTENING... TUNE A CW SIGNAL INTO THE PASSBAND.",
            "CW IS AT THE BOTTOM OF EACH HAM BAND:",
            "3.500-3.570  7.000-7.040  10.100-10.130",
            "14.000-14.070  18.068-18.095  21.000-21.070 MHZ",
            "START: DECODER SETTINGS.   A + B AGAIN: DECODER OFF.",
        };
        for (int i = 0; i < 5; i++) text(W / 2 - text_w(tips[i], 1) / 2, ty + i * 20, 1, C_DIM, tips[i]);
        return;
    }
    /* word-wrap everything, keep the last NL lines */
    char lines[6][64];
    int total = 0, p = 0;
    while (p < len) {
        while (p < len && buf[p] == ' ') p++;
        if (p >= len) break;
        int end = p + cols;
        if (end >= len) end = len;
        else {
            int b = end;
            while (b > p && buf[b] != ' ') b--;
            if (b > p) end = b;
        }
        int l = end - p;
        memcpy(lines[total % NL], buf + p, (size_t)l);
        lines[total % NL][l] = 0;
        total++;
        p = end;
    }
    int first = total > NL ? total - NL : 0;
    for (int i = first; i < total; i++)
        text(8, ty + (i - first) * lh, sc, i == total - 1 ? C_TEXT : 0xFFB8C4D0u, lines[i % NL]);
}

/* ---- SSTV picture panel (replaces the spectrum and the waterfall) ---- */

/* full: Picture size FULL SCREEN - the picture uses the whole screen, with the
 * status line on top and nothing else. */
#include "worldclock.inc"
#include "songs.inc"

static void draw_sstv(int full)
{
    const int y0 = full ? 0 : SPEC_Y, info_h = 22, py = y0 + info_h, ph = (full ? H : BAR_Y) - py;
    fill(0, y0, W, (full ? H : BAR_Y) - y0, full ? 0xFF000000u : C_BG);
    fill(0, y0, W, info_h, C_PANEL);
    sstv_status ss;
    sstv_get_status(SV, &ss);
    text(8, y0 + 4, 2, C_ACCENT, "SSTV");
    char info[96];
    if (ss.receiving) snprintf(info, sizeof info, "RECEIVING %s   LINE %d/%d", ss.mode, ss.line, ss.lines);
    else if (ss.mode[0]) snprintf(info, sizeof info, "LAST: %s   WAITING FOR THE NEXT PICTURE", ss.mode);
    else snprintf(info, sizeof info, "WAITING FOR A PICTURE (VIS HEADER)");
    text(58, y0 + 8, 1, ss.receiving ? C_GOOD : C_TEXT, info);
    if (ss.tone_hz > 0) { /* tuning aid: SSTV sync is 1200 Hz, picture 1500-2300 Hz */
        char t[32];
        snprintf(t, sizeof t, "TONE %4.0f HZ", ss.tone_hz);
        int ok = ss.tone_hz >= 1100 && ss.tone_hz <= 2400;
        text(W - 8 - text_w(t, 1), y0 + 8, 1, ok ? C_DIM : C_WARN, t);
    }

    /* the picture: copied when it changes, scaled to fit */
    static int last_line = -1, last_gen = -1, iw, ih;
    if (ss.line != last_line || ss.image_gen != last_gen) {
        sstv_copy_image(SV, sstv_img, &iw, &ih);
        last_line = ss.line;
        last_gen = ss.image_gen;
    }
    if (iw <= 0 || ih <= 0) {
        static const char *tips[] = {
            "TUNE TO AN SSTV SIGNAL (USB IS SET FOR YOU).",
            "USUAL FREQUENCIES (MHZ):",
            "3.845  7.171  14.230  14.233  21.340  28.680",
            "MARTIN, SCOTTIE, ROBOT AND PD MODES ARE DECODED.",
            "PICTURES ARE SAVED IN RG35XXSDR/PICTURES.",
            "START: SSTV SETTINGS.   Y + B AGAIN: SSTV OFF.",
        };
        for (int i = 0; i < 6; i++) text(W / 2 - text_w(tips[i], 1) / 2, py + 60 + i * 26, 1, C_DIM, tips[i]);
        return;
    }
    float sc = (float)(W - 16) / iw;
    if ((float)(ph - 4) / ih < sc) sc = (float)(ph - 4) / ih;
    int dw = (int)(iw * sc), dh = (int)(ih * sc);
    int x0 = (W - dw) / 2, ty = py + (ph - dh) / 2;
    for (int dy = 0; dy < dh; dy++) {
        const uint32_t *src = sstv_img + (size_t)(dy * ih / dh) * SSTV_MAX_W;
        uint32_t *dst = fb + (size_t)(ty + dy) * W + x0;
        for (int dx = 0; dx < dw; dx++) dst[dx] = 0xFF000000u | src[dx * iw / dw];
    }
    if (ss.receiving && ss.lines > 0) { /* where the picture is being drawn */
        int ly = ty + ss.line * dh / ss.lines;
        if (ly < ty + dh) fill(x0, ly, dw, 2, C_ACCENT);
    }
}

static void draw_bar(void)
{
    fill(0, BAR_Y, W, BAR_H, C_PANEL);
    char msg[160], buf[200];
    kiwi_state s = r_status(msg, sizeof msg);
    uint32_t c = s == KIWI_CONNECTED ? C_GOOD : s == KIWI_ERROR ? C_BAD : s == KIWI_CONNECTING ? C_WARN : C_DIM;
    fill(8, BAR_Y + 8, 8, 8, c);
    if (!st.server.host[0]) snprintf(buf, sizeof buf, "NO SERVER - PRESS START");
    else if (conn_pending) {
        Uint32 left = (Sint32)(conn_due - SDL_GetTicks()) > 0 ? conn_due - SDL_GetTicks() : 0;
        snprintf(buf, sizeof buf, "Reconnecting in %u s", (unsigned)((left + 999) / 1000));
        c = C_WARN;
        fill(8, BAR_Y + 8, 8, 8, c);
    }
    else if (rc_due && s == KIWI_ERROR) { /* auto reconnect waiting */
        Uint32 left = (Sint32)(rc_due - SDL_GetTicks()) > 0 ? rc_due - SDL_GetTicks() : 0;
        char of[16] = "";
        if (st.rc_tries != RC_ALWAYS) snprintf(of, sizeof of, " OF %d", st.rc_tries);
        snprintf(buf, sizeof buf, "Lost - retry %d%s in %u s", rc_attempts + 1, of, (unsigned)((left + 999) / 1000));
        c = C_WARN;
        fill(8, BAR_Y + 8, 8, 8, c);
    }
    else if (s == KIWI_CONNECTED) snprintf(buf, sizeof buf, "%.40s", st.server.name);
    else snprintf(buf, sizeof buf, "%.60s", msg);

    /* right side: volume briefly, otherwise MUTE and the clock */
    char right[64] = "", clock_s[40] = "";
    Uint32 now = SDL_GetTicks();
    /* time: internet time (NTP) first, see app_utc */
    struct tm tm;
    if (app_local_tm(&tm)) {
        static const char *wd[] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };
        static const char *mo[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
        int h12 = tm.tm_hour % 12 ? tm.tm_hour % 12 : 12;
        if (st.clock24)
            snprintf(clock_s, sizeof clock_s, "%s %d %s  %02d:%02d:%02d", wd[tm.tm_wday], tm.tm_mday, mo[tm.tm_mon],
                     tm.tm_hour, tm.tm_min, tm.tm_sec);
        else
            snprintf(clock_s, sizeof clock_s, "%s %d %s  %d:%02d:%02d %s", wd[tm.tm_wday], tm.tm_mday, mo[tm.tm_mon],
                     h12, tm.tm_min, tm.tm_sec, tm.tm_hour < 12 ? "AM" : "PM");
    }
    uint32_t rc = C_TEXT;
    if (vol_time && now - vol_time < 2000) snprintf(right, sizeof right, "VOL %d", st.vol);
    else snprintf(right, sizeof right, "%s", clock_s);
    int rx = W - 8 - text_w(right, 2);
    if (st.muted) {
        rx -= text_w("MUTE  ", 2);
        text(rx, BAR_Y + 6, 2, C_WARN, "MUTE");
    }
    /* lock is shown in the header only */
    text(W - 8 - text_w(right, 2), BAR_Y + 6, 2, rc, right);

    /* left: country + receiver name (or status), shortened so it never runs
     * into the right side */
    int lx = 22;
    if (s == KIWI_CONNECTED && !conn_pending && st.server.country[0]) {
        char cn[25];
        snprintf(cn, sizeof cn, "%s", st.server.country);
        int cmax = (rx - 12 - lx) / 12 / 2; /* country gets at most half the room */
        if (cmax < 3) cmax = 3;
        if ((int)strlen(cn) > cmax) cn[cmax] = 0;
        lx = text(lx, BAR_Y + 6, 2, C_FREQ, cn) + 12;
    }
    int maxc = (rx - 12 - lx) / 12;
    if (maxc < 4) maxc = 4;
    if ((int)strlen(buf) > maxc) buf[maxc] = 0;
    text(lx, BAR_Y + 6, 2, C_TEXT, buf);
}

static void draw_overlays(void)
{
    Uint32 now = SDL_GetTicks();
    if (band_msg_time && now - band_msg_time < 1500) {
        char nm[24];
        snprintf(nm, sizeof nm, "%.20s", band_label);
        int sc = text_w(nm, 4) < W - 40 ? 4 : 2;
        int tw = text_w(nm, sc);
        Uint32 wait = pend_profile >= 0 && is_owrx() ? band_wait_ms() : 0;
        char sub[48] = "";
        if (wait) snprintf(sub, sizeof sub, "SWITCHING IN %u S (RECEIVER LIMIT)", (unsigned)((wait + 999) / 1000));
        int bw = tw > text_w(sub, 1) ? tw : text_w(sub, 1);
        fill(W / 2 - bw / 2 - 12, SPEC_Y + 40, bw + 24, sub[0] ? 64 : 48, C_PANEL);
        text(W / 2 - tw / 2, SPEC_Y + 50, sc, C_FREQ, nm);
        if (sub[0]) text(W / 2 - text_w(sub, 1) / 2, SPEC_Y + 88, 1, C_WARN, sub);
    }
    if (menu_open) {
        menu_item it[64];
        int n = build_menu(it);
        const int maxvis = 17;
        int vis = n < maxvis ? n : maxvis;
        int first = menu_sel - vis / 2;
        if (first > n - vis) first = n - vis;
        if (first < 0) first = 0;
        int mh = vis * 22 + 58, mw = 520;
        int x = (W - mw) / 2, y = (H - mh) / 2;
        tint(0, 0, W, H, 0xFF000000u, 140);
        fill(x, y, mw, mh, C_PANEL);
        int netpage = menu_page == PG_WIFI || menu_page == PG_BT;
        stt_dl_info sd;
        stt_dl_get(&sd);
        if (menu_page == PG_STT) {
            char bm[120];
            if (sd.phase != STT_DL_NONE) {
                const stt_lang *L = stt_lang_at(sd.lang);
                static const char spin[] = "|/-\\";
                snprintf(bm, sizeof bm, "%c %s %s  %s", spin[(SDL_GetTicks() / 200) % 4],
                         sd.phase == STT_DL_GET ? "DOWNLOADING" : sd.phase == STT_DL_CHECK ? "CHECKING" : "UNPACKING",
                         L->name, "(A ON IT: CANCEL)");
                for (char *p = bm; *p; p++) *p = (char)toupper((unsigned char)*p);
                text(x + 14, y + mh - 16, 1, C_WARN, bm);
            } else {
                long long fr = stt_free_bytes();
                char fs[32] = "";
                if (fr >= 0) snprintf(fs, sizeof fs, "   FREE %.1f GB", fr / 1073741824.0);
                snprintf(bm, sizeof bm, "A DOWNLOAD / USE   L2 DELETE   B BACK%s", fs);
                text(x + 14, y + mh - 16, 1, C_DIM, bm);
            }
        } else if (netpage && ns.busy) { /* what the background job is doing */
            char bm[96];
            static const char spin[] = "|/-\\";
            snprintf(bm, sizeof bm, "%c %s", spin[(SDL_GetTicks() / 200) % 4], ns.busy_msg);
            for (char *p = bm; *p; p++) *p = (char)toupper((unsigned char)*p);
            text(x + 14, y + mh - 16, 1, C_WARN, bm);
        } else {
            text(x + 14, y + mh - 16, 1, C_DIM,
                 menu_page == PG_FAVS ? (st.nlist ? "A CONNECT   L2 REMOVE   L2 + R2 CLEAR ALL   B BACK"
                                                  : "ADD FAVOURITES WITH Y IN BROWSE, OR X + Y    B BACK")
                 : menu_page == PG_CW ? "LEFT/RIGHT CHANGE   A SELECT   B / START BACK TO THE DECODER"
                 : menu_page == PG_SSTV ? "LEFT/RIGHT CHANGE   A SELECT   B / START BACK TO THE PICTURE"
                 : menu_page == PG_SETTINGS ? "LEFT/RIGHT CHANGE   A SELECT / OPEN   B BACK"
                 : menu_page == PG_WIFI ? "A CONNECT TO THE NETWORK   LEFT/RIGHT WI-FI OFF/ON   B BACK"
                 : menu_page == PG_BT ? "A PAIR / CONNECT / DISCONNECT (AIRPODS: OPEN)   L2 FORGET   B BACK"
                 : menu_page == PG_AIRPODS ? "LEFT/RIGHT NOISE CONTROL   A SELECT   B BACK"
                                      : "A SELECT    B CLOSE    MENU REOPENS THE LAST PAGE");
        }
        fill(x, y, mw, 2, C_ACCENT);
        text(x + 14, y + 12, 2, C_ACCENT,
             menu_page == PG_FAVS ? "FAVOURITES" : menu_page == PG_CW ? "MORSE DECODER SETTINGS"
             : menu_page == PG_SSTV ? "SSTV SETTINGS" : menu_page == PG_SETTINGS ? "SETTINGS"
             : menu_page == PG_WIFI ? "WI-FI" : menu_page == PG_BT ? "BLUETOOTH"
             : menu_page == PG_AIRPODS ? "AIRPODS" : menu_page == PG_STT ? "SPEECH TO TEXT" : "MENU");
        if (n > vis) {
            char sc[24];
            snprintf(sc, sizeof sc, "%d/%d", menu_sel + 1, n);
            text(x + mw - 14 - text_w(sc, 1), y + 16, 1, C_DIM, sc);
        }
        for (int k = 0; k < vis; k++) {
            int i = first + k;
            char lb[120];
            menu_label(&it[i], lb, sizeof lb);
            char *val = strchr(lb, '\t'); /* "Name\tvalue": value right-aligned */
            if (val) *val++ = 0;
            else lb[41] = 0; /* fits the menu width */
            int iy = y + 34 + k * 22;
            if (i == menu_sel) fill(x + 6, iy - 4, mw - 12, 22, 0xFF22384Bu);
            int kd = it[i].kind;
            int dim = kd == MI_NOFAV || (kd == MI_CW_FILTER && st.mode != M_CW) || kd == MI_WIFI_NONE ||
                      kd == MI_BT_NONE || (kd == MI_WIFI_POWER && !ns.has_wifi) || (kd == MI_BT_POWER && !ns.has_bt) ||
                      (kd == MI_WIFI_NET && ns.wifi[it[i].arg].signal < 0 && !ns.wifi[it[i].arg].active);
            uint32_t c = dim ? C_DIM : i == menu_sel ? C_TEXT : 0xFFB8C4D0u;
            text(x + 14, iy, 2, c, lb);
            /* favourites: the country in yellow, as in the receiver lists; connected = green */
            uint32_t vc = kd == MI_FAV ? C_FREQ : C_ACCENT;
            if (kd == MI_STT_LANG && sd.phase != STT_DL_NONE && sd.lang == it[i].arg) vc = C_WARN;
            else if (kd == MI_STT_LANG && stt_installed(it[i].arg)) vc = C_GOOD;
            else if (kd == MI_STT_LANG) vc = C_DIM;
            if ((kd == MI_WIFI_NET && ns.wifi[it[i].arg].active) || (kd == MI_BT_DEV && ns.bt[it[i].arg].connected))
                vc = C_GOOD;
            if (val) text(x + mw - 14 - text_w(val, 2), iy, 2, dim ? C_DIM : vc, val);
        }
    }
    if (browse_open_flag) {
        fill(0, 0, W, H, C_BG);
        fill(0, 0, W, 30, C_PANEL);
        dir_lock(bdir);
        browse_filter();
        int ow = bdir->type == NET_OWRX;
        char hdr[96];
        snprintf(hdr, sizeof hdr, "%s RECEIVERS  %d", ow ? "OPENWEBRX" : "KIWISDR", browse_n);
        text(10, 8, 2, C_ACCENT, hdr);
        char fl[64];
        snprintf(fl, sizeof fl, "SORT: %s%s", sort_label[browse_sort],
                 ow ? "" : browse_free_only ? "  |  FREE SLOTS ONLY" : "  |  ALL");
        text(W - 10 - text_w(fl, 1), 12, 1, C_DIM, fl);

        const int row_h = 36, top = 34, rows = 11;
        int first = browse_sel - rows / 2;
        if (first > browse_n - rows) first = browse_n - rows;
        if (first < 0) first = 0;
        for (int k = 0; k < rows && first + k < browse_n; k++) {
            int i = first + k;
            const dir_entry *e = &bdir->e[browse_idx[i]];
            int y = top + k * row_h;
            if (i == browse_sel) fill(0, y, W, row_h - 2, 0xFF1C3044u);
            char nm[64];
            snprintf(nm, sizeof nm, "%.42s", e->name);
            text(10, y + 4, 2, i == browse_sel ? C_TEXT : 0xFFB8C4D0u, nm);
            char us[24];
            uint32_t uc;
            if (ow) {
                snprintf(us, sizeof us, "%s", e->tls ? "HTTPS" : "");
                uc = C_DIM;
                text(W - 10 - text_w(us, 1), y + 6, 1, uc, us);
            } else {
                if (e->users_max > 0) snprintf(us, sizeof us, "%d/%d", e->users, e->users_max);
                else snprintf(us, sizeof us, "?");
                uc = e->users_max > 0 && e->users >= e->users_max ? C_BAD : e->users_max > 0 && e->users >= e->users_max - 1 ? C_WARN : C_GOOD;
                text(W - 10 - text_w(us, 2), y + 4, 2, uc, us);
            }
            if (ow && e->version[0]) {
                char vs[24];
                snprintf(vs, sizeof vs, "V%s", e->version);
                text(W - 10 - text_w(vs, 1), y + 22, 1, C_DIM, vs);
            }
            char sub[160], dist[24];
            if (e->dist_km >= 0) snprintf(dist, sizeof dist, "%.0f KM", e->dist_km);
            else dist[0] = 0;
            int sx = 10;
            if (e->country[0]) sx = text(sx, y + 22, 1, C_FREQ, e->country) + 6;
            if (dist[0]) sx = text(sx, y + 22, 1, 0xFFB8C4D0u, dist) + 12;
            else if (e->country[0]) sx += 6;
            snprintf(sub, sizeof sub, "%s%s%s", e->loc, e->ant[0] && e->loc[0] ? "  |  " : "", e->ant);
            int maxc = (W - 70 - sx) / 6; /* keep clear of SNR / version on the right */
            if (maxc < 0) maxc = 0;
            if ((int)strlen(sub) > maxc) sub[maxc] = 0;
            text(sx, y + 22, 1, C_DIM, sub);
            if (e->snr >= 0) {
                char sn[16];
                snprintf(sn, sizeof sn, "SNR %d", e->snr);
                text(W - 10 - text_w(sn, 1), y + 22, 1, C_DIM, sn);
            }
        }
        if (browse_n == 0) {
            const char *m = bdir->state == DIR_LOADING ? "DOWNLOADING LIST..." : "NO RECEIVERS";
            text(W / 2 - text_w(m, 2) / 2, H / 2 - 20, 2, C_DIM, m);
        }
        char status[160];
        dir_state ds = bdir->state;
        if (ds == DIR_LOADING)
            snprintf(status, sizeof status, "Downloading... %ld KB", bdir->bytes / 1024);
        else if (st.my_place[0])
            snprintf(status, sizeof status, "%s  -  nearest to %s", bdir->msg, st.my_place);
        else
            snprintf(status, sizeof status, "%s  -  location unknown, sorted by country", bdir->msg);
        dir_unlock(bdir);

        fill(0, H - 40, W, 40, C_PANEL);
        text(10, H - 36, 1, ds == DIR_ERROR ? C_BAD : C_DIM, status);
        text(10, H - 20, 1, C_TEXT,
             ow ? "A CONNECT   Y SAVE FAVE   X SORT   L1/R1 PAGE   START REFRESH   B BACK"
                : "A CONNECT  Y SAVE FAVE  X SORT  SELECT FREE/ALL  L1/R1 PAGE  START REFRESH  B BACK");
    }
    if (gallery_open) draw_gallery();
    if (toast[0] && (SDL_GetTicks() - toast_time < 2500 || toast_hold)) {
        /* word-wrap so a long message never runs off the screen (up to 3
         * lines at scale 2, then scale 1) */
        int sc = 2, maxw = W - 48, nl = 0;
        char ln[4][96];
        for (;;) {
            nl = 0;
            const char *p = toast;
            while (*p && nl < 4) {
                while (*p == ' ') p++;
                if (!*p) break;
                int len = 0, cut = 0;
                char buf[96];
                for (;;) {
                    if (!p[len] || p[len] == ' ') {
                        memcpy(buf, p, len); buf[len] = 0;
                        if (cut && text_w(buf, sc) > maxw) break;
                        cut = len;
                        if (!p[len]) break;
                    }
                    len++;
                }
                if (!cut) cut = len; /* a single word longer than the line */
                memcpy(ln[nl], p, cut); ln[nl][cut] = 0;
                while (ln[nl][0] && text_w(ln[nl], sc) > maxw) ln[nl][strlen(ln[nl]) - 1] = 0;
                nl++;
                p += cut;
            }
            if ((nl <= 3 && !*p) || sc == 1) break;
            sc = 1;
        }
        int lh = sc == 2 ? 20 : 11, bw = 0;
        for (int i = 0; i < nl; i++) if (text_w(ln[i], sc) > bw) bw = text_w(ln[i], sc);
        int bh = nl * lh + 10, by = H - 60 - bh;
        fill(W / 2 - bw / 2 - 12, by, bw + 24, bh, 0xFF22384Bu);
        for (int i = 0; i < nl; i++)
            text(W / 2 - text_w(ln[i], sc) / 2, by + 6 + i * lh, sc, C_TEXT, ln[i]);
    }
    if (help_open) {
        static const char *lines[] = {
            "LEFT/RIGHT   TUNE (ATS: PREV/NEXT)",
            "UP/DOWN      TUNING STEP",
            "SELECT + A   ATS AUTO SCAN ON/OFF",
            "A            FILTER WIDTH",
            "B            MODE",
            "L1 / R1      PREV / NEXT BAND",
            "             (OWRX: AFFECTS ALL USERS,",
            "              MAX 1 CHANGE PER 12 S)",
            "L2 / R2      ZOOM OUT / IN",
            "SELECT + L2  WORLD CLOCK / MAP",
            "SELECT + R2  SONG RECOGNITION (SHAZAM)",
            "SELECT + Y   SLEEP TIMER (30-120 MIN)",
            "SELECT+L/R  SQUELCH 0-15 (AM/SSB/NFM)",
            "SELECT+U/D   NOISE FILTER NR 0-5",
            "X            CAPTIONS (SPEECH TO TEXT)",
            "SELECT + X   BIG / NORMAL CAPTIONS",
            "Y            AUTO MODE ON/OFF",
            "X + Y        SAVE TO FAVOURITES",
            "A + B        MORSE DECODER ON/OFF",
            "Y + B        SSTV PICTURES ON/OFF",
            "START + X    FM STEREO / MONO (WFM)",
            "SELECT       MUTE",
            "START / MENU MENU",
            "SELECT+MENU  LOCK / UNLOCK BUTTONS",
            "SELECT + B   SCREEN OFF (ANY KEY: ON)",
            "SELECT+START EXIT",
            "VOL +/-      VOLUME (ALSO AIRPODS)",
            "START        MORSE / SSTV SETTINGS (ON)",
            "B: BACK TO MENU    MENU: CLOSE",
        };
        int n = (int)(sizeof lines / sizeof lines[0]);
        int lh = (H - 26) / n; /* squeeze the lines if the list grows */
        if (lh > 19) lh = 19;
        int mh = n * lh + 22, mw = 520, x = (W - mw) / 2, y = (H - mh) / 2;
        tint(0, 0, W, H, 0xFF000000u, 160);
        fill(x, y, mw, mh, C_PANEL);
        fill(x, y, mw, 2, C_ACCENT);
        for (int i = 0; i < n; i++) text(x + 16, y + 12 + i * lh, 2, C_TEXT, lines[i]);
    }
}

/* ------------------------------------------------------------------ location from IP */

static int tz_pending; /* set the device time zone from the location lookup (Settings: clock sync ON) */

/* Looks up the approximate location of this internet connection (ip-api.com,
 * free, plain HTTP) once at start, so receiver lists sort from where you are. */
static struct {
    pthread_t thr;
    volatile int state; /* 0 idle, 1 running, 2 got result, 3 failed, 4 applied */
    double lat, lon;
    char place[64];
    time_t utc;         /* current UTC from the server's Date header (0 if missing) */
    Uint32 utc_ticks;   /* SDL_GetTicks() when utc was received */
    long tz_offset;     /* seconds east of UTC for this location (incl. daylight saving) */
    char tz_name[64];   /* e.g. "Asia/Manila" */
} geo;

static time_t parse_http_date(const char *s) /* "Sat, 08 Nov 2026 04:50:00 GMT" */
{
    static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    char m[4] = "";
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (sscanf(s, "%*3s, %d %3s %d %d:%d:%d", &tm.tm_mday, m, &tm.tm_year, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
        return 0;
    tm.tm_mon = -1;
    for (int i = 0; i < 12; i++)
        if (!strcmp(m, mon[i])) tm.tm_mon = i;
    if (tm.tm_mon < 0) return 0;
    tm.tm_year -= 1900;
    return timegm(&tm);
}

static void *geo_thread(void *arg)
{
    (void)arg;
    char *body = NULL, err[128], date[64];
    size_t len;
    int ok = 0;
    if (http_get_ex("ip-api.com", 80, "/json/?fields=status,lat,lon,city,country,offset,timezone", 0, &body, &len, NULL,
                    err, sizeof err, date, sizeof date) == 0) {
        geo.utc_ticks = SDL_GetTicks();
        geo.utc = parse_http_date(date);
        jnode *j = json_parse(body, NULL);
        if (j && !strcmp(json_str(j, "status", ""), "success")) {
            geo.tz_offset = (long)json_num(j, "offset", 0);
            snprintf(geo.tz_name, sizeof geo.tz_name, "%s", json_str(j, "timezone", ""));
            geo.lat = json_num(j, "lat", 0);
            geo.lon = json_num(j, "lon", 0);
            char place[96];
            snprintf(place, sizeof place, "%s, %s", json_str(j, "city", "?"), json_str(j, "country", "?"));
            ascii_fold(place); /* "DasmariÃ±as" -> "Dasmarinas" (font is ASCII only) */
            snprintf(geo.place, sizeof geo.place, "%.63s", place);
            ok = 1;
        }
        json_free(j);
        free(body);
    } else {
        fprintf(stderr, "location: %s\n", err);
    }
    geo.state = ok ? 2 : 3;
    return NULL;
}

static void geo_start(void)
{
    if (geo.state) return; /* runs even with location_auto=0: it also sets the clock */
    geo.state = 1;
    if (pthread_create(&geo.thr, NULL, geo_thread, NULL) == 0) pthread_detach(geo.thr);
    else geo.state = 3;
}

static void geo_poll(void)
{
    if (geo.state != 2) return;
    geo.state = 4;
    if (geo.utc) {
        clk.utc0 = geo.utc;
        clk.t0 = geo.utc_ticks;
        clk.offset = geo.tz_offset;
        clk.ok = 1;
    } else {
        fprintf(stderr, "clock: no time in the location answer - showing the device clock\n");
    }
    tz_pending = st.timesync && geo.tz_name[0]; /* device time zone: set with the clock (net_poll) */
    if (!st.loc_auto) return;
    st.my_lat = geo.lat;
    st.my_lon = geo.lon;
    snprintf(st.my_place, sizeof st.my_place, "%s", geo.place);
    dir_resort(&kiwi_dir, st.my_lat, st.my_lon);
    dir_resort(&owrx_dir, st.my_lat, st.my_lon);
    fprintf(stderr, "location: %s (%.4f, %.4f)\n", st.my_place, st.my_lat, st.my_lon);
}

/* ------------------------------------------------------------------ test mode */

static int run_test(const char *srv, int seconds)
{
    server_def s;
    parse_server(srv, &s);
    if (s.net == NET_OWRX) {
        kiwi_callbacks ocb = { 0 };
        owrx *o = owrx_create(&ocb);
        printf("test: OpenWebRX %s:%d%s tls=%d\n", s.host, s.port, s.path, s.tls);
        owrx_start(o, s.host, s.port, s.path, s.tls);
        int ok = 0;
        for (int i = 0; i < seconds; i++) {
            sleep(1);
            char msg[160];
            owrx_info in;
            kiwi_state stt = owrx_status(o, msg, sizeof msg);
            owrx_get_info(o, &in);
            int cur = owrx_profile_current(o);
            char pn[64] = "";
            owrx_profile_name(o, cur, pn, sizeof pn);
            printf("t=%2d state=%d msg='%s' center=%.0f rate=%.0f start=%.0f mod=%s profiles=%d cur='%s' smeter=%.1f\n",
                   i + 1, stt, msg, in.center_hz, in.samp_rate, in.start_hz, in.start_mod,
                   owrx_profile_count(o), pn, owrx_smeter_db(o));
            fflush(stdout);
            if (stt == KIWI_CONNECTED) ok = 1;
            if (stt == KIWI_ERROR) break;
        }
        owrx_destroy(o);
        return ok ? 0 : 1;
    }
    kiwi_callbacks cb = { 0 };
    kiwi *k = kiwi_create(&cb);
    kiwi_tune(k, 9650, "am", -4900, 4900);
    kiwi_set_wf(k, 6, 9650);
    printf("test: connecting to %s:%d\n", s.host, s.port);
    kiwi_start(k, s.host, s.port, "RG35XX-SDR-test");
    for (int i = 0; i < seconds; i++) {
        sleep(1);
        char msg[160];
        long as, wf;
        double rate;
        kiwi_state stt = kiwi_status(k, msg, sizeof msg);
        kiwi_stats(k, &as, &wf, &rate);
        printf("t=%2d state=%d msg='%s' audio_samples=%ld rate=%.1f wf_frames=%ld smeter=%.1f max_khz=%.0f\n",
               i + 1, stt, msg, as, rate, wf, kiwi_smeter_dbm(k), kiwi_max_khz(k));
        fflush(stdout);
        if (stt == KIWI_ERROR) break;
    }
    long as, wf;
    double rate;
    kiwi_stats(k, &as, &wf, &rate);
    kiwi_destroy(k);
    return (as > 0 && wf > 0) ? 0 : 1;
}

/* --rec <kiwi> <khz> <secs> <out.raw> [usb]: records KiwiSDR audio (s16 mono,
 * rate printed) in CW 500 Hz like the decoder uses, or wide USB, and runs the
 * Morse decoder on it live. Development aid for tuning the decoder on real CW. */
static FILE *rec_f;
static morse *rec_md;
static double rec_rate;

static void rec_audio(void *user, const int16_t *s, int n, double rate)
{
    (void)user;
    rec_rate = rate;
    if (rec_f) fwrite(s, 2, (size_t)n, rec_f);
    morse_feed(rec_md, s, n, rate);
}

static int run_rec(const char *srv, double khz, int seconds, const char *out, int wide)
{
    server_def s;
    parse_server(srv, &s);
    rec_f = fopen(out, "wb");
    if (!rec_f) { perror(out); return 1; }
    rec_md = morse_create();
    if (!wide) morse_set_range(rec_md, 300, 750); /* as in the app's CW mode */
    kiwi_callbacks cb = { rec_audio, NULL, NULL, NULL };
    kiwi *k = kiwi_create(&cb);
    if (wide) kiwi_tune(k, khz, "usb", 100, 5400);
    else if (getenv("REC_MODE")) /* experiments: REC_MODE=cw REC_LO=.. REC_HI=.. */
        kiwi_tune(k, khz, getenv("REC_MODE"), atoi(getenv("REC_LO")), atoi(getenv("REC_HI")));
    else kiwi_tune(k, khz, "cw", 250, 750);
    kiwi_start(k, s.host, s.port, "RG35XX-SDR-test");
    for (int i = 0; i < seconds; i++) {
        sleep(1);
        if (i == 2 && getenv("REC_RETUNE")) { /* experiment: same tune again once connected */
            if (getenv("REC_MODE"))
                kiwi_tune(k, khz, getenv("REC_MODE"), atoi(getenv("REC_LO")), atoi(getenv("REC_HI")));
            else kiwi_tune(k, khz, "cw", 250, 750);
            fprintf(stderr, "retuned\n");
        }
        char msg[160];
        kiwi_state stt = kiwi_status(k, msg, sizeof msg);
        morse_status ms;
        morse_get_status(rec_md, &ms);
        fprintf(stderr, "t=%2d state=%d rate=%.1f smeter=%.1f  tone=%.0f wpm=%.0f snr=%.0f locked=%d\n", i + 1, stt,
                rec_rate, kiwi_smeter_dbm(k), ms.pitch_hz, ms.wpm, ms.snr_db, ms.locked);
        if (stt == KIWI_ERROR) { fprintf(stderr, "error: %s\n", msg); break; }
    }
    kiwi_destroy(k);
    fclose(rec_f);
    char txt[4096];
    morse_get_text(rec_md, txt, sizeof txt);
    printf("rate=%.3f\ntext: %s\n", rec_rate, txt);
    return 0;
}

/* ------------------------------------------------------------------ Wi-Fi / Bluetooth glue */

/* Startup trace: written to log.txt and flushed to the SD card at once, so the
 * log survives even if the device has to be switched off with the power key. */
static void trace(const char *m)
{
    fprintf(stderr, "[start] %s\n", m);
    fsync(2);
}

/* running.flag exists while the app runs; if it's still there at start, the
 * last start didn't finish (hang / power key): skip the automatic Wi-Fi /
 * Bluetooth / clock jobs this time. */
static int safe_start;

static void net_poll(void)
{
    static unsigned seen_msg, seen_net;
    static int first = 1;
    Uint32 now = SDL_GetTicks();
    nc_get(&ns);
    if (first) { seen_msg = ns.msg_seq; seen_net = ns.net_seq; first = 0; }
    if (ns.msg_seq != seen_msg) { seen_msg = ns.msg_seq; show_toast(ns.msg); }
    if (ns.net_seq != seen_net) { /* Wi-Fi (re)connected: the old receiver connection is gone */
        seen_net = ns.net_seq;
        if (st.server.host[0]) connect_server();
    }

    /* sound: to the connected Bluetooth audio device (if wanted), else the speaker */
    if (!ns.audio_mac[0]) audio_bt_failed[0] = 0; /* a failed device may be tried again once it reconnects */
    if (audio_bt_failed[0] && now - audio_bt_fail_time > 8000) { /* still connected: try its sound again */
        fprintf(stderr, "[audio] retrying bluetooth sound\n");
        audio_bt_failed[0] = 0;
    }
    char want[18] = "";
    if (BT_ENABLED && st.bt_sound && ns.audio_mac[0] && strcasecmp(ns.audio_mac, audio_bt_failed))
        snprintf(want, sizeof want, "%s", ns.audio_mac);
    if (strcmp(want, audio_route)) {
        fprintf(stderr, "[audio] route -> %s (bt device %s, radio sound to BT %s)\n", want[0] ? want : "speaker",
                ns.audio_mac[0] ? ns.audio_mac : "none", st.bt_sound ? "on" : "off");
        snprintf(audio_route, sizeof audio_route, "%s", want);
        audio_dev_rate = 0; /* audio_update reopens the device on the new route */
        if (want[0] && strcasecmp(want, st.bt_last)) {
            snprintf(st.bt_last, sizeof st.bt_last, "%s", want);
            save_settings();
        }
    }
    if (audio_route[0] && bt_dead) {
        /* the Bluetooth device went away while playing */
        fprintf(stderr, "[audio] bluetooth device stopped playing -> speaker\n");
        audio_bt_failed_now(audio_route, "Bluetooth sound lost - playing on the speaker (retrying)");
        audio_route[0] = 0;
        audio_dev_rate = 0;
        nc_request(NC_BT_REFRESH, NULL);
    }

    /* A connected Bluetooth audio device but no sound route (our PulseAudio not running,
     * or its audio stream missing because it connected before PulseAudio did):
     * ask netctl to repair it, at most every 30 s. */
    if (BT_ENABLED && st.bt_sound && !safe_start && !audio_route[0]) {
        static Uint32 last_fix;
        const char *amac = NULL;
        for (int i = 0; i < ns.nbt; i++)
            if (ns.bt[i].connected && ns.bt[i].audio) { amac = ns.bt[i].mac; break; }
        int needs = amac && (!ns.btaudio || !ns.audio_mac[0] || audio_bt_failed[0]);
        if (needs && !ns.busy && (!last_fix || now - last_fix > 30000)) {
            last_fix = now;
            fprintf(stderr, "[audio] %s connected without working sound: repairing\n", amac);
            nc_request(NC_BT_AUDIO, amac);
        }
    }

    /* "Test sound": a 440 Hz tone into the playback buffer, through the same
     * Bluetooth path as the radio, while the radio is paused (Wi-Fi quiet) */
    if (bt_test_until) {
        static double phase;
        int rate = audio_dev_rate > 0 ? audio_dev_rate : 48000;
        if (!bt_test_last) bt_test_last = now - 300; /* start with a little in the buffer */
        int n = (int)((now - bt_test_last) * (long long)rate / 1000);
        bt_test_last = now;
        static int16_t tb[48000];
        while (n > 0) {
            int k = n > 48000 ? 48000 : n;
            for (int i = 0; i < k; i++) {
                tb[i] = (int16_t)(12000 * sin(phase));
                phase += 2 * M_PI * 440 / rate;
                if (phase > 2 * M_PI) phase -= 2 * M_PI;
            }
            play_frames(tb, tb, k, rate, 0);
            n -= k;
        }
        if ((Sint32)(now - bt_test_until) >= 0) {
            bt_test_until = 0;
            fprintf(stderr, "[audio] test tone end - reconnecting the radio\n");
            show_toast("Test finished - reconnecting the radio");
            connect_server();
        }
    }

    /* AirPods extras: keep the AAP channel open while AirPods are connected */
    {
        const char *apmac = NULL;
        for (int i = 0; i < ns.nbt; i++)
            if (ns.bt[i].connected && ns.bt[i].airpods) { apmac = ns.bt[i].mac; break; }
        ap_state a;
        ap_get(&a);
        if (!st.ap_extras || !BT_ENABLED) apmac = NULL; /* switched off */
        if (apmac) ap_start(apmac);
        else if (a.running) ap_stop();
        if (menu_open && menu_page == PG_AIRPODS && !apmac && ns.nbt) { /* they went away */
            show_toast("AirPods disconnected");
            menu_back();
        }
    }

    /* keep the open page (and a Bluetooth sound route) up to date */
    static Uint32 last_ref;
    int page = menu_open ? menu_page : -1;
    Uint32 every = page == PG_WIFI || page == PG_BT || page == PG_AIRPODS ? 5000
                   : page == PG_SETTINGS || audio_route[0] ? 10000 : 0;
    if (every && !ns.busy && now - last_ref > every) {
        last_ref = now;
        if (page == PG_WIFI || page == PG_SETTINGS) nc_request(NC_WIFI_REFRESH, NULL);
        if (page == PG_BT || page == PG_AIRPODS || page == PG_SETTINGS || audio_route[0]) nc_request(NC_BT_REFRESH, NULL);
    }
    if (menu_open) { /* lists can shrink under the cursor */
        int n = menu_count();
        if (menu_sel >= n) menu_sel = n > 0 ? n - 1 : 0;
    }

    /* Startup jobs, delayed so the radio is up and drawing first; skipped after a
     * start that didn't finish (safe start). */
    static int startup_jobs_done;
    static Uint32 sync_req_t; /* last clock sync asked for */
    /* Internet time (NTP) for the app's clock: 1 s after start, then every hour,
     * every minute until a server has answered, and again after Wi-Fi reconnects.
     * Runs on its own thread. Always measured (the clock on screen shows NTP time
     * even with the setting off); the device clock is corrected only with
     * Settings > Set device clock from internet ON (and not in a safe start). */
    static int sync_first_done;
    static unsigned sync_net_seq;
    if (now > 1000 && (!sync_first_done || sync_net_seq != ns.net_seq ||
                       now - sync_req_t >= (ns.ntp_ok ? 3600000u : 60000u))) {
        if (!sync_first_done) trace("clock sync (NTP)");
        sync_first_done = 1;
        sync_net_seq = ns.net_seq;
        sync_req_t = now;
        nc_time_check(st.timesync && !safe_start);
    }
    if (!startup_jobs_done && now > 10000 && !safe_start) {
        startup_jobs_done = 1;
        if (BT_ENABLED && st.bt_last[0] && st.bt_sound) { trace("queue Bluetooth reconnect"); nc_request(NC_BT_AUTOCONNECT, st.bt_last); }
        if (BT_ENABLED && st.bt_sound) nc_request(NC_BT_REFRESH, NULL); /* notice headphones that are already connected */
    }

    if (tz_pending && startup_jobs_done && !safe_start) { /* after the clock sync was queued */
        tz_pending = 0;
        nc_request(NC_SET_TZ, geo.tz_name);
    }

    /* device clock: NTP failed (blocked?) -> use the time from the location lookup */
    static int clock_fallback_done;
    if (st.timesync && !safe_start && !ns.time_synced && !clock_fallback_done && clk.ok && now > 45000) {
        clock_fallback_done = 1;
        time_t t = clk.utc0 + (time_t)((now - clk.t0) / 1000);
        if (llabs((long long)(t - time(NULL))) > 60 && nc_set_clock(t) == 0) show_toast("Device clock set to internet time");
    }
}

/* ------------------------------------------------------------------ main */

/* A real crash (segfault, abort, ...) writes the signal and a backtrace to
 * log.txt before the app dies, so it can be told apart from a normal exit.
 * Addresses can be resolved on the PC with addr2line -e build/rg/rg35xx-sdr. */
static void crash_handler(int sig)
{
    char m[96];
    int n = snprintf(m, sizeof m, "\n[crash] signal %d (%s) - backtrace:\n", sig, strsignal(sig));
    if (n > 0 && write(2, m, (size_t)n) < 0) { /* nothing more to do */ }
    void *bt[48];
    int k = backtrace(bt, 48);
    backtrace_symbols_fd(bt, k, 2);
    fsync(2);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void crash_handler_install(void)
{
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) signal(sigs[i], crash_handler);
}

int main(int argc, char **argv)
{
    /* Writing to a closed connection must not kill the app. OpenSSL writes with
     * plain write() (e.g. the TLS close_notify when switching receivers), which
     * raises SIGPIPE; ignoring it turns that into an ordinary error return. */
    signal(SIGPIPE, SIG_IGN);
    crash_handler_install();

    if (argc >= 3 && !strcmp(argv[1], "--test"))
        return run_test(argv[2], argc >= 4 ? atoi(argv[3]) : 10);
    if (argc >= 6 && !strcmp(argv[1], "--rec"))
        return run_rec(argv[2], atof(argv[3]), atoi(argv[4]), argv[5], argc >= 7 && !strcmp(argv[6], "usb"));

    /* --shot out.bmp seconds [server]: run headless, save the screen, exit (for development). */
    const char *shot_path = NULL, *shot_server = NULL;
    int shot_secs = 0;
    if (argc >= 4 && !strcmp(argv[1], "--shot")) {
        shot_path = argv[2];
        shot_secs = atoi(argv[3]);
        if (argc >= 5) shot_server = argv[4];
    }

    /* Run from the folder that holds the binary so config files are found. */
    char exe[512];
    ssize_t el = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (el > 0) {
        exe[el] = 0;
        char *sl = strrchr(exe, '/');
        if (sl) { *sl = 0; if (chdir(exe) != 0) perror("chdir"); }
    }

    trace("app started");
    if (!shot_path) {
        if (access("running.flag", F_OK) == 0) {
            safe_start = 1;
            trace("SAFE START: the last start did not finish - no automatic Wi-Fi / Bluetooth / clock jobs");
        }
        FILE *rf = fopen("running.flag", "w");
        if (rf) { fputs("SDR app running\n", rf); fflush(rf); fsync(fileno(rf)); fclose(rf); }
    }
    load_settings();
    nc_hp_volume_set(st.vol); /* Bluetooth headphones start at the app volume */
    load_servers();
    if (!st.server.host[0] && st.nlist > 0) st.server = st.list[0];
    if (shot_server) parse_server(shot_server, &st.server);

    trace("SDL init");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_JOYSTICK) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    trace("SDL ready");
#ifdef RG35XX
    Uint32 wflags = SDL_WINDOW_FULLSCREEN;
#else
    Uint32 wflags = SDL_WINDOW_RESIZABLE;
#endif
    SDL_Window *win = SDL_CreateWindow("RG35XX SDR", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, W, H, wflags);
    if (!win) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    if (!ren) {
        fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_RenderSetLogicalSize(ren, W, H);
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, W, H);
    SDL_ShowCursor(SDL_DISABLE);

    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        SDL_Joystick *j = SDL_JoystickOpen(i);
        if (j)
            fprintf(stderr, "joystick %d: %s buttons=%d hats=%d axes=%d\n", i, SDL_JoystickName(j),
                    SDL_JoystickNumButtons(j), SDL_JoystickNumHats(j), SDL_JoystickNumAxes(j));
    }

    build_palette();
    battery_find();
    dir_init(&kiwi_dir, NET_KIWI);
    dir_init(&owrx_dir, NET_OWRX);
    geo_start();
    {
        char cwd[512];
        trace("starting Wi-Fi / Bluetooth control (idle until used)");
        nc_init(getcwd(cwd, sizeof cwd) ? cwd : ".");
        trace("Wi-Fi / Bluetooth control ready");
    }
    if (getenv("SDR_FAKE_BATTERY")) { bat_pct = atoi(getenv("SDR_FAKE_BATTERY")); bat_charging = 0; }
    kiwi_callbacks cb = { on_audio, on_wf, NULL, on_audio_lr };
    SV = sstv_create();
    sstv_from_file = getenv("SDR_SSTV_FILE") != NULL;
    MD = morse_create();
    NR = nr_new();
    NR2 = nr_new();
    cw_apply();
    K = kiwi_create(&cb);
    O = owrx_create(&cb);
    st.wf_center_req = -1e9;
    if (st.server.host[0]) connect_server();
    else { menu_open = 1; menu_sel = 1; }
    if (getenv("SDR_SHOT_BROWSE")) { browse_open(atoi(getenv("SDR_SHOT_BROWSE")) == 2 ? NET_OWRX : NET_KIWI); browse_sel = 2; }
    if (getenv("SDR_SHOT_MENU")) { menu_open = 1; menu_sel = 3; }
    if (getenv("SDR_SHOT_WORLDCLOCK")) wc_open = 1; /* dev aid: world clock screenshot */
    if (getenv("SDR_SHOT_TOAST")) { show_toast(getenv("SDR_SHOT_TOAST")); toast_hold = 1; } /* dev aid */
    if (getenv("SDR_SHOT_PAGE")) { /* dev aid: settings / wifi / bt */
        const char *p = getenv("SDR_SHOT_PAGE");
        menu_open_page(!strcmp(p, "wifi") ? PG_WIFI : !strcmp(p, "bt") ? PG_BT : !strcmp(p, "stt") ? PG_STT : PG_SETTINGS);
    }
    stt_init(); /* idle until X: nothing is loaded at start */

    while (!quit) {
        Uint32 t0 = SDL_GetTicks();
        SDL_Event e;
        while (SDL_PollEvent(&e)) handle_event(&e);
        process_repeat();
        { /* dev aid: SDR_SIM="r2,r2,start,down" presses one button per second from t=6s */
            static const char *sim;
            static Uint32 next_sim = 6000;
            if (!sim) sim = getenv("SDR_SIM") ? getenv("SDR_SIM") : "";
            if (*sim && SDL_GetTicks() >= next_sim) {
                static const char *names[A_COUNT] = { "left", "right", "up", "down", "a", "b", "x", "y", "l1", "r1",
                                                      "l2", "r2", "select", "start", "menu", "volup", "voldn" };
                size_t l = strcspn(sim, ","); /* "x+y" = hold both, then release */
                int held[4], nh = 0;
                for (const char *t = sim; t < sim + l && nh < 4;) {
                    size_t tl = strcspn(t, "+,");
                    if (t + tl > sim + l) tl = (size_t)(sim + l - t);
                    for (int a = 0; a < A_COUNT; a++)
                        if (strlen(names[a]) == tl && !strncmp(t, names[a], tl)) { set_pressed(a, 1); held[nh++] = a; }
                    t += tl;
                    if (*t == '+') t++;
                }
                for (int i = 0; i < nh; i++) set_pressed(held[i], 0);
                sim += l;
                if (*sim == ',') sim++;
                next_sim += getenv("SDR_SIM_MS") ? (Uint32)atoi(getenv("SDR_SIM_MS")) : 1000;
            }
        }
        audio_update();
        { /* one volume for speaker and Bluetooth headphones (see netctl.c) */
            static unsigned hp_seq;
            nc_hp_route(bt_pa ? audio_route : "");
            int hv = nc_hp_volume_changed(&hp_seq);
            if (hv >= 0 && hv != st.vol) { /* changed on the headphones (AirPods stem) */
                st.vol = hv;
                vol_time = SDL_GetTicks();
            }
        }
        battery_update();
        mem_poll(); /* per-receiver frequency memory */
        owrx_band_pending();
        connect_pending_poll();
        auto_reconnect_poll();
        sleep_timer_poll();
        ats_poll();
        wf_send_poll();
        cw_afc_poll();
        net_poll();
        if (st.sstv && sstv_from_file) { /* dev aid: SDR_SSTV_FILE=raw (12 kHz s16), SDR_SSTV_SPEED=x */
            static FILE *sf;
            static Uint32 last;
            if (!sf) { sf = fopen(getenv("SDR_SSTV_FILE"), "rb"); last = SDL_GetTicks(); }
            double speed = getenv("SDR_SSTV_SPEED") ? atof(getenv("SDR_SSTV_SPEED")) : 1;
            int n = (int)((SDL_GetTicks() - last) * 12.0 * speed);
            last = SDL_GetTicks();
            static int16_t fbuf[65536];
            if (n > 65536) n = 65536;
            if (sf && n > 0) {
                size_t got = fread(fbuf, 2, (size_t)n, sf);
                if (got) sstv_feed(SV, fbuf, (int)got, 12000);
            }
        }
        if (st.sstv && sstv_take_finished(SV)) {
            if (st.sstv_autosave) sstv_save();
            else show_toast("Picture complete - START > Save picture now to keep it");
        }
        { /* language downloads: say when one is done; a new language is put in use */
            static unsigned seen;
            stt_dl_info d;
            stt_dl_get(&d);
            if (d.seq != seen) {
                seen = d.seq;
                char m[128];
                if (d.last_ok && d.last_lang >= 0) {
                    snprintf(st.stt_lang, sizeof st.stt_lang, "%s", stt_lang_at(d.last_lang)->model);
                    save_settings();
                    if (st.stt) { stt_clear(); stt_set_active(1, d.last_lang); }
                    snprintf(m, sizeof m, "%s - in use%s", d.last_msg, st.stt ? "" : " (X: captions)");
                } else snprintf(m, sizeof m, "%s", d.last_msg);
                show_toast(m);
            }
        }
        if (st.stt && getenv("SDR_STT_FILE")) { /* dev aid: SDR_STT_FILE=raw s16 mono at SDR_STT_RATE (16000) */
            static FILE *sf;
            static Uint32 last;
            double r = getenv("SDR_STT_RATE") ? atof(getenv("SDR_STT_RATE")) : 16000;
            if (!sf) { sf = fopen(getenv("SDR_STT_FILE"), "rb"); last = SDL_GetTicks(); }
            int n = (int)((SDL_GetTicks() - last) * r / 1000);
            static int16_t fbuf[65536];
            if (n > 65536) n = 65536;
            if (sf && n > 0) {
                last = SDL_GetTicks();
                size_t got = fread(fbuf, 2, (size_t)n, sf);
                if (got) stt_feed(fbuf, (int)got, r, 0);
            }
        }
        geo_poll();
        owrx_poll();
        wf_consume();

        static int blacked;
        if (screen_off && !shot_path) { /* nothing to draw: one black frame, then just keep the radio going */
            if (!blacked) {
                memset(fb, 0, sizeof fb);
                SDL_UpdateTexture(tex, NULL, fb, W * 4);
                SDL_RenderClear(ren);
                SDL_RenderCopy(ren, tex, NULL, NULL);
                SDL_RenderPresent(ren);
                blacked = 1;
            }
            SDL_Delay(50);
            continue;
        }
        blacked = 0;

        songpage_poll();
        if (st.sstv && st.sstv_full && !wc_open && !song_open) draw_sstv(1); /* picture fills the screen */
        else {
            draw_header();
            if (wc_open) draw_worldclock(); /* Select + L2 */
            else if (song_open) draw_songpage(); /* Select + R2 */
            else if (st.sstv) draw_sstv(0);
            else {
                draw_spectrum();
                draw_waterfall();
                if (st.cwdec) draw_cwdec();
                if (st.stt) draw_captions();
            }
            draw_bar();
        }
        draw_overlays();

        SDL_UpdateTexture(tex, NULL, fb, W * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
        {
            static int frames;
            static Uint32 last_sync;
            if (++frames == 1) trace("first frame shown");
            if (frames == 1 && safe_start) show_toast("Safe start: Wi-Fi/BT/clock extras skipped this time");
            if (SDL_GetTicks() - last_sync > 5000) { /* keep log.txt on the card current */
                last_sync = SDL_GetTicks();
                fsync(2);
            }
        }

        Uint32 dt = SDL_GetTicks() - t0;
        if (dt < 33) SDL_Delay(33 - dt);

        if (shot_path && SDL_GetTicks() > (Uint32)shot_secs * 1000) {
            SDL_Surface *s = SDL_CreateRGBSurfaceFrom(fb, W, H, 32, W * 4, 0xFF0000, 0xFF00, 0xFF, 0);
            if (s) { SDL_SaveBMP(s, shot_path); SDL_FreeSurface(s); }
            fprintf(stderr, "shot: audio samples=%ld rate=%.0f peak=%d rms=%.0f\n", audio_total, ab.rate, audio_peak,
                    audio_total ? sqrt(audio_sumsq / audio_total) : 0.0);
            break;
        }
    }

    if (!shot_path) {
        save_settings();
        mem_track();
        mem_write();
    }
    kiwi_destroy(K);
    owrx_destroy(O);
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    bt_stop();
    nc_shutdown(); /* stops bluealsa (after the sound device using it is closed) */
    stt_shutdown();
    if (!shot_path) unlink("running.flag"); /* clean exit: next start is a normal one */
    trace("app exited normally");
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
