/* RG35XX SDR - a handheld SDR receiver app: public KiwiSDR / OpenWebRX / SpyServer
 * receivers and a local RTL-SDR dongle. Screen layout is fixed at 640x480.
 *
 * Copyright (c) 2026 Paul Tan (DevPaul). Licensed under the PolyForm Noncommercial
 * License 1.0.0 - see LICENSE and NOTICE. */
#define APP_VERSION "1.2.0"

#include <SDL.h>
#include <ctype.h>
#include <dirent.h>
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
#include "rtl.h"
#include "songid.h"
#include "cover.h"
#include "qrcodegen.h"
#include "remote.h"
#include "sstv.h"
#include "stt.h"
#include "textutil.h"
#include "ws.h"
#include "atsfine.h"

#define W 640
#define H 480

/* Bluetooth audio (Settings > Bluetooth, AirPods page, sound to headphones).
 * Switched OFF 2026-11-14: on the stock firmware the AirPods never played the
 * radio (pairing, A2DP stream, volume, coex report all worked; see BUTTONS.md).
 * Set to 1 to bring it all back - the code is kept. */
#define BT_ENABLED 1

#define HDR_H   64
/* local dongle only: an indicator row (gain, rate, ppm, bias-T) under the S-meter;
 * everything below moves down by RTL_ROW_H and the waterfall gets that much shorter */
#define RTL_ROW_H 20
static int lay_off; /* 0 or RTL_ROW_H, set each frame */
#define SCALE_Y (64 + lay_off)
#define SCALE_H 14
#define SPEC_Y  (78 + lay_off)
#define SPEC_H  146
#define WF_Y    (224 + lay_off)
#define WF_HMAX 232 /* waterfall ring buffer rows */
#define WF_H    (WF_HMAX - lay_off)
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

static int clip_l = 0, clip_r = W; /* horizontal clip for fill / text (text_marquee sets it) */

static void fill(int x, int y, int w, int h, uint32_t c)
{
    if (x < clip_l) { w -= clip_l - x; x = clip_l; }
    if (x + w > clip_r) w = clip_r - x;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        uint32_t *p = fb + (y + j) * W + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

/* filled circle, centre (cx, cy), radius r */
static void fill_dot(int cx, int cy, int r, uint32_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r + r) dx++;
        fill(cx - dx, cy + dy, 2 * dx + 1, 1, c);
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

/* Text that may be too long for its room (maxw pixels from x): it never draws past the room.
 * animate = 1 (the highlighted row, the receiver name in the bar): a longer text scrolls
 * right to left, waits, scrolls back, waits (ping-pong), so all of it can be read.
 * animate = 0: just cut at the edge. Each text starts at its beginning when it appears. */
#define MQ_SPEED 40   /* pixels per second */
#define MQ_PAUSE 1500 /* ms at each end */
static int text_marquee(int x, int y, int sc, uint32_t c, const char *s, int maxw, int animate)
{
    int tw = text_w(s, sc);
    if (maxw <= 0) return x;
    if (tw <= maxw) return text(x, y, sc, c, s);
    int off = 0;
    if (animate) {
        static struct { uint32_t key; Uint32 t0, seen; } mq[24];
        uint32_t key = 2166136261u ^ (uint32_t)(x * 7919 + y * 31);
        for (const char *p = s; *p; p++) key = (key ^ (unsigned char)*p) * 16777619u;
        Uint32 now = SDL_GetTicks();
        int slot = -1, old = 0;
        for (int i = 0; i < 24; i++) {
            if (mq[i].key == key) { slot = i; break; }
            if (mq[i].seen < mq[old].seen) old = i;
        }
        if (slot < 0 || now - mq[slot].seen > 400) { /* new (or back after a while): from the start */
            if (slot < 0) slot = old;
            mq[slot].key = key;
            mq[slot].t0 = now;
        }
        mq[slot].seen = now;
        int over = tw - maxw, run = over * 1000 / MQ_SPEED;
        if (run < 1) run = 1;
        Uint32 p = (now - mq[slot].t0) % (Uint32)(2 * (MQ_PAUSE + run));
        if (p < MQ_PAUSE) off = 0;
        else if (p < (Uint32)(MQ_PAUSE + run)) off = over * (int)(p - MQ_PAUSE) / run;
        else if (p < (Uint32)(2 * MQ_PAUSE + run)) off = over;
        else off = over - over * (int)(p - 2 * MQ_PAUSE - run) / run;
    }
    int l = clip_l, r = clip_r;
    clip_l = x > l ? x : l;
    clip_r = x + maxw < r ? x + maxw : r;
    text(x - off, y, sc, c, s);
    clip_l = l;
    clip_r = r;
    return x + maxw;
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

/* name, landing frequency, mode, whole band lo..hi (Hz). On the dongle a band jump centres
 * the tuner on the band when it fits in the tuner window, so the whole band is on screen. */
typedef struct { const char *name; long long hz; int mode; long long lo, hi; } band_def;
static const band_def bands[] = {
    { "LW",       198000, M_AM,    148500,   283500 },
    { "MW",       999000, M_AM,    531000,  1602000 },
    { "160M HAM", 1840000, M_LSB,  1800000,  2000000 },
    { "120M",     2400000, M_AM,   2300000,  2495000 },
    { "90M",      3250000, M_AM,   3200000,  3400000 },
    { "80M HAM",  3700000, M_LSB,  3500000,  3900000 },
    { "60M",      4900000, M_AM,   4750000,  5060000 },
    { "WWV 5",    5000000, M_AM,   4990000,  5010000 },
    { "49M",      6000000, M_AM,   5900000,  6200000 },
    { "40M HAM",  7100000, M_LSB,  7000000,  7300000 },
    { "41M",      7300000, M_AM,   7200000,  7450000 },
    { "31M",      9650000, M_AM,   9400000,  9900000 },
    { "WWV 10",  10000000, M_AM,   9990000, 10010000 },
    { "30M HAM", 10120000, M_USB, 10100000, 10150000 },
    { "25M",     11850000, M_AM,  11600000, 12100000 },
    { "22M",     13700000, M_AM,  13570000, 13870000 },
    { "20M HAM", 14200000, M_USB, 14000000, 14350000 },
    { "19M",     15400000, M_AM,  15100000, 15830000 },
    { "16M",     17700000, M_AM,  17480000, 17900000 },
    { "17M HAM", 18120000, M_USB, 18068000, 18168000 },
    { "15M HAM", 21200000, M_USB, 21000000, 21450000 },
    { "13M",     21600000, M_AM,  21450000, 21850000 },
    { "CB 11M",  27185000, M_AM,  26965000, 27405000 },
    { "10M HAM", 28500000, M_USB, 28000000, 29700000 },
};
#define NBANDS (int)(sizeof bands / sizeof bands[0])

/* Local RTL-SDR (LW to 1.766 GHz): the whole HF list above, then these.
 * Voice / listenable bands only; frequencies in ascending order. Bands wider than the
 * tuner window (FM, airband, 2 m ...) are seen whole with the wide view (zoom out). */
static const band_def vhf_bands[] = {
    { "6M HAM",       50125000, M_USB,   50000000,   54000000 },
    { "FM RADIO",     98700000, M_WFM,   87500000,  108000000 },
    { "AIRBAND",     118000000, M_AM,   118000000,  137000000 },
    { "AIR GUARD",   121500000, M_AM,   121000000,  122000000 }, /* aviation emergency */
    { "2M HAM",      145000000, M_NFM,  144000000,  148000000 },
    { "ISS VOICE",   145800000, M_NFM,  145790000,  145810000 }, /* space station downlink */
    { "MARINE 16",   156800000, M_NFM,  156000000,  157450000 }, /* marine distress / calling */
    { "MARINE WX",   162400000, M_NFM,  162400000,  162550000 }, /* weather radio (US/CA) */
    /* military aviation, AM, 25 kHz (NTIA: 225-328.6 and 335.4-399.9 MHz for NATO / allied
     * military). Outside the Americas parts of it are other things - see ams_region below. */
    { "MIL AIR",     243000000, M_AM,   225000000,  400000000 },
    { "MIL GUARD",   243000000, M_AM,   242950000,  243050000 }, /* military aviation emergency */
    { "70CM HAM",    433500000, M_NFM,  430000000,  440000000 },
    { "ISM 433",     433920000, M_AM,   433050000,  434790000 }, /* car keys, weather sensors */
    { "PMR446",      446006250, M_NFM,  446000000,  446200000 }, /* licence-free walkie-talkies */
    { "FRS/GMRS",    462562500, M_NFM,  462550000,  467725000 },
    { "ISM 868",     868300000, M_NFM,  863000000,  870000000 },
    { "ISM 915",     915000000, M_NFM,  902000000,  928000000 },
    { "ADS-B 1090", 1090000000, M_AM,  1089000000, 1091000000 }, /* aircraft transponders (clicks) */
    { "23CM HAM",   1296000000, M_NFM, 1240000000, 1300000000 },
};
#define NVHF (int)(sizeof vhf_bands / sizeof vhf_bands[0])

/* AMS only (Auto mode + step): regional FM broadcast outside the 87.5-108 MHz FM RADIO band.
 * H log 2026-12-22, Japan SpyServer at 84.7 MHz: AMS said "not inside a known band" every
 * time (Japan FM is 76-95 MHz). Not in the L1/R1 list: the dongle would get empty band pages. */
/* Also the VHF/UHF gaps between the named bands: nearly all two-way radio there is NFM
 * (taxis, utilities, police/fire, business radio, weather satellites); there AMS used to keep
 * the old mode (AM from MIL AIR / AIRBAND). Named bands always win over these. */
static const band_def ams_extra[] = {
    { "FM RADIO", 70000000, M_WFM, 65800000, 74000000 }, /* OIRT (Eastern Europe) */
    { "FM RADIO", 82000000, M_WFM, 76000000, 87500000 }, /* Japan 76-95, Brazil eFM / China 76-87.5 */
    { "VHF LOW RADIO",    40000000, M_NFM,  29700000,  50000000 }, /* land mobile 30-50 MHz */
    { "VHF RADIO",       137500000, M_NFM, 137000000, 144000000 }, /* weather satellites, land mobile */
    { "VHF RADIO",       160000000, M_NFM, 148000000, 174000000 }, /* land mobile, marine, pagers */
    { "VHF RADIO / MICS", 200000000, M_NFM, 174000000, 225000000 }, /* wireless mics (US 169-216), land mobile */
    { "UHF RADIO",       410000000, M_NFM, 400000000, 430000000 }, /* land mobile, public safety, radiosondes */
    { "UHF RADIO",       460000000, M_NFM, 440000000, 470000000 }, /* land mobile, business radio */
    { "UHF 800-900 RADIO", 851000000, M_NFM, 806000000, 960000000 }, /* trunked land mobile */
};
static const band_def *ams_extra_at(long long f)
{
    for (int i = 0; i < (int)(sizeof ams_extra / sizeof ams_extra[0]); i++)
        if (f >= ams_extra[i].lo && f < ams_extra[i].hi) return &ams_extra[i];
    return NULL;
}

/* Band list for L1/R1: HF on KiwiSDR, HF + VHF/UHF on the local dongle. */
static int is_rtl(void);
static int is_iq(void); /* the local dongle or a SpyServer: both demodulated here (rtl.c) */
static int band_count(void) { return is_iq() ? NBANDS + NVHF : NBANDS; }
static const band_def *band_at(int i)
{
    if (!is_iq()) return &bands[i];
    return i < NBANDS ? &bands[i] : &vhf_bands[i - NBANDS];
}
#define KIWI_MAX_ZOOM 10 /* the KiwiSDR waterfall is too slow to see above zoom 10 (~29 kHz wide) */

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
    int sql_lo, sql_hi; /* dBm of squelch levels 1 and 15 (Settings > Squelch parameters); 0 = not set */
    volatile int stt;   /* speech-to-text captions on (X toggles; off at start) */
    char stt_lang[64];  /* language model in use (Settings > Speech to text) */
    int stt_large;      /* 1 = big captions (Select + X) */
    int autorc;         /* 1 = reconnect by itself when the receiver connection drops (Settings; off by default) */
    int rc_tries;       /* reconnect attempts: 1..3, RC_ALWAYS = keep trying */
    int toasts;         /* 1 = show pop-up (toast) messages (Settings; on by default; always logged) */
    int vol_osd;        /* 1 = Settings > Volume overlay: the volume pill at the bottom (0 = "VOL nn" / MUTE in the bar) */
    int scr_timer;      /* Settings > Screen off timer: index in scr_timer_s[] (0 = never, the default) */
    int fav_sort;       /* Favourites page order (X cycles, FS_*), saved as fav_sort= */
    int menu_local_shut, menu_online_shut; /* main menu sections collapsed (A on the heading); collapsed by default */
    int fav_stn_open, fav_rx_open; /* Favourites sections STATIONS / RECEIVERS expanded (collapsed by default) */
    int menu_fav_shut;  /* main menu FAVOURITES category collapsed (default) */
    int rtl_gain, rtl_rate, rtl_ppm; /* local dongle: gain in tenths of dB (-1 = auto), samples/s, ppm */
    int ssh_on;         /* Settings > SSH server (remote.c; off by default) */
    int web_mute;       /* Debugging > mute the device while the live monitor page plays the sound */
    int web_on;         /* Settings > Live monitor web page (remote.c; off by default) */
    char remote_pin[8]; /* PIN for the live monitor (made once, saved) */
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
    char my_place[64];     /* e.g. "Tokyo, Japan" */
    int loc_auto;          /* 1 = look up my_lat/my_lon from the IP address at start */
    server_def list[32];
    int nlist;
} st;
/* Settings > Screen off timer choices (seconds; 0 = never) */
static const int scr_timer_s[] = { 0, 15, 30, 60, 180, 300 };
#define SCR_TIMER_N ((int)(sizeof scr_timer_s / sizeof scr_timer_s[0]))
static Uint32 last_input; /* last button press / stick move (screen off timer) */
/* ATS (auto scan) on/off: off by default, remembered in settings.cfg as "ats" */
static int ats_on;

/* ------------------------------------------------------------------ input */

enum {
    A_LEFT, A_RIGHT, A_UP, A_DOWN, A_A, A_B, A_X, A_Y, A_L1, A_R1, A_L2, A_R2,
    A_SELECT, A_START, A_MENU, A_VOLUP, A_VOLDN, A_COUNT
};
/* Joystick button numbers come from the layout shared by all our apps (btnmap.h:
 * RG35XX Plus / RG35XX H / custom, saved in Roms/APPS/buttons.cfg). The A_*
 * order above is the same as BM_*. D-pad arrives as hat 0. */
#include "btnmap.h"
#define CTL_SUBGROUP_FROM 2 /* sections 2.. (mode, favourites ..., local dongle) are all the radio screen */
#include "controls.h"
_Static_assert((int)A_VOLDN == (int)BM_VOLDN && (int)A_COUNT == (int)BM_L3, "A_* must match BM_*");
static int bm_text(int x, int y, int size, uint32_t c, const char *s)
{
    int sc = (size + 4) / 9;
    return text(x, y, sc < 1 ? 1 : sc, c, s);
}
static int bm_text_w(int size, const char *s)
{
    int sc = (size + 4) / 9;
    return text_w(s, sc < 1 ? 1 : sc);
}
static int bm_marquee(int x, int y, int size, uint32_t c, const char *s, int maxw, int animate)
{
    int sc = (size + 4) / 9;
    return text_marquee(x, y, sc < 1 ? 1 : sc, c, s, maxw, animate);
}
static Uint32 vol_time;       /* when the volume (or mute) was last changed: shows the volume overlay */
static Uint32 vol_limit_time; /* a VOL press at 0 / 100 that changed nothing */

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
/* the right stick's four directions come after A_COUNT (controls.h CTL_RS_*; RG35XX H only) */
#define A_RS_UP CTL_RS_UP
#define A_RS_DOWN CTL_RS_DOWN
#define A_RS_LEFT CTL_RS_LEFT
#define A_RS_RIGHT CTL_RS_RIGHT
#define A_LS_UP CTL_LS_UP /* left stick on the radio screen (elsewhere it is the D-pad) */
#define A_LS_DOWN CTL_LS_DOWN
#define A_LS_LEFT CTL_LS_LEFT
#define A_LS_RIGHT CTL_LS_RIGHT
#define A_ALL CTL_NALL
static int pressed[A_ALL];
static Uint32 press_time[A_ALL], repeat_time[A_ALL];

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
    if (!strncmp(p, "rtl", 3) && (p[3] == ' ' || !p[3] || p[3] == '\t')) { /* the local dongle */
        out->net = NET_RTL;
        snprintf(out->host, sizeof out->host, "local");
        snprintf(out->name, sizeof out->name, "RTL-SDR (this device)");
        return;
    }
    int spy = !strncmp(p, "spy ", 4) || !strncmp(p, "spyserver ", 10) || !strncmp(p, "sdr://", 6);
    if (spy) { /* Airspy SpyServer: "spy host[:port] [name]" or "sdr://host:port" (port 5555 assumed) */
        out->net = NET_SPY;
        p = !strncmp(p, "sdr://", 6) ? p + 6 : strchr(p, ' ');
        while (*p == ' ' || *p == '\t') p++;
        char *name = strpbrk(p, " \t");
        if (name) {
            *name++ = 0;
            while (*name == ' ' || *name == '\t') name++;
        }
        char *slash = strchr(p, '/');
        if (slash) *slash = 0;
        char *colon = strrchr(p, ':');
        out->port = 5555;
        if (colon) {
            *colon = 0;
            out->port = atoi(colon + 1);
        }
        snprintf(out->host, sizeof out->host, "%.199s", p);
        snprintf(out->path, sizeof out->path, "/");
        snprintf(out->name, sizeof out->name, "%.63s", (name && *name) ? name : out->host);
        return;
    }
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

/* Finishes a file written as NAME.tmp: flushed to the card, then renamed over NAME, so a
 * freeze or power loss mid-write leaves the old file, never an empty one (a freeze on
 * 2026-12-07 left rx_memory.txt at 0 bytes). */
static void safe_close(FILE *f, const char *name)
{
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", name);
    int ok = fflush(f) == 0 && !ferror(f);
    if (ok) fsync(fileno(f));
    fclose(f);
    if (ok) rename(tmp, name);
    else remove(tmp);
}

/* the last KiwiSDR and the last OpenWebRX receiver: Menu > Browse KiwiSDRs / OpenWebRX > Right
 * turns that one back on (st.server holds only the receiver in use) */
static server_def last_kiwi, last_owrx, last_spy;
static void remember_online(const server_def *s)
{
    if (!s->host[0] || s->net == NET_RTL) return;
    if (s->net == NET_OWRX) last_owrx = *s;
    else if (s->net == NET_SPY) last_spy = *s;
    else last_kiwi = *s;
}

static void format_server(const server_def *s, char *out, size_t n)
{
    if (s->net == NET_RTL) { snprintf(out, n, "rtl local  %s", s->name); return; }
    if (s->net == NET_SPY) { snprintf(out, n, "spy %s:%d  %s", s->host, s->port, s->name); return; }
    snprintf(out, n, "%s%s://%s:%d%s  %s", s->net == NET_OWRX ? "owrx " : "", s->tls ? "https" : "http",
             s->host, s->port, s->net == NET_OWRX ? s->path : "", s->name);
}

static void load_servers(void)
{
    FILE *f = fopen("servers.txt", "r");
    st.nlist = 0;
    if (!f) return;
    char line[300];
    int had_rtl = 0;
    while (fgets(line, sizeof line, f) && st.nlist < 32) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || !*p) continue;
        parse_server(p, &st.list[st.nlist]);
        if (st.list[st.nlist].net == NET_RTL) { had_rtl = 1; continue; } /* (see below) */
        st.nlist++;
    }
    fclose(f);
    /* The local dongle is never a favourite RECEIVER (it has its own place
     * under LOCAL; only its STATIONS go to Favourites). One saved by an older version is
     * taken out of servers.txt, so the file's lines and the list stay the same. */
    if (had_rtl && (f = fopen("servers.txt", "r"))) {
        FILE *o = fopen("servers.txt.tmp", "w");
        while (o && fgets(line, sizeof line, f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (!strncmp(p, "rtl", 3) && (p[3] == ' ' || p[3] == '\t' || p[3] == '\r' || p[3] == '\n' || !p[3])) continue;
            fputs(line, o);
        }
        fclose(f);
        if (o) safe_close(o, "servers.txt");
        fprintf(stderr, "[favourites] the local RTL-SDR was taken out of favourite receivers (it is under LOCAL)\n");
    }
}

/* Favourite STATIONS: a frequency + mode + filter on one receiver (any
 * kind, the local dongle too). stations.txt, one per line, in the order added:
 *   freq Hz|MODE|filter|band|receiver (same form as a servers.txt line)
 * band = the OpenWebRX band it was on (the app never switches a shared band by itself). */
#define STN_MAX 64
typedef struct { long long freq; int mode, bwi; char band[64]; server_def rx; } fav_station;
static fav_station stn[STN_MAX];
static int stn_n;
static int stn_keep_mode; /* a station was recalled: Auto mode must not change its mode on connect */

static void load_stations(void)
{
    stn_n = 0;
    FILE *f = fopen("stations.txt", "r");
    if (!f) return;
    char line[600];
    while (stn_n < STN_MAX && fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        line[strcspn(line, "\r\n")] = 0;
        char *fld[5] = { 0 }, *p = line;
        int nf = 0;
        while (nf < 4) { /* the receiver (last) may itself hold anything but '|' */
            fld[nf++] = p;
            char *bar = strchr(p, '|');
            if (!bar) break;
            *bar = 0;
            p = bar + 1;
        }
        if (nf < 4 || !*p) continue;
        fld[4] = p;
        fav_station *s = &stn[stn_n];
        memset(s, 0, sizeof *s);
        s->freq = atoll(fld[0]);
        s->mode = -1;
        for (int m = 0; m < M_COUNT; m++) if (!strcasecmp(modes[m].name, fld[1])) s->mode = m;
        s->bwi = atoi(fld[2]);
        snprintf(s->band, sizeof s->band, "%s", fld[3]);
        parse_server(fld[4], &s->rx);
        if (s->freq <= 0 || s->mode < 0 || !s->rx.host[0]) continue;
        if (s->bwi < 0 || s->bwi >= modes[s->mode].nbw) s->bwi = 0;
        stn_n++;
    }
    fclose(f);
}

static int save_stations(void)
{
    FILE *f = fopen("stations.txt.tmp", "w");
    if (!f) return 0;
    fprintf(f, "# Favourite stations (written by the app): freq Hz|mode|filter|band|receiver\n");
    for (int i = 0; i < stn_n; i++) {
        char rx[400], band[64];
        format_server(&stn[i].rx, rx, sizeof rx);
        snprintf(band, sizeof band, "%s", stn[i].band);
        for (char *q = band; *q; q++) if (*q == '|') *q = '/';
        fprintf(f, "%lld|%s|%d|%s|%s\n", stn[i].freq, modes[stn[i].mode].name, stn[i].bwi, band, rx);
    }
    safe_close(f, "stations.txt");
    return 1;
}

/* "9.650 MHz" / "882 kHz" (LW/MW in kHz, as on the dial) */
static void stn_freq_str(long long hz, char *out, size_t n)
{
    if (hz < 1800000) snprintf(out, n, "%g kHz", hz / 1e3);
    else snprintf(out, n, hz % 1000 ? "%.4f MHz" : "%.3f MHz", hz / 1e6); /* 9.650 / 14.2305 */
}

/* Squelch levels: SQL 0 = off, SQL 1..15 open the audio only when the signal is stronger
 * than this many dBm. They are spread evenly between a lowest and a highest value the user
 * sets (Settings > Squelch parameters), so 15 levels cover from weak VHF
 * signals on the dongle (noise ~-128 dBm in 12 kHz) to only very strong stations. */
#define NSQL 16
#define SQL_LO_DEF (-127)
#define SQL_HI_DEF (-50)
#define SQL_LO_MIN (-145)
#define SQL_HI_MAX (-10)
#define SQL_MIN_RANGE (NSQL - 2) /* at least 1 dB between levels */
static int sql_db[NSQL] = { -150 };
static void sql_calc(void)
{
    if (st.sql_lo < SQL_LO_MIN || st.sql_hi > SQL_HI_MAX || st.sql_hi - st.sql_lo < SQL_MIN_RANGE) { /* not set / nonsense */
        st.sql_lo = SQL_LO_DEF;
        st.sql_hi = SQL_HI_DEF;
    }
    for (int i = 1; i < NSQL; i++) sql_db[i] = (int)lround(st.sql_lo + (double)(st.sql_hi - st.sql_lo) * (i - 1) / (NSQL - 2));
}
static int rtl_rate_exp_was; /* experimental rate found in settings.cfg (reset to 2.048 at start), else 0 */
static void load_settings(void)
{
    sql_calc(); /* the normal range, also without a settings file */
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
    st.vol_osd = 1;
    st.bt_sound = 1;
    st.ap_extras = 1;
    st.rtl_gain = RTL_GAIN_BY_BAND;
    st.rtl_rate = 2048000;
    st.menu_local_shut = st.menu_online_shut = st.menu_fav_shut = 1; /* main menu LOCAL / ONLINE start collapsed */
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
        else if (!strcmp(line, "kiwi_server")) parse_server(v, &last_kiwi);
        else if (!strcmp(line, "kiwi_country")) snprintf(last_kiwi.country, sizeof last_kiwi.country, "%s", v);
        else if (!strcmp(line, "owrx_server")) parse_server(v, &last_owrx);
        else if (!strcmp(line, "owrx_country")) snprintf(last_owrx.country, sizeof last_owrx.country, "%s", v);
        else if (!strcmp(line, "spy_server")) parse_server(v, &last_spy);
        else if (!strcmp(line, "spy_country")) snprintf(last_spy.country, sizeof last_spy.country, "%s", v);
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
        else if (!strcmp(line, "ats")) ats_on = atoi(v) != 0;
        else if (!strcmp(line, "clock24")) st.clock24 = atoi(v) != 0;
        else if (!strcmp(line, "noise_filter")) st.nr = atoi(v);
        /* squelch is NOT remembered: every start is SQL 0; an old
         * "squelch=" line from one test build is ignored */
        else if (!strcmp(line, "squelch_lowest")) st.sql_lo = atoi(v);
        else if (!strcmp(line, "squelch_highest")) st.sql_hi = atoi(v);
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
        else if (!strcmp(line, "screen_off_timer")) { /* seconds, 0 = never */
            int s = atoi(v);
            st.scr_timer = 0;
            for (int i = 0; i < SCR_TIMER_N; i++) if (scr_timer_s[i] == s) st.scr_timer = i;
        }
        else if (!strcmp(line, "popup_messages")) st.toasts = atoi(v) != 0;
        else if (!strcmp(line, "volume_overlay")) st.vol_osd = atoi(v) != 0;
        else if (!strcmp(line, "fav_sort")) st.fav_sort = atoi(v);
        else if (!strcmp(line, "menu_local_collapsed")) st.menu_local_shut = atoi(v) != 0;
        else if (!strcmp(line, "menu_online_collapsed")) st.menu_online_shut = atoi(v) != 0;
        else if (!strcmp(line, "menu_favourites_collapsed")) st.menu_fav_shut = atoi(v) != 0;
        else if (!strcmp(line, "fav_stations_expanded")) st.fav_stn_open = atoi(v) != 0;
        else if (!strcmp(line, "fav_receivers_expanded")) st.fav_rx_open = atoi(v) != 0;
        else if (!strcmp(line, "rtl_gain_tenths")) st.rtl_gain = atoi(v); /* (old rtl_gain key ignored: default is now by band) */
        else if (!strcmp(line, "rtl_samplerate")) st.rtl_rate = atoi(v); /* (old rtl_rate key ignored: default became 2.048 MS/s) */
        else if (!strcmp(line, "rtl_ppm")) st.rtl_ppm = atoi(v);
        else if (!strcmp(line, "ssh_server")) st.ssh_on = atoi(v) != 0;
        else if (!strcmp(line, "live_monitor")) st.web_on = atoi(v) != 0;
        else if (!strcmp(line, "monitor_mutes_device")) st.web_mute = atoi(v) != 0;
        else if (!strcmp(line, "remote_pin")) snprintf(st.remote_pin, sizeof st.remote_pin, "%.4s", v);
        else if (!strcmp(line, "reconnect_retries")) st.rc_tries = !strcmp(v, "always") ? RC_ALWAYS : atoi(v);
        /* old btn_* lines from v0.1 are ignored: the mapping is now built in */
    }
    fclose(f);
    remember_online(&st.server); /* (older files: no kiwi_server / owrx_server) */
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
    sql_calc();
    if (st.cw_sens < MORSE_SENS_LOW || st.cw_sens > MORSE_SENS_HIGH) st.cw_sens = MORSE_SENS_NORMAL;
    if (st.cw_wpm < 0 || st.cw_wpm > 50 || (st.cw_wpm > 0 && st.cw_wpm < 5)) st.cw_wpm = 0;
    if (st.sstv_mode < -1 || st.sstv_mode >= sstv_mode_count()) st.sstv_mode = -1;
    if (st.rc_tries < 1 || st.rc_tries > RC_ALWAYS) st.rc_tries = 3;
    if (st.fav_sort < 0 || st.fav_sort > 5) st.fav_sort = 0; /* (FS_COUNT - 1; FS_* is defined further down) */
    {
        int ok = 0;
        for (int i = 0; i < RTL_NRATES; i++) ok |= st.rtl_rate == rtl_rates[i];
        if (!ok) st.rtl_rate = 2048000;
        /* an experimental rate (above 2.4 MS/s) is never carried into a new start: it made
         * the audio choppy on every launch. It can still be picked again for this session. */
        if (st.rtl_rate > RTL_RATE_STABLE_MAX) {
            rtl_rate_exp_was = st.rtl_rate;
            st.rtl_rate = 2048000;
            fprintf(stderr, "[rtl] saved sample rate %d S/s is experimental - starting at 2048000 S/s\n", rtl_rate_exp_was);
        }
    }
    /* (-1 = the old tuner-AGC step, removed: back to AUTO) */
    if (st.rtl_gain < 0 || st.rtl_gain > 500) st.rtl_gain = RTL_GAIN_BY_BAND;
    if (st.rtl_ppm < -100 || st.rtl_ppm > 100) st.rtl_ppm = 0;
}

static void save_settings(void)
{
    FILE *f = fopen("settings.cfg.tmp", "w");
    if (!f) return;
    fprintf(f, "# RG35XX SDR settings (rewritten on exit)\n");
    if (st.server.host[0]) {
        char sv[400];
        format_server(&st.server, sv, sizeof sv);
        fprintf(f, "server=%s\n", sv);
        if (st.server.country[0]) fprintf(f, "server_country=%s\n", st.server.country);
    }
    remember_online(&st.server); /* (with its looked-up country) */
    for (int k = 0; k < 3; k++) {
        static const char *const kn[3] = { "kiwi", "owrx", "spy" };
        const server_def *s = k == 2 ? &last_spy : k ? &last_owrx : &last_kiwi;
        if (!s->host[0]) continue;
        char sv[400];
        format_server(s, sv, sizeof sv);
        fprintf(f, "%s_server=%s\n", kn[k], sv);
        if (s->country[0]) fprintf(f, "%s_country=%s\n", kn[k], s->country);
    }
    fprintf(f, "ident=%s\nfreq=%lld\nmode=%d\nbw=%d\nstep=%d\nzoom=%d\nvolume=%d\nautomode=%d\nclock24=%d\n",
            st.ident, st.freq, st.mode, st.bwi, st.step, st.zoom, st.vol, st.automode, st.clock24);
    fprintf(f, "# ats 1 = auto scan (ATS) on at start\nats=%d\n", ats_on);
    fprintf(f, "# noise filter 0 = off, 1 (light) .. 5 (strong)\nnoise_filter=%d\n", st.nr);
    fprintf(f, "# squelch levels 1 .. 15 are spread evenly between these (dBm)\nsquelch_lowest=%d\nsquelch_highest=%d\n", st.sql_lo, st.sql_hi);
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
    fprintf(f, "# Settings > Screen off timer: seconds without a button press, 0 = never\n"
               "screen_off_timer=%d\n", scr_timer_s[st.scr_timer]);
    fprintf(f, "# Settings > Pop-up messages: 0 = hide all pop-up (toast) messages\n"
               "popup_messages=%d\n"
               "# Settings > Volume overlay: 1 = volume pill at the bottom while adjusting / muted\n"
               "volume_overlay=%d\n", st.toasts, st.vol_osd);
    fprintf(f, "# Favourites order (X on the Favourites page): 0 added, 1 name, 2 country, 3 distance, 4 type, 5 frequency\n"
               "fav_sort=%d\n", st.fav_sort);
    fprintf(f, "# main menu sections collapsed (1) or expanded (0)\nmenu_favourites_collapsed=%d\nmenu_local_collapsed=%d\nmenu_online_collapsed=%d\n",
            st.menu_fav_shut, st.menu_local_shut, st.menu_online_shut);
    fprintf(f, "# Favourites page sections expanded (1) or collapsed (0)\nfav_stations_expanded=%d\nfav_receivers_expanded=%d\n",
            st.fav_stn_open, st.fav_rx_open);
    fprintf(f, "# local RTL-SDR: rtl_gain_tenths in tenths of dB (-2 = AUTO by band), rtl_samplerate 250000 1024000 1536000 1792000 1920000 2048000 2160000 2400000 (2560000 2880000 3200000 experimental), rtl_ppm correction\n"
               "rtl_gain_tenths=%d\nrtl_samplerate=%d\nrtl_ppm=%d\n", st.rtl_gain, st.rtl_rate, st.rtl_ppm);
    fprintf(f, "# Settings > Debugging: ssh_server=1 runs an SSH server (port %d, or 2222 when the system holds it; keys in ssh/authorized_keys);\n"
               "# live_monitor=1 serves http://<device>:%d/?pin=<remote_pin> (live screen, buttons, log)\n"
               "# monitor_mutes_device=1: the device stays silent while the page plays the sound\n"
               "ssh_server=%d\nlive_monitor=%d\nremote_pin=%s\nmonitor_mutes_device=%d\n",
            REMOTE_SSH_PORT, REMOTE_WEB_PORT, st.ssh_on, st.web_on, st.remote_pin, st.web_mute);
    fprintf(f, "# your location, used to sort receivers by distance.\n"
               "# location_auto=1 looks it up from your internet address (ip-api.com) at start;\n"
               "# set location_auto=0 to keep my_lat/my_lon fixed.\n"
               "location_auto=%d\n",
            st.loc_auto);
    if (st.my_place[0] && !isnan(st.my_lat))
        fprintf(f, "my_lat=%.4f\nmy_lon=%.4f\nmy_place=%s\n", st.my_lat, st.my_lon, st.my_place);
    safe_close(f, "settings.cfg");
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

#define SQL_WEAK_DB (-115) /* at or below this the NFM noise squelch lets weak carriers through */
static int sql_hang;            /* samples the KiwiSDR squelch stays open after signal drops */
static volatile int sql_closed; /* for the on-screen indicator */

/* Squelch works in AM, LSB, USB and NFM (user preference). */
static int sql_mode_ok(int m) { return m == M_AM || m == M_LSB || m == M_USB || m == M_NFM; }
static int sql_active(void) { return st.sql > 0 && sql_mode_ok(st.mode); }

static kiwi *K;
static rtl *R; /* local RTL-SDR dongle */
static nr *NR;    /* noise filter (only touches the audio you hear) */
static morse *MD; /* Morse decoder */
static sstv *SV;  /* SSTV picture decoder */
static int sstv_from_file; /* dev aid: SDR_SSTV_FILE feeds a recording instead of the radio */
static int is_owrx(void);
static float r_smeter(void);

/* Queues n frames for playback (L and R may be the same buffer for mono).
 * gate = KiwiSDR squelch: frames are silenced once the hang time runs out. */
static void play_frames(const int16_t *L, const int16_t *R, int n, double rate, int gate)
{
    const int cap = (int)(sizeof ab.buf / sizeof ab.buf[0]);
    static FILE *dump; /* dev aid: SDR_AUDIO_OUT=file.raw saves what is heard (s16 mono) */
    static int dump_tried;
    if (!dump_tried) { dump_tried = 1; if (getenv("SDR_AUDIO_OUT")) dump = fopen(getenv("SDR_AUDIO_OUT"), "wb"); }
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
        if (dump) fwrite(&l, 2, 1, dump);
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

/* ---- NFM noise squelch (local dongle) ----
 * When an FM carrier stops, the demodulated audio turns into loud hiss at once,
 * most of it above the voice band. Measured with tools/nsq_test (src/dsp.c NFM):
 * above 4.5 kHz the audio sits at -15..-18 dBFS with no carrier, and at -22 dBFS
 * or (much) lower with any usable carrier, talking or silent. So that band tells
 * "carrier gone" within ~10 ms - far quicker than the S-meter (smoothed, ~0.3 s)
 * and its 0.6 s hang, which let the burst of static after each over through.
 * The audio runs NSQ_DELAY_MS late so the start of that burst, heard before the
 * detector could react, is removed as well; short fades avoid clicks. */
#define NSQ_DELAY_MS 80
#define NSQ_GONE_DB (-17.8)    /* hiss this loud: no carrier */
#define NSQ_BACK_DB (-19.5)    /* this quiet again: a carrier is back (hysteresis) */
/* Weak squelch levels (SQL 1-5, weak but readable VHF). Simulated with the app's
 * detector (2026-12-11): carrier ~0 dB over the noise open 99% (old thresholds 75%),
 * -3 dB ~50% (old 2%), pure noise 0% (as old). Looser values opened on noise 1-8%. */
#define NSQ_WEAK_GONE_DB (-17.2)
#define NSQ_WEAK_BACK_DB (-18.8)
static struct {
    double b0, b1, b2, a1, a2, x1, x2, y1, y2; /* 2nd-order high-pass at 4.5 kHz */
    double e, ea, rate;
    int carrier;
    int16_t *dl;      /* delay line */
    uint8_t *ok;      /* per delayed sample: carrier was there */
    int len, pos, primed;
    float g;          /* output gain, faded */
} nsq;

static int nsq_wanted(void)
{
    static int off = -1; /* dev aid: SDR_NSQ_OFF=1 = the old squelch only, for comparison */
    if (off < 0) off = getenv("SDR_NSQ_OFF") != NULL;
    return !off && is_iq() && st.mode == M_NFM && sql_active();
}

static void nsq_reset(double rate)
{
    if (nsq.rate != rate || !nsq.dl) {
        free(nsq.dl);
        free(nsq.ok);
        nsq.len = (int)(rate * NSQ_DELAY_MS / 1000);
        nsq.dl = calloc((size_t)nsq.len, sizeof *nsq.dl);
        nsq.ok = calloc((size_t)nsq.len, 1);
        nsq.rate = rate;
        double w = 2 * M_PI * 4500.0 / rate, c = cos(w), al = sin(w) / (2 * 0.7071), a0 = 1 + al;
        nsq.b0 = (1 + c) / 2 / a0; nsq.b1 = -(1 + c) / a0; nsq.b2 = nsq.b0;
        nsq.a1 = -2 * c / a0; nsq.a2 = (1 - al) / a0;
        nsq.ea = 1 - exp(-1.0 / (0.006 * rate)); /* 6 ms average */
    }
    if (nsq.dl) { memset(nsq.dl, 0, sizeof *nsq.dl * (size_t)nsq.len); memset(nsq.ok, 0, (size_t)nsq.len); }
    nsq.x1 = nsq.x2 = nsq.y1 = nsq.y2 = 0;
    nsq.e = 1e-4; /* starts "no carrier" */
    nsq.carrier = 0;
    nsq.pos = nsq.primed = 0;
    nsq.g = 0;
}

/* raw = demodulated audio (measured), io = what will be heard (delayed + gated in place) */
static void nsq_process(const int16_t *raw, int16_t *io, int n)
{
    const float fade = 1.0f / (float)(nsq.rate * 0.003); /* 3 ms fades */
    const int back = (int)(nsq.rate * 0.025);            /* on "gone": also drop the 25 ms before */
    const int weak = sql_db[st.sql] <= SQL_WEAK_DB;
    const double gone_db = weak ? NSQ_WEAK_GONE_DB : NSQ_GONE_DB, back_db = weak ? NSQ_WEAK_BACK_DB : NSQ_BACK_DB;
    for (int i = 0; i < n; i++) {
        double x = raw[i] / 32768.0;
        double y = nsq.b0 * x + nsq.b1 * nsq.x1 + nsq.b2 * nsq.x2 - nsq.a1 * nsq.y1 - nsq.a2 * nsq.y2;
        nsq.x2 = nsq.x1; nsq.x1 = x; nsq.y2 = nsq.y1; nsq.y1 = y;
        nsq.e += (y * y - nsq.e) * nsq.ea;
        double db = 10 * log10(nsq.e + 1e-12);
        if (nsq.carrier && db > gone_db) {
            nsq.carrier = 0;
            for (int k = 1; k <= back && k <= nsq.len; k++) nsq.ok[(nsq.pos - k + nsq.len) % nsq.len] = 0;
        } else if (!nsq.carrier && db < back_db) nsq.carrier = 1;
        /* out: the sample from NSQ_DELAY_MS ago, faded in/out by its carrier flag */
        int16_t old = nsq.primed ? nsq.dl[nsq.pos] : 0;
        int okd = nsq.primed && nsq.ok[nsq.pos];
        nsq.dl[nsq.pos] = io[i];
        nsq.ok[nsq.pos] = (uint8_t)nsq.carrier;
        if (++nsq.pos == nsq.len) { nsq.pos = 0; nsq.primed = 1; }
        nsq.g += okd ? (nsq.g < 1 ? fade : 0) : (nsq.g > 0 ? -fade : 0);
        if (nsq.g > 1) nsq.g = 1;
        if (nsq.g < 0) nsq.g = 0;
        io[i] = (int16_t)lrintf(old * nsq.g);
    }
}

static void cwh_feed(const int16_t *s, int n, double rate);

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
    cwh_feed(s, n, rate); /* (Morse decoder: finds the tone when it is turned on) */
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
    int kiwi_lv = st.server.net == NET_KIWI; /* KiwiSDR loudness match (kiwi_level) */
    const int16_t *raw = s; /* the noise squelch measures the untouched audio */
    static int nsq_on;
    int nsq_now = nsq_wanted();
    if (nsq_now && !nsq_on) nsq_reset(rate); /* fresh start (also after a rate change) */
    else if (nsq_now && nsq.rate != rate) nsq_reset(rate);
    nsq_on = nsq_now;
    if (nrl > 0 || kiwi_lv || nsq_now) {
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
    if (nsq_now && s == nrbuf) nsq_process(raw, nrbuf, n); /* NFM on the dongle: hiss after an over is cut */
    /* KiwiSDR squelch is done here: the S-meter value arrives in the same packet as
     * this audio, so they line up. OpenWebRX squelches on the server. */
    int gate = !is_owrx() && sql_active();
    if (gate && r_smeter() >= sql_db[st.sql]) sql_hang = (int)(rate * 0.6);
    play_frames(s, s, n, rate, gate);
    if (!is_owrx()) sql_closed = gate && (sql_hang <= 0 || (nsq_now && nsq.g <= 0));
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
    /* OpenWebRX+ BCFM at 48 kHz, or the dongle's own stereo decoder at 32 kHz */
    if (st.mode != M_WFM) return;
    if (is_owrx() ? fabs(rate - 48000) > 500 : !is_iq() || fabs(rate - 32000) > 500) return; /* (RDSP_AUDIO_RATE) */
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
    if (is_iq()) cnt = 0; /* the dongle knows: its stereo comes only with a locked pilot (rtl_poll) */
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
    /* live monitor sound: the page gets the sound at full level (it has its own volume and
     * mute). The device's own mute (SELECT) and volume act on the device only - the stream
     * keeps playing (user, 2026-12-22). Debugging > Live monitor > "Mute device while PC
     * listens" silences the device while a page plays, without touching the SELECT mute. */
    static int16_t web[4096 * 2];
    int web_on = remote_audio_listeners() > 0 && n <= 4096;
    const float wgain = 1.0f;
    if (web_on && st.web_mute) gain = 0.0f;

    pthread_mutex_lock(&ab.m);
    if (ab.count > rate * 8 / 10) { /* too much latency: drop down to 0.3 s */
        int drop = ab.count - rate * 3 / 10;
        ab.r = (ab.r + drop) % cap;
        ab.count -= drop;
    }
    if (ab.prebuf && ab.count < rate / 4) {
        memset(out, 0, sizeof *out * 2 * (size_t)n);
        pthread_mutex_unlock(&ab.m);
        if (web_on) remote_audio_push(out, n, rate); /* (silence keeps the page's timing) */
        return;
    }
    ab.prebuf = 0;
    for (int i = 0; i < n; i++) {
        if (ab.count == 0) {
            out[2 * i] = out[2 * i + 1] = 0;
            if (web_on) web[2 * i] = web[2 * i + 1] = 0;
            ab.prebuf = 1;
            continue;
        }
        for (int c = 0; c < 2; c++) {
            float s = ab.buf[ab.r][c];
            float v = s * gain;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[2 * i + c] = (int16_t)v;
            if (web_on) {
                float u = s * wgain;
                web[2 * i + c] = (int16_t)(u > 32767 ? 32767 : u < -32768 ? -32768 : u);
            }
        }
        ab.r = (ab.r + 1) % cap;
        ab.count--;
    }
    pthread_mutex_unlock(&ab.m);
    if (web_on) remote_audio_push(web, n, rate);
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

/* ATS fine data (src/atsfine.h): the receiver's own bins for the current view,
 * smoothed like spec[]. Written by the receiver threads, read by ats_detect. */
#define FINE_MAX 32768
static struct {
    pthread_mutex_t m;
    float v[FINE_MAX];
    int n, lines;
    double start, span;
} fine = { .m = PTHREAD_MUTEX_INITIALIZER };
static volatile int ats_fine_want; /* = ATS on */

void ats_fine_feed(const float *db, int n, double start_khz, double span_khz, float add)
{
    if (!ats_fine_want || n <= 0) return;
    int on = n > FINE_MAX ? FINE_MAX : n; /* (more than FINE_MAX: highest of each group) */
    pthread_mutex_lock(&fine.m);
    int same = fine.n == on && fabs(fine.start - start_khz) < 1e-9 && fabs(fine.span - span_khz) < 1e-9;
    for (int i = 0; i < on; i++) {
        float m;
        if (on == n) m = db[i];
        else {
            int b0 = (int)((long long)i * n / on), b1 = (int)((long long)(i + 1) * n / on);
            m = -200;
            for (int b = b0; b < b1; b++) if (db[b] > m) m = db[b];
        }
        m += add;
        /* single bins are noisier than the screen's pixels (each the highest of
         * many bins), so they are averaged over more lines than spec[] */
        fine.v[i] = same ? fine.v[i] * 0.75f + m * 0.25f : m;
    }
    fine.lines = same ? fine.lines + 1 : 1;
    fine.n = on;
    fine.start = start_khz;
    fine.span = span_khz;
    pthread_mutex_unlock(&fine.m);
}

/* ATS on a KiwiSDR (src/ats.inc): after landing on a rough station the waterfall is
 * asked for a closer look for a moment. Those lines (span kpeek_span) go to the
 * peek buffer, not the screen; late ones after the look are dropped. */
static struct {
    int active;              /* collecting */
    double span;             /* span (kHz) of the closer look's lines; 0 = none */
    double screen_span;      /* span of the screen's own lines meanwhile */
    Uint32 drop_until;       /* after the look: its late lines are dropped until then */
    float v[1024];
    int n, lines;
    double start;
} kpeek;

static void on_wf(void *user, const float *dbm, int n, double start, double span)
{
    (void)user;
    pthread_mutex_lock(&wq.m);
    if (kpeek.active && getenv("SDR_ATS_DEBUG")) fprintf(stderr, "[peek] t=%u line span %.4f start %.3f n %d (want span %.4f)\n", SDL_GetTicks(), span, start, n, kpeek.span);
    if (kpeek.active || !SDL_TICKS_PASSED(SDL_GetTicks(), kpeek.drop_until)) { /* ATS closer look (KiwiSDR) */
        if (kpeek.active && kpeek.span > 0 && fabs(span - kpeek.span) < kpeek.span * 1e-6 && n <= 1024) {
            int same = kpeek.n == n && fabs(kpeek.start - start) < 1e-9;
            for (int i = 0; i < n; i++) kpeek.v[i] = same ? kpeek.v[i] * 0.55f + dbm[i] * 0.45f : dbm[i];
            kpeek.lines = same ? kpeek.lines + 1 : 1;
            kpeek.n = n;
            kpeek.start = start;
        }
        /* only the screen's own zoom reaches the screen (late lines of any look are dropped) */
        if (fabs(span - kpeek.screen_span) > kpeek.screen_span * 1e-6) { pthread_mutex_unlock(&wq.m); return; }
    }
    if (wq.count == WFQ) { wq.r = (wq.r + 1) % WFQ; wq.count--; }
    memcpy(wq.dbm[wq.w], dbm, (size_t)n * sizeof *dbm);
    wq.n[wq.w] = n;
    wq.start[wq.w] = start;
    wq.span[wq.w] = span;
    wq.w = (wq.w + 1) % WFQ;
    wq.count++;
    pthread_mutex_unlock(&wq.m);
}

static uint32_t wf_pix[WF_HMAX][W];
static int wf_top; /* index of the newest row */
static float spec[W];
static int spec_valid;
static unsigned spec_lines; /* lines drawn at the current view's place (ATS waits for a few after a view change) */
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
    for (int y = 0; y < WF_HMAX; y++) {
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
        wf_top = (wf_top + WF_HMAX - 1) % WF_HMAX;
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
        if (!lx) spec_lines++;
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
static int menu_open, menu_sel, help_open, help_scroll;
static int quit;
static int exit_code; /* REMOTE_RESTART_CODE = the launcher starts the app again */
static Uint32 band_msg_time;
static char band_label[64];
static int owrx_gen_seen = -1;
static int owrx_first_cfg; /* next OpenWebRX band report is the one we get on connecting */

static void show_toast(const char *m);
static Uint32 toast_time; /* (defined with show_toast) */

static int is_owrx(void) { return st.server.net == NET_OWRX; }
static int is_rtl(void) { return st.server.net == NET_RTL; }
static int is_spy(void) { return st.server.net == NET_SPY; }
static int is_iq(void) { return is_rtl() || is_spy(); }
/* "band" sources: the whole span arrives at once and the app crops the waterfall
 * (OpenWebRX, and the local dongle whose tuner window works the same way) */
static int is_band(void) { return is_owrx() || is_iq(); }

static void ox_get_info(owrx_info *in) { if (is_iq()) rtl_get_info(R, in); else owrx_get_info(O, in); }
static void ox_set_view(int z, double c) { if (is_iq()) rtl_set_view(R, z, c); else owrx_set_view(O, z, c); }
static int ox_view_predict(int z, double c, double *s, double *sp)
{
    return is_iq() ? rtl_view_predict(R, z, c, s, sp) : owrx_view_predict(O, z, c, s, sp);
}
static int ox_max_zoom(void) { return is_iq() ? rtl_max_zoom(R) : owrx_max_zoom(O); }

/* ---- dongle band pages ----
 * Like the band groups of an OpenWebRX receiver: every band is cut into pages that fit
 * the dongle's tuner window, so a whole page is on screen WITH sound. L1/R1 step page by
 * page (FM 1/12, FM 2/12 ...); a narrow band (MW, a shortwave band) is one page. Tuning
 * past a page edge moves to the next page. */
/* ---- Auto: tuning step per band (ONLY while Auto is on - with Auto off
 * the step never changes, the user's earlier rule) ---- */
static const band_def *band_holding(long long f) /* narrowest built-in band (HF + VHF lists) */
{
    const band_def *best = NULL;
    for (int i = 0; i < NBANDS + NVHF; i++) {
        const band_def *b = i < NBANDS ? &bands[i] : &vhf_bands[i - NBANDS];
        if (f >= b->lo && f <= b->hi && (!best || b->hi - b->lo < best->hi - best->lo)) best = b;
    }
    return best;
}
/* MW/LW channel grid: 10 kHz in the Americas (ITU region 2), 9 kHz elsewhere; by where the
 * receiver is (the dongle: where you are) */
static int mw_step_hz(void)
{
    double lon = NAN;
    if (!is_rtl() && st.server.has_pos) lon = st.server.lon;
    else if (!isnan(st.my_lon)) lon = st.my_lon;
    return !isnan(lon) && lon < -30 && lon > -170 ? 10000 : 9000;
}
/* AMS by region: where the receiver is decides what a VHF/UHF frequency most likely carries.
 *  - outside the Americas, 380-400 MHz is land mobile / public safety (NFM; Europe: TETRA),
 *    not military aviation (e.g. a Japan SpyServer at 399.3 MHz is clear in NFM, not AM);
 *  - Asia-Pacific: cheap VHF wireless (karaoke / videoke) mics sit at 170-270 MHz, FM
 *    (e.g. 261.807 MHz is clear in NFM).
 * A region band beats a WIDER named band (MIL AIR); narrower named bands (MIL GUARD 243) still win.
 * Location unknown: only the AR_ALL lines (the ham sub-bands) apply. */
/* Also ham sub-bands whose mode differs from the band's (IARU / ARRL band plans): the FM parts
 * of 10 m and 6 m, the SSB parts at the bottom of 2 m / 70 cm / 23 cm. AMS only (not in L1/R1). */
enum { AR_ALL, AR_NOT_AMERICAS, AR_APAC };
static const struct { band_def b; int where; } ams_region[] = {
    { { "10M FM",        29600000, M_NFM,   29520000,   29700000 }, AR_ALL },
    { { "6M FM",         52525000, M_NFM,   51000000,   54000000 }, AR_ALL },
    { { "2M SSB",       144300000, M_USB,  144000000,  144500000 }, AR_ALL },
    { { "70CM SSB",     432200000, M_USB,  432000000,  432500000 }, AR_ALL },
    { { "23CM SSB",    1296200000, M_USB, 1296000000, 1296800000 }, AR_ALL },
    { { "UHF RADIO",    390000000, M_NFM,  380000000,  400000000 }, AR_NOT_AMERICAS },
    { { "WIRELESS MICS", 230000000, M_NFM, 170000000,  270000000 }, AR_APAC },
};
static const band_def *ams_region_at(long long f)
{
    double lon = NAN;
    if (!is_rtl() && st.server.has_pos) lon = st.server.lon;
    else if (!isnan(st.my_lon)) lon = st.my_lon;
    int known = !isnan(lon), americas = known && lon < -30 && lon > -170, apac = known && (lon >= 60 || lon <= -170);
    const band_def *best = NULL;
    for (size_t i = 0; i < sizeof ams_region / sizeof ams_region[0]; i++) {
        const band_def *b = &ams_region[i].b;
        int w = ams_region[i].where;
        if (w == AR_NOT_AMERICAS && (!known || americas)) continue;
        if (w == AR_APAC && !apac) continue;
        if (f >= b->lo && f < b->hi && (!best || b->hi - b->lo < best->hi - best->lo)) best = b;
    }
    return best;
}
/* the named band found at f (or NULL) -> what AMS goes by: a regional band if it is narrower,
 * else the named band, else the AMS-only fallback ranges (regional FM, NFM land mobile) */
static const band_def *auto_band_at(long long f);
static const band_def *ams_pick(const band_def *named, long long f)
{
    const band_def *r = ams_region_at(f), *h = band_holding(f);
    /* a narrower named band inside (ISM 433 in the dongle's 70CM page, MIL GUARD 243.0 in the mic range) */
    if (h && named && h->hi - h->lo < named->hi - named->lo) named = h;
    if (r && (!named || r->hi - r->lo < named->hi - named->lo)) return r;
    return named ? named : ams_extra_at(f);
}
static int band_step_hz(long long f, int mode)
{
    const band_def *b = band_holding(f);
    const char *n = b ? b->name : "";
    if (mode == M_WFM) return 100000;
    if (mode == M_USB || mode == M_LSB) return 1000;
    if (mode == M_CW) return 100;
    if (mode == M_NFM) return strstr(n, "MARINE") ? 25000 : 12500;
    /* AM (and SAM) */
    if (!strcmp(n, "LW")) return 9000;
    if (!strcmp(n, "MW") || (!b && f < 1800000)) return mw_step_hz();
    if (strstr(n, "CB")) return 10000;
    if (f < 30000000) return 5000;  /* SW broadcast */
    return 25000;                   /* airband and the rest of VHF/UHF AM */
}
/* sets the step for the band at the dial and nudges a slightly-off frequency onto its channel
 * (only within 20% of a step: never jumps to another channel; SSB/CW are never moved) */
static Uint32 ams_flash_t; /* when Auto last set mode / step: the AMS badge flashes */
#define AMS_FLASH_MS 2000
static int spy_shared(double *lo, double *hi);
static void auto_step(void)
{
    if (!st.automode) return;
    ams_flash_t = SDL_GetTicks();
    if (!ams_flash_t) ams_flash_t = 1;
    int hz = band_step_hz(st.freq, st.mode);
    for (int i = 0; i < NSTEPS; i++) if (steps[i] == hz) st.step = i;
    if (st.mode == M_USB || st.mode == M_LSB || st.mode == M_CW) return;
    long long grid = st.mode == M_WFM ? 50000 : hz; /* FM: 50 kHz grid (some countries use .x5 MHz) */
    long long near = (st.freq + grid / 2) / grid * grid;
    double wlo, whi; /* shared SpyServer: never onto a channel outside the window (H log: the dial
                      * at the 399.2775 edge was snapped to 399.275, clamped back, again each press) */
    if (spy_shared(&wlo, &whi) && (near < (long long)wlo || near > (long long)whi)) return;
    if (llabs(near - st.freq) * 5 <= grid && near != st.freq) {
        fprintf(stderr, "[auto] %lld Hz snapped to the %lld Hz channel grid: %lld Hz\n", st.freq, grid, near);
        st.freq = near;
    }
}

typedef struct { const band_def *b; long long lo, hi; int k, n; } rtl_page;
static rtl_page rpages[2048]; /* (was 160: at 2 MS/s the list, L1/R1 and ATS ended at 433 MHz; 0.25 MS/s needs ~1500) */
static int nrpages, rpage_rate, rpage_cur = -1;

static void rtl_pages_build(void)
{
    if (nrpages && rpage_rate == st.rtl_rate) return;
    rpage_rate = st.rtl_rate;
    nrpages = 0;
    long long pw_max = (long long)(st.rtl_rate * 0.85); /* leaves the rolled-off window edges unused */
    for (int i = 0; i < band_count(); i++) {
        const band_def *b = band_at(i);
        long long w = b->hi - b->lo;
        int n = w <= pw_max ? 1 : (int)((w + pw_max - 1) / pw_max);
        for (int k = 0; k < n && nrpages < (int)(sizeof rpages / sizeof rpages[0]); k++) {
            rtl_page *p = &rpages[nrpages++];
            p->b = b;
            p->lo = b->lo + w * k / n;
            p->hi = b->lo + w * (k + 1) / n;
            p->k = k;
            p->n = n;
        }
    }
    /* by frequency (a band inside another, like AIR GUARD in AIRBAND, sorts between its pages) */
    for (int i = 1; i < nrpages; i++)
        for (int j = i; j > 0 && (rpages[j].lo < rpages[j - 1].lo ||
                                  (rpages[j].lo == rpages[j - 1].lo && rpages[j].hi < rpages[j - 1].hi)); j--) {
            rtl_page t = rpages[j]; rpages[j] = rpages[j - 1]; rpages[j - 1] = t;
        }
    rpage_cur = -1;
}

/* the page the dial is on: the current one while it still holds the dial, else the
 * narrowest page holding it; -1 = between bands */
static int rtl_page_of(long long f)
{
    rtl_pages_build();
    if (rpage_cur >= 0 && rpage_cur < nrpages && f >= rpages[rpage_cur].lo && f <= rpages[rpage_cur].hi) return rpage_cur;
    int best = -1;
    for (int i = 0; i < nrpages; i++)
        if (f >= rpages[i].lo && f <= rpages[i].hi &&
            (best < 0 || rpages[i].hi - rpages[i].lo < rpages[best].hi - rpages[best].lo)) best = i;
    return best;
}

static void rtl_page_label(int i, char *out, size_t n)
{
    const rtl_page *p = &rpages[i];
    char num[16] = "", rng[48];
    if (p->n > 1) snprintf(num, sizeof num, " %d/%d", p->k + 1, p->n);
    if (p->hi < 30000000) snprintf(rng, sizeof rng, "%lld-%lld KHZ", p->lo / 1000, p->hi / 1000);
    else snprintf(rng, sizeof rng, "%.1f-%.1f MHZ", p->lo / 1e6, p->hi / 1e6);
    snprintf(out, n, "%s%s  %s", p->b->name, num, rng);
}

/* L1/R1 on the dongle */
static void apply_tune(int force_wf);
static void rtl_page_go(int nb);
static void rtl_page_step(int dir)
{
    int cur = rtl_page_of(st.freq), nb = -1;
    if (cur >= 0) nb = cur + dir;
    else if (dir > 0) { for (int i = 0; i < nrpages; i++) if (rpages[i].lo > st.freq) { nb = i; break; } }
    else { for (int i = nrpages - 1; i >= 0; i--) if (rpages[i].hi < st.freq) { nb = i; break; } }
    if (nb < 0 || nb >= nrpages) { show_toast(dir > 0 ? "Highest band" : "Lowest band"); return; }
    rtl_page_go(nb);
}

/* tunes to page nb (L1/R1, and the band list) */
static void rtl_page_go(int nb)
{
    if (nb < 0 || nb >= nrpages) return;
    const rtl_page *p = &rpages[nb];
    rpage_cur = nb;
    long long f = p->b->hz;
    if (f < p->lo || f > p->hi) { /* the band's usual spot is on another page: the middle of this one */
        long long g = p->hi - p->lo > 1000000 ? 100000 : p->lo < 1800000 ? 9000 : 5000;
        f = (p->lo + p->hi) / 2 / g * g;
    }
    st.freq = f;
    st.mode = p->b->mode; /* the dongle's bands need very different modes (WFM / AM / NFM) */
    st.bwi = 0;
    auto_step(); /* (Auto on only) */
    rtl_page_label(nb, band_label, sizeof band_label);
    band_msg_time = SDL_GetTicks();
    apply_tune(0);
}

static int rtl_gen_seen = -1; /* dongle tuner moves seen by rtl_poll (-1 = not started) */
static int rtl_bias; /* bias-T: never saved, OFF at every start */
static void rtl_apply_settings(void)
{
    rtl_set_gain(R, st.rtl_gain);
    rtl_set_rate(R, st.rtl_rate);
    rtl_set_ppm(R, st.rtl_ppm);
    rtl_bias = 0;
    rtl_set_bias_tee(R, 0);
}


static kiwi_state r_status(char *msg, size_t n)
{
    if (is_iq()) return rtl_status(R, msg, n);
    return is_owrx() ? owrx_status(O, msg, n) : kiwi_status(K, msg, n);
}
static float r_smeter(void)
{
    if (is_iq()) return rtl_smeter_dbm(R);
    return is_owrx() ? owrx_smeter_db(O) : kiwi_smeter_dbm(K);
}

/* A SpyServer shared with another listener who controls its device: this client may tune only
 * inside the window around where that listener has it (ClientSync CanControl = 0). H log
 * 2026-12-22, Japan server: L1/R1 jumped to bands outside the window - the band's mode was set
 * (USB, AM ...) but the frequency was pulled back into the FM window, so WFM was lost - and ATS
 * found nothing more, all without a word. Now the app says so (spy_blocked: a panel when pop-ups
 * are on; the bottom bar's listeners icon turns orange always) and never switches to a band it can't reach. */
static Uint32 spy_block_t;
static double spy_block_lo, spy_block_hi;
static void show_prompt(const char *m);
static int spy_shared(double *lo, double *hi)
{
    if (!is_spy() || rtl_spy_control(R, NULL) != 0) return 0;
    return rtl_spy_range(R, lo, hi);
}
static void spy_blocked(void)
{
    double lo, hi;
    if (!spy_shared(&lo, &hi)) return;
    Uint32 now = SDL_GetTicks();
    if (!spy_block_t || now - spy_block_t > 4000)
        fprintf(stderr, "[spy] blocked: another listener controls this SpyServer, tuning only %.3f-%.3f MHz\n", lo / 1e6, hi / 1e6);
    spy_block_t = now ? now : 1;
    spy_block_lo = lo;
    spy_block_hi = hi;
}

/* Tunable range in Hz: whole HF band on a KiwiSDR, the current band (profile) on OpenWebRX. */
static void r_range(double *lo, double *hi)
{
    if (is_spy()) { /* what this SpyServer lets this client tune (0..6 GHz until it says) */
        if (!rtl_spy_range(R, lo, hi)) { *lo = 0; *hi = 6e9; }
        return;
    }
    if (is_rtl()) { *lo = RTL_MIN_HZ; *hi = RTL_MAX_HZ; return; }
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
    if (is_iq()) return modes[m].owrx != NULL; /* every mode, WFM included */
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
 * as the dial is inside it, so the scan covers exactly the view on screen
 * (ats_on is declared next to st: settings load / save it) */
static int ats_keep_view(double fk)
{
    return ats_on && disp_span > 0 && fk > disp_start + disp_span * 0.02 && fk < disp_start + disp_span * 0.98;
}
static void ats_toggle(void);
static void ats_seek(int dir, int repeat);
static void ats_poll(void);
static void ats_draw_badge(int bx, int by);

static Uint32 wf_last_send;  /* last Kiwi waterfall move sent */
static int wf_send_pending;   /* a newer one is waiting (rate limit) */
#define VIEW_EDGE 0.08        /* needle kept at least this fraction of the view from its edges */

/* Where the view centre should go for dial fk (kHz); 0 = leave the view alone. */
static int view_follow(double fk, int force, double *vc)
{
    double span = is_band() ? 0 : cur_span_khz();
    if (is_band()) {
        owrx_info in;
        ox_get_info(&in);
        span = in.samp_rate / 1000.0 / ldexp(1.0, st.ozoom); /* (negative zoom = the dongle's swept wide view) */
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
    {
        long long want = st.freq;
        if (st.freq < (long long)lo_hz) st.freq = (long long)ceil(lo_hz);
        if (st.freq > (long long)hi_hz) st.freq = (long long)hi_hz;
        if (st.freq != want && llabs(st.freq - want) > 1000) spy_blocked(); /* (a shared SpyServer: say why) */
    }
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
    if (is_iq()) {
        /* the dongle moves its tuner first if the dial left its window; the view follows
         * (a SpyServer the same way, without band pages: its stream is only ~300 kHz wide) */
        owrx_info before, after;
        rtl_get_info(R, &before);
        int pg = is_rtl() ? rtl_page_of(st.freq) : -1;
        if (pg >= 0) {
            if (pg != rpage_cur) { /* tuned onto another page by hand: say which */
                rpage_cur = pg;
                rtl_page_label(pg, band_label, sizeof band_label);
                band_msg_time = SDL_GetTicks();
            }
            rtl_center_band(R, (double)rpages[pg].lo, (double)rpages[pg].hi, (double)st.freq); /* the whole page on screen */
        }
        rtl_tune(R, fk, modes[st.mode].owrx, lo, hi);
        rtl_get_info(R, &after);
        if (after.center_hz != before.center_hz) force_wf = 1;
    }
    if (!view_follow(fk, force_wf, &vc)) {
        if (is_owrx()) owrx_tune(O, fk, modes[st.mode].owrx, lo, hi);
        else if (!is_iq()) kiwi_tune(K, fk, modes[st.mode].kiwi, lo, hi);
        return;
    }
    if (is_band()) {
        if (is_owrx()) owrx_tune(O, fk, modes[st.mode].owrx, lo, hi);
        st.wf_center_req = vc;
        ox_set_view(st.ozoom, vc * 1000); /* client-side crop: no network traffic */
        if (ox_view_predict(st.ozoom, vc * 1000, &ps, &pspan)) wf_view_predict(ps, pspan);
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
    if (!wf_send_pending || is_band() || SDL_GetTicks() - wf_last_send < 100) return;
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
static int freq_wait; /* connecting to a receiver that decides the frequency: the dial shows dashes until it answers */
#define KIWI_MIN_HZ 10000LL
#define KIWI_MAX_HZ 32000000LL /* KiwiSDRs cover 0-30 MHz (some 32) */
static char mem_key[300]; /* receiver being tracked ("" = none) */
static int mem_live;      /* its frequency is the user's (not left over from the previous receiver) */
static int mem_owrx;      /* the tracked receiver is an OpenWebRX one */
static int mem_rtl;       /* ... or the local dongle (zoom is st.ozoom for both) */
static Uint32 mem_save_t;

static void mem_key_of(const server_def *s, char *k, size_t n)
{
    if (s->net == NET_RTL) { snprintf(k, n, "rtl local"); return; }
    if (s->net == NET_SPY) { snprintf(k, n, "spy %s:%d", s->host, s->port); return; }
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
    FILE *f = fopen("rx_memory.txt.tmp", "w");
    if (!f) return;
    fprintf(f, "# Last frequency per receiver (written by the app): key|freq Hz|mode|filter|zoom|band\n");
    for (int i = 0; i < mem_n; i++)
        fprintf(f, "%s|%lld|%d|%d|%d|%s\n", mem[i].key, mem[i].freq, mem[i].mode, mem[i].bwi, mem[i].zoom, mem[i].band);
    safe_close(f, "rx_memory.txt");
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
    int zoom = mem_owrx || mem_rtl ? st.ozoom : st.zoom;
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

static void auto_on_connect(void);
static void connect_server_now(void)
{
    if (!st.server.host[0]) return;
    mem_track(); /* the receiver we are leaving keeps its frequency */
    mem_key_of(&st.server, mem_key, sizeof mem_key);
    mem_owrx = is_owrx();
    mem_rtl = is_iq();
    mem_live = 0;
    conn_pending = 0;
    freq_wait = 0;
    fprintf(stderr, "[connect] %s %s:%d%s%s (%s)\n",
            is_rtl() ? "dongle" : is_spy() ? "spyserver" : is_owrx() ? "openwebrx" : "kiwisdr",
            st.server.host, st.server.port, is_owrx() ? "/" : "", is_owrx() ? st.server.path : "", st.server.name);
    if (!is_rtl()) server_country_lookup();
    if (is_owrx()) freq_wait = 1; /* the receiver's band decides (owrx_poll); don't show the last receiver's dial */
    if (!is_owrx()) { /* KiwiSDR / dongle: back to where you were on this receiver */
        rx_mem *m = mem_find(mem_key);
        if (m && !is_iq() && (m->freq < KIWI_MIN_HZ || m->freq > KIWI_MAX_HZ)) {
            fprintf(stderr, "[memory] %s: saved %lld Hz is outside HF - ignored\n", mem_key, m->freq);
            m = NULL;
        }
        if (is_rtl()) {
            st.ozoom = 0;
            if (!m) { st.freq = 98700000; st.mode = M_WFM; st.bwi = 0; } /* first time: FM broadcast */
        } else if (is_spy()) {
            st.ozoom = 0;
            /* first time: start where the server's owner is tuned ("#owner" below, then rtl_poll), in NFM;
             * until it answers the dial shows dashes, not the last receiver's frequency */
            if (!m) { st.mode = M_NFM; st.bwi = 0; freq_wait = 1; }
        } else if (!m && (st.freq < KIWI_MIN_HZ || st.freq > KIWI_MAX_HZ)) {
            /* first time on a KiwiSDR coming from VHF: a busy HF broadcast band, not the 30 MHz edge */
            st.freq = 9650000;
            st.mode = M_AM;
            st.bwi = 0;
        }
        if (m) {
            st.freq = m->freq;
            st.mode = m->mode;
            st.bwi = m->bwi;
            if (is_iq()) st.ozoom = m->zoom < 0 ? 0 : m->zoom > rtl_max_zoom(R) ? rtl_max_zoom(R) : m->zoom; /* starts with sound */
            else if (m->zoom >= 0 && m->zoom <= 14) st.zoom = m->zoom > KIWI_MAX_ZOOM ? KIWI_MAX_ZOOM : m->zoom;
            fprintf(stderr, "[memory] %s: back to %lld Hz mode %d\n", mem_key, st.freq, st.mode);
        }
        mem_live = !(is_spy() && !m); /* a new SpyServer: remembered once it says where it is (rtl_poll) */
    }
    if (is_owrx()) {
        if (strcmp(last_conn_host, st.server.host) || last_conn_port != st.server.port) last_switch_ticks = 0;
        snprintf(last_conn_host, sizeof last_conn_host, "%s", st.server.host);
        last_conn_port = st.server.port;
        last_conn_ticks = SDL_GetTicks();
    }
    kiwi_stop(K);
    owrx_stop(O);
    rtl_stop(R);
    pthread_mutex_lock(&ab.m);
    ab.count = ab.r = ab.w = 0;
    pthread_mutex_unlock(&ab.m);
    disp_span = -1;
    wf_clear();
    st.wf_center_req = -1e12;
    pend_profile = req_profile = -1;
    sql_hang = 0;
    if (is_rtl()) {
        auto_on_connect(); /* (Auto on: the band's mode + step) */
        rtl_apply_settings();
        rtl_tune(R, st.freq / 1000.0, modes[st.mode].owrx, -100000, 100000); /* tuner starts near the dial */
        rtl_start(R, getenv("SDR_RTL_FILE")); /* dev aid: file:PATH:CENTRE_HZ:RATE */
        rtl_gen_seen = -1;
    } else if (is_spy()) {
        char src[300];
        snprintf(src, sizeof src, "spy:%s:%d%s", st.server.host, st.server.port, mem_live ? "" : "#owner");
        rtl_start(R, src);
        rtl_tune(R, st.freq / 1000.0, modes[st.mode].owrx, -6000, 6000); /* (after: the source is a SpyServer now) */
        rtl_gen_seen = -1;
    } else if (is_owrx()) {
        st.ozoom = 0;
        owrx_first_cfg = 1;
        owrx_set_view(O, 0, 0);
        owrx_start(O, st.server.host, st.server.port, st.server.path, st.server.tls);
    } else {
        if (st.mode == M_WFM) st.mode = M_AM;
        auto_on_connect(); /* (Auto on: the band's mode + step) */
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
/* a receiver you picked that has not been reached once yet. H log 2026-12-22: SpyServers
 * 106.72.217.66:5566, Sergio Corda 81.56.36.28:5555, Erba 37.247.48.92:62731 - "connect:
 * Connection timed out", retried again and again. airspy.com listed them "online", seen seconds
 * before, 0 users - but from the PC too nothing answered in 20 s: their owners' routers do not
 * let visitors in. Retrying can't help, so: no auto retries, and the bar says so. */
static int rc_never_up;
static int rc_unreachable(const char *msg)
{
    return strstr(msg, "timed out") || strstr(msg, "refused");
}

/* Connects now, or after the anti-ban gap when reconnecting to the same OpenWebRX receiver. */
static int radio_started; /* a receiver was chosen this session (nothing connects by itself at start) */
static void connect_server(void)
{
    if (!st.server.host[0]) return;
    radio_started = 1;
    remember_online(&st.server);
    if (!rc_auto) { rc_attempts = 0; rc_gave_up = 0; rc_never_up = 1; } /* a connection you asked for: fresh retries */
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

/* The receiver s is the one playing now and its connection is up or still being made
 * (then picking it again must not reconnect). A dropped one may be picked to retry. */
static int already_on(const server_def *s)
{
    if (!radio_started || s->net != st.server.net || strcasecmp(s->host, st.server.host) || s->port != st.server.port)
        return 0;
    if (s->net == NET_OWRX) {
        const char *a = s->path, *b = st.server.path;
        while (*a == '/') a++;
        while (*b == '/') b++;
        if (strcmp(a, b)) return 0;
    }
    if (conn_pending) return 1; /* OpenWebRX: waiting out the 12 s gap to this same receiver */
    char msg[160];
    kiwi_state k = r_status(msg, sizeof msg);
    return k == KIWI_CONNECTED || k == KIWI_CONNECTING;
}

/* Connects to s unless it is already playing; returns 1 if it connected. */
static int connect_to(const server_def *s)
{
    if (already_on(s)) {
        char t[120];
        snprintf(t, sizeof t, "Already listening to %.80s", s->name[0] ? s->name : s->host);
        show_toast(t);
        fprintf(stderr, "[connect] %s:%d already on - not reconnecting\n", s->host, s->port);
        return 0;
    }
    st.server = *s;
    connect_server();
    return 1;
}

/* ---- Menu power: RTL-SDR dongle, KiwiSDR or OpenWebRX - only one ON at a time
 * (one receiver plays), so turning one ON turns the others OFF. Left OFF, Right ON. */
static int rtl_present(void);
enum { PW_RTL, PW_KIWI, PW_OWRX, PW_SPY, PW_N };
static const char *const pw_name[] = { "RTL-SDR dongle", "KiwiSDR", "OpenWebRX", "SpyServer" };
static int power_on(int w)
{
    if (!radio_started || !st.server.host[0]) return 0;
    return w == PW_RTL ? is_rtl() : w == PW_OWRX ? is_owrx() : w == PW_SPY ? is_spy() : !is_iq() && !is_owrx();
}
static int power_which(void) { for (int w = 0; w < PW_N; w++) if (power_on(w)) return w; return -1; }
/* chosen but its connection dropped (or never came up): shown OFF, Right reconnects it */
static int power_dropped(int w)
{
    if (!power_on(w) || conn_pending) return 0;
    char msg[160];
    kiwi_state k = r_status(msg, sizeof msg);
    return k == KIWI_ERROR || k == KIWI_IDLE;
}
static int power_live(int w) { return power_on(w) && !power_dropped(w); }
static int power_local_on(void) { return power_on(PW_RTL); }

static void radio_power_off(void)
{
    mem_track(); /* the receiver keeps its frequency for next time */
    mem_live = 0;
    conn_pending = 0;
    rc_due = 0;
    radio_started = 0; /* also stops the Wi-Fi / Bluetooth reconnects */
    freq_wait = 0;
    kiwi_stop(K);
    owrx_stop(O);
    rtl_stop(R);
    pthread_mutex_lock(&ab.m);
    ab.count = ab.r = ab.w = 0;
    pthread_mutex_unlock(&ab.m);
    disp_span = -1;
    wf_clear();
    pend_profile = req_profile = -1;
    sql_hang = 0;
    fprintf(stderr, "[power] radio off (%s)\n", st.server.name);
}

static void power_set(int w, int on)
{
    char t[96];
    if (on && power_dropped(w)) { /* dropped: Right connects it again (with or without auto reconnect) */
        connect_server();
        snprintf(t, sizeof t, "Reconnecting to %.70s", st.server.name[0] ? st.server.name : st.server.host);
        show_toast(t);
        return;
    }
    if (on == power_on(w)) return;
    if (!on) {
        radio_power_off();
        snprintf(t, sizeof t, "%s OFF", pw_name[w]);
        show_toast(t);
        return;
    }
    int was = power_which(); /* (before st.server changes) */
    if (w == PW_RTL) {
        if (!rtl_present() && !getenv("SDR_RTL_FILE")) {
            show_toast("No RTL-SDR dongle found - plug it into a USB-C OTG port");
            return;
        }
        parse_server("rtl", &st.server);
    } else {
        const server_def *s = w == PW_OWRX ? &last_owrx : w == PW_SPY ? &last_spy : &last_kiwi;
        if (!s->host[0]) {
            snprintf(t, sizeof t, "Pick a %s first: press A to browse", pw_name[w]);
            show_toast(t);
            return;
        }
        st.server = *s;
    }
    connect_server();
    save_settings();
    if (was >= 0) snprintf(t, sizeof t, "%s ON - %s turned OFF", pw_name[w], pw_name[was]);
    else snprintf(t, sizeof t, "%s ON", pw_name[w]);
    show_toast(t);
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
        rc_never_up = 0;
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
    if (rc_never_up && rc_unreachable(msg)) { /* never reached: retrying won't open their door */
        if (!rc_gave_up) fprintf(stderr, "[reconnect] not retrying %s:%d - it has not answered once (%s)\n",
                                 st.server.host, st.server.port, msg);
        rc_gave_up = 1;
        rc_due = 0;
        return;
    }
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
    freq_wait = 0;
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
        auto_step(); /* the step changes with the band only while Auto is on */
    }
    if (first) auto_on_connect(); /* also after a restored frequency (Auto on: mode + step) */
    int cur = owrx_profile_current(O);
    if (cur >= 0) owrx_profile_name(O, cur, band_label, sizeof band_label);
    else snprintf(band_label, sizeof band_label, "%.1f MHZ", in.center_hz / 1e6);
    band_msg_time = SDL_GetTicks();
    apply_tune(1);
}

/* Local dongle: once streaming, and whenever the tuner moved to follow the dial, put
 * the waterfall view around the needle again. */
/* Field-test log: every 5 s while the dongle plays, what it hears ("so next time we are not clueless").
 * level = the S-meter reading; station = strongest bin in the passband over the noise floor. */
static void rtl_signal_log(void)
{
    static Uint32 next;
    Uint32 now = SDL_GetTicks();
    if (!is_rtl() || (int)(now - next) < 0) return;
    next = now + 5000;
    rtl_sig s;
    rtl_get_signal(R, &s);
    if (!s.ok) return;
    float su = (s.level_dbm + 127) / 6; /* S0 = -127 dBm, S9 = -73 dBm */
    char sm[16];
    if (s.level_dbm > -73) snprintf(sm, sizeof sm, "S9+%.0f", s.level_dbm + 73);
    else snprintf(sm, sizeof sm, "S%.0f", su < 0 ? 0 : su);
    int g = rtl_gain_now(R);
    char gs[16];
    if (g == -1) snprintf(gs, sizeof gs, "AGC");
    else if (g < 0) snprintf(gs, sizeof gs, "?");
    else snprintf(gs, sizeof gs, "%.1f dB", g / 10.0);
    struct tm tm;
    char ts[12] = "--:--:--";
    if (app_local_tm(&tm)) strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    fprintf(stderr, "[signal] %s %.4f MHz %s  level %.1f dBm (%s)  station %+.0f dB over noise  "
                    "noise floor %.1f dBm  gain %s  rate %.3f MS/s  overload %.2f%%%s\n",
            ts, st.freq / 1e6, modes[st.mode].name, s.level_dbm, sm, s.peak_dbm - s.floor_dbm, s.floor_dbm, gs,
            s.rate / 1e6, s.clip_pct, s.clip_pct > 1 ? " (TOO MUCH GAIN)" : "");
}

static void rtl_poll(void)
{
    rtl_signal_log();
    if (!is_iq()) return;
    /* STR on the dongle: its own stereo decoder has locked to the station's 19 kHz pilot */
    stereo_seen = st.mode == M_WFM && rtl_stereo_pilot(R);
    rtl_set_stereo(R, st.stereo);
    if (is_spy()) { /* a shared SpyServer: say so when connecting, and when control comes or goes */
        static int seen_ctl = -1, seen_chg = -1;
        int chg, ctl = rtl_spy_control(R, &chg);
        if (ctl < 0) seen_ctl = seen_chg = -1; /* (connecting) */
        else if (seen_ctl < 0 || chg != seen_chg) {
            int first_sync = seen_ctl < 0;
            seen_ctl = ctl;
            seen_chg = chg;
            if (!ctl) spy_blocked();
            else if (!first_sync) {
                spy_block_t = 0;
                show_toast("SpyServer: the other listener left - you can tune all bands now"); /* (pop-up setting decides) */
            }
        }
    }
    owrx_info in;
    rtl_get_info(R, &in);
    if (in.samp_rate <= 0 || in.gen == rtl_gen_seen) return;
    int first = rtl_gen_seen < 0;
    rtl_gen_seen = in.gen;
    if (first) {
        /* a recording (dev aid) can't follow the dial: start on what it holds;
         * a new SpyServer (freq_wait): start where its owner is tuned */
        if (freq_wait || st.freq < in.center_hz - in.samp_rate / 2 || st.freq > in.center_hz + in.samp_rate / 2) {
            freq_wait = 0;
            st.freq = (long long)in.start_hz;
            if (is_spy()) { /* a SpyServer's own frequency: the mode of the band it is in (FM broadcast: WFM) */
                const band_def *b = auto_band_at(st.freq); /* (same choice as AMS: region, Japan FM ...) */
                if (b) { st.mode = b->mode; st.bwi = 0; }
            }
        }
        mem_live = 1;
        if (is_spy()) auto_on_connect(); /* where the SpyServer put the dial (Auto on: mode + step) */
        if (is_spy()) snprintf(band_label, sizeof band_label, "SpyServer %.0f kHz stream", in.samp_rate / 1e3);
        else snprintf(band_label, sizeof band_label, "RTL-SDR %.3g MS/s", in.samp_rate / 1e6);
        band_msg_time = SDL_GetTicks();
    }
    apply_tune(1);
}

/* dir: +1 = zoom in (R2), -1 = zoom out (L2) */
static void zoom_step(int dir)
{
    int *z = is_band() ? &st.ozoom : &st.zoom;
    int maxz = is_band() ? ox_max_zoom() : KIWI_MAX_ZOOM;
    int minz = is_rtl() ? rtl_min_zoom(R) : 0; /* the dongle can sweep wider than its tuner window */
    if (*z > maxz) *z = maxz;
    int nz = *z + dir;
    if (nz < minz || nz > maxz) {
        show_toast(nz < minz ? "Zoomed out fully" : "Maximum zoom");
        return;
    }
    *z = nz;
    pthread_mutex_lock(&wq.m);
    kpeek.span = 0; /* new zoom: stop any ATS closer look, its line filter too */
    kpeek.active = 0;
    kpeek.drop_until = SDL_GetTicks();
    pthread_mutex_unlock(&wq.m);
    apply_tune(1); /* zooming re-centres the view on the needle (user's choice) */
    if (getenv("SDR_VIEW_DEBUG"))
        fprintf(stderr, "[view] zoom %d: dial %.3f -> view %.3f/%.3f\n", nz, st.freq / 1000.0, disp_start, disp_span);
    double span_khz = is_band() ? 0 : cur_span_khz();
    if (is_band()) {
        owrx_info in;
        ox_get_info(&in);
        span_khz = in.samp_rate / 1000.0 / ldexp(1.0, nz);
    }
    char m[96];
    if (nz < 0) snprintf(m, sizeof m, "Wide view %.0f MHz - sweeping, no sound. Zoom in to listen", span_khz / 1000);
    else if (span_khz >= 1000) snprintf(m, sizeof m, "Zoom %d/%d  -  %.1f MHz wide", nz, maxz, span_khz / 1000);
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

/* KiwiSDR (and other non-dongle) band nb: L1/R1 and the band list.
 * mode_always: the list always sets the band's mode (a choice by name, like the dongle) */
static void kiwi_band_go(int nb, int mode_always)
{
    if (nb < 0 || nb >= band_count()) return;
    const band_def *bd = band_at(nb);
    double wl, wh;
    long long fgo = bd->hz;
    if (spy_shared(&wl, &wh)) { /* shared SpyServer: a band outside its window can't be reached */
        if (bd->hi < wl || bd->lo > wh) { spy_blocked(); return; } /* (mode and dial stay as they are) */
        if (fgo < (long long)ceil(wl)) fgo = (long long)ceil(wl); /* the part of the band inside the window */
        if (fgo > (long long)wh) fgo = (long long)wh;
    }
    st.band = nb;
    snprintf(band_label, sizeof band_label, "%s", bd->name);
    st.freq = fgo;
    /* the dongle's bands need very different modes (WFM / AM / NFM): always set it there */
    if (st.automode || is_iq() || mode_always) {
        st.mode = bd->mode;
        st.bwi = 0;
        auto_step(); /* the step changes with the band only while Auto is on */
    }
    apply_tune(0); /* band inside the view: only the needle moves; outside: the view goes there */
    band_msg_time = SDL_GetTicks();
}

/* ---- Band list (B + Right): every band / page / server profile, pick one with A.
 * Dongle: the band pages (as L1/R1), OpenWebRX: the server's profiles, KiwiSDR: the HF bands. */
static int bl_open, bl_sel, bl_first;
enum { BL_KIWI, BL_RTL, BL_OWRX, BL_SPY };
/* (a SpyServer uses the KiwiSDR path: the band list by name, HF + VHF/UHF, mode always set) */
static int bl_kind(void) { return is_rtl() ? BL_RTL : is_owrx() ? BL_OWRX : is_spy() ? BL_SPY : BL_KIWI; }
static int bl_count(void)
{
    switch (bl_kind()) {
    case BL_RTL: rtl_pages_build(); return nrpages;
    case BL_OWRX: return owrx_profile_count(O);
    default: return band_count();
    }
}
/* name on the left, range on the right ("" for OpenWebRX profiles: only the server knows) */
static void bl_label(int i, char *name, size_t nn, char *rng, size_t rn)
{
    rng[0] = 0;
    if (bl_kind() == BL_OWRX) { owrx_profile_name(O, i, name, nn); return; }
    long long lo, hi;
    if (bl_kind() == BL_RTL) {
        const rtl_page *p = &rpages[i];
        if (p->n > 1) snprintf(name, nn, "%s %d/%d", p->b->name, p->k + 1, p->n);
        else snprintf(name, nn, "%s", p->b->name);
        lo = p->lo; hi = p->hi;
    } else {
        const band_def *b = band_at(i);
        snprintf(name, nn, "%s", b->name);
        lo = b->lo; hi = b->hi;
    }
    if (hi < 30000000) snprintf(rng, rn, "%lld-%lld KHZ", lo / 1000, hi / 1000);
    else snprintf(rng, rn, "%.1f-%.1f MHZ", lo / 1e6, hi / 1e6);
}
/* the entry the radio is on now (-1 = none) */
static int bl_current(void)
{
    switch (bl_kind()) {
    case BL_RTL: return rtl_page_of(st.freq);
    case BL_OWRX: return pend_profile >= 0 ? pend_profile : req_profile >= 0 ? req_profile : owrx_profile_current(O);
    default: {
        int best = -1;
        for (int i = 0; i < band_count(); i++) {
            const band_def *b = band_at(i);
            if (st.freq >= b->lo && st.freq <= b->hi &&
                (best < 0 || b->hi - b->lo < band_at(best)->hi - band_at(best)->lo)) best = i;
        }
        return best;
    }
    }
}
static void bandlist_toggle(void)
{
    if (bl_open) { bl_open = 0; return; }
    int n = bl_count();
    if (n <= 0) { show_toast(bl_kind() == BL_OWRX ? "Band list not received from the receiver yet" : "No bands"); return; }
    int c = bl_current();
    bl_sel = c >= 0 && c < n ? c : 0;
    bl_first = -1; /* the drawing centres the selection */
    bl_open = 1;
}
static void bandlist_choose(int i)
{
    int n = bl_count();
    if (i < 0 || i >= n) return;
    bl_open = 0;
    switch (bl_kind()) {
    case BL_RTL: rtl_page_go(i); break;
    case BL_OWRX: {
        int cur = owrx_profile_current(O);
        owrx_profile_name(O, i, band_label, sizeof band_label);
        band_msg_time = SDL_GetTicks();
        pend_profile = i == cur && req_profile < 0 ? -1 : i;
        pend_time = SDL_GetTicks() - 700; /* a deliberate choice: no idle wait, only the receiver's 12 s limit */
        break;
    }
    default: kiwi_band_go(i, 1); break;
    }
}
static void bandlist_action(int a, int repeat)
{
    int n = bl_count();
    if (n <= 0) { bl_open = 0; return; }
    const int page = 15;
    switch (a) {
    case A_UP: bl_sel = repeat && bl_sel == 0 ? 0 : (bl_sel + n - 1) % n; break; /* held: stops at the top */
    case A_DOWN: bl_sel = repeat && bl_sel == n - 1 ? n - 1 : (bl_sel + 1) % n; break;
    case A_L1: bl_sel = bl_sel - page < 0 ? 0 : bl_sel - page; break;
    case A_R1: bl_sel = bl_sel + page >= n ? n - 1 : bl_sel + page; break;
    case A_A: if (!repeat) bandlist_choose(bl_sel); break;
    case A_B: case A_MENU: case A_START: if (!repeat) bl_open = 0; break;
    }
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

/* Start + X: FM stereo / mono (WFM on the local dongle, or OpenWebRX+ receivers with BCFM). */
static void stereo_toggle(void)
{
    owrx_info in;
    if (is_owrx()) owrx_get_info(O, &in);
    if ((!is_owrx() && !is_iq()) || st.mode != M_WFM) {
        show_toast("Stereo is for FM broadcast (WFM) on the dongle, SpyServer or OpenWebRX");
        return;
    }
    if (is_owrx() && !in.has_bcfm) {
        show_toast("This receiver sends mono only (stereo needs OpenWebRX+ with BCFM)");
        return;
    }
    st.stereo = !st.stereo;
    rtl_set_stereo(R, st.stereo);
    if (st.stereo) show_toast(stereo_seen ? "STEREO" : "STEREO - plays in stereo when STR lights up");
    else show_toast("MONO");
}

static void noise_filter_set(int level)
{
    if (level < 0) level = 0;
    if (level > NR_LEVELS - 1) level = NR_LEVELS - 1;
    st.nr = level;
    save_settings(); /* remembered at once (not only on a clean exit) */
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

/* Auto: the band the dial is on sets mode + step now. Used when Auto is turned on and
 * right after connecting to a receiver (switching from a KiwiSDR on MW to an
 * OpenWebRX on FM kept the 9 kHz step - a restored frequency skipped Auto).
 * tune = also retune here (the connect paths retune themselves). Message for the toast. */
static void auto_apply(int tune, char *t, size_t tn)
{
    int m = -1;
    char band[64] = "";
    if (is_owrx()) { /* the receiver's suggestion for its current band */
        owrx_info in;
        owrx_get_info(O, &in);
        if (in.center_hz > 0 && st.freq >= in.center_hz - in.samp_rate / 2 && st.freq <= in.center_hz + in.samp_rate / 2) {
            m = mode_from_name(in.start_mod);
            int c = owrx_profile_current(O);
            if (c >= 0) owrx_profile_name(O, c, band, sizeof band);
        }
    } else { /* dongle: its page band; KiwiSDR / SpyServer: the narrowest band holding the dial;
              * then by region and the AMS-only ranges (auto_band_at) */
        const band_def *b = auto_band_at(st.freq);
        if (b) { m = b->mode; snprintf(band, sizeof band, "%s", b->name); }
    }
    if (st.cwdec || st.sstv)
        snprintf(t, tn, "Auto mode ON - mode kept while the %s decoder is on", st.cwdec ? "Morse" : "SSTV");
    else if (m < 0 || !mode_ok(m))
        snprintf(t, tn, "Auto mode ON - not inside a known band, mode kept");
    else {
        if (m != st.mode) { st.mode = m; st.bwi = 0; }
        auto_step();
        if (tune) apply_tune(0);
        int s = steps[st.step];
        char sv[16];
        if (s >= 1000) snprintf(sv, sizeof sv, "%g kHz", s / 1000.0);
        else snprintf(sv, sizeof sv, "%d Hz", s);
        snprintf(t, tn, "Auto mode ON - %s, step %s for %.40s", modes[m].name, sv, band[0] ? band : "this band");
    }
    fprintf(stderr, "[auto] %s\n", t);
}

/* the band Auto goes by at f: the dongle's page band, else the narrowest band holding f
 * (KiwiSDR / SpyServer lists); NULL = between bands. OpenWebRX has no list (its profile is the band). */
static const band_def *auto_band_at(long long f)
{
    if (is_owrx()) return NULL;
    if (is_rtl()) {
        int pg = rtl_page_of(f);
        return ams_pick(pg >= 0 ? rpages[pg].b : NULL, f);
    }
    const band_def *best = NULL;
    for (int i = 0; i < band_count(); i++) {
        const band_def *b = band_at(i);
        if (f >= b->lo && f <= b->hi && (!best || b->hi - b->lo < best->hi - best->lo)) best = b;
    }
    return ams_pick(best, f);
}

/* Left / Right tuning (AMS must also switch when tuning by hand from AIRBAND into FM
 * RADIO): Auto on, the dial moved from one band into another -> that band's mode + step.
 * Inside a band nothing changes, so a mode picked by hand there is kept. */
static void auto_on_tune(long long from)
{
    if (!st.automode || st.cwdec || st.sstv) return;
    const band_def *nb = auto_band_at(st.freq), *ob = auto_band_at(from);
    /* (same name = the same band: Japan FM 76-87.5 runs on into FM RADIO 87.5-108) */
    if (!nb || nb == ob || (ob && !strcmp(nb->name, ob->name)) || !mode_ok(nb->mode)) return;
    int changed = nb->mode != st.mode;
    if (changed) { st.mode = nb->mode; st.bwi = 0; }
    auto_step();
    char t[128], sv[16];
    int s = steps[st.step];
    if (s >= 1000) snprintf(sv, sizeof sv, "%g kHz", s / 1000.0);
    else snprintf(sv, sizeof sv, "%d Hz", s);
    snprintf(t, sizeof t, "%s - %s, step %s", nb->name, modes[st.mode].name, sv);
    fprintf(stderr, "[auto] tuned into %s: %s, step %s%s\n", nb->name, modes[st.mode].name, sv, changed ? "" : " (mode was already right)");
    show_toast(t);
}

/* after connecting: Auto (if on) sets mode + step for where the receiver put the dial */
static void auto_on_connect(void)
{
    if (stn_keep_mode) { stn_keep_mode = 0; return; } /* a favourite station keeps its own mode */
    if (!st.automode) return;
    char t[128];
    auto_apply(0, t, sizeof t);
}

static void automode_toggle(void)
{
    st.automode = !st.automode;
    save_settings(); /* remembered at once, not only on a clean exit */
    if (!st.automode) { show_toast("Auto mode OFF - mode stays on band change"); return; }
    /* ON: the band the dial is on sets the mode at once, not only at the next band change */
    char t[128];
    auto_apply(1, t, sizeof t);
    show_toast(t);
}

/* The last 3 seconds of radio audio (as heard, any mode), so turning the Morse
 * decoder on can find the Morse tone you are listening to (1 s was too short: in a
 * contest the loud station is often silent for a moment and a weak one got picked). */
#define CWH_LEN 65536
static int16_t cwh_buf[CWH_LEN];
static int cwh_pos, cwh_fill;
static double cwh_rate;
static pthread_mutex_t cwh_mx = PTHREAD_MUTEX_INITIALIZER;

static void cwh_feed(const int16_t *s, int n, double rate)
{
    pthread_mutex_lock(&cwh_mx);
    if (rate != cwh_rate) { cwh_rate = rate; cwh_pos = cwh_fill = 0; }
    for (int i = 0; i < n; i++) {
        cwh_buf[cwh_pos] = s[i];
        cwh_pos = (cwh_pos + 1) % CWH_LEN;
    }
    cwh_fill = cwh_fill + n > CWH_LEN ? CWH_LEN : cwh_fill + n;
    pthread_mutex_unlock(&cwh_mx);
}

/* Strongest steady tone (Hz) between lo and hi in the last 3 s of audio, 0 = none.
 * Peak-hold over short frames, so keyed Morse counts as much as a steady carrier;
 * it must stand 10 dB above the typical level in that range. */
static int cw_find_tone(int lo, int hi)
{
    static int16_t a[CWH_LEN];
    Uint32 t0 = SDL_GetTicks();
    double rate;
    int n;
    pthread_mutex_lock(&cwh_mx);
    rate = cwh_rate;
    n = cwh_fill;
    if (rate > 0) n = n < (int)(3 * rate) ? n : (int)(3 * rate);
    for (int i = 0; i < n; i++) a[i] = cwh_buf[(cwh_pos - n + i + CWH_LEN) % CWH_LEN];
    pthread_mutex_unlock(&cwh_mx);
    if (rate <= 0) return 0;
    /* Speed (this ran on every switch into CW and took seconds on the H, so cycling
     * modes lagged): average down to ~8 kHz first (tones are <= 3 kHz), the window
     * is computed once, and the maths is float. */
    static float d[CWH_LEN], win[4096];
    int D = (int)(rate / 8000);
    if (D < 1) D = 1;
    int nd = n / D;
    for (int i = 0; i < nd; i++) {
        int s = 0;
        for (int k = 0; k < D; k++) s += a[i * D + k];
        d[i] = (float)s / D;
    }
    rate /= D;
    const int fl = (int)(rate * 0.085); /* frames of ~85 ms: a dot at 40 WPM is 30 ms */
    if (fl < 64 || fl > 4096 || nd < 2 * fl) return 0;
    for (int i = 0; i < fl; i++) win[i] = 0.5f - 0.5f * cosf(2 * (float)M_PI * i / (fl - 1));
    enum { NB = 400 };
    float best[NB], cf[NB];
    int nb = 0;
    for (int f = lo; f <= hi && nb < NB; f += 10) { cf[nb] = 2 * cosf(2 * (float)M_PI * f / (float)rate); best[nb++] = 0; }
    static float fr[4096];
    for (int s0 = 0; s0 + fl <= nd; s0 += fl / 2) {
        for (int i = 0; i < fl; i++) fr[i] = d[s0 + i] * win[i];
        for (int b = 0; b < nb; b += 4) { /* 4 tones at once: the A53 runs them side by side */
            float c[4], q1[4] = {0}, q2[4] = {0};
            for (int k = 0; k < 4; k++) c[k] = b + k < nb ? cf[b + k] : 0;
            for (int i = 0; i < fl; i++) {
                float x = fr[i];
                for (int k = 0; k < 4; k++) {
                    float q0 = c[k] * q1[k] - q2[k] + x;
                    q2[k] = q1[k];
                    q1[k] = q0;
                }
            }
            for (int k = 0; k < 4 && b + k < nb; k++) {
                float p = q1[k] * q1[k] + q2[k] * q2[k] - c[k] * q1[k] * q2[k];
                if (p > best[b + k]) best[b + k] = p;
            }
        }
    }
    float sorted[NB];
    memcpy(sorted, best, sizeof(float) * (size_t)nb);
    for (int i = 1; i < nb; i++) { /* (small: insertion sort) */
        float v = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = v;
    }
    float med = sorted[nb / 2];
    int bi = 0;
    for (int b = 1; b < nb; b++) if (best[b] > best[bi]) bi = b;
    float snr = med > 0 ? 10 * log10f(best[bi] / med) : 0;
    fprintf(stderr, "[cw] tone search %d..%d Hz in %.1f s: strongest %d Hz, %.1f dB over the rest (%.0f ms)\n", lo, hi, nd / rate, lo + 10 * bi, snr, (SDL_GetTicks() - t0) * 1.0);
    return snr >= 10 ? lo + 10 * bi : 0;
}

/* Morse decoder: switches to CW with the 500 Hz filter, so only one signal gets
 * through. The Morse tone you were hearing (USB / LSB / CW) is found and tuned
 * onto the 500 Hz pitch, so it never drops out of the narrow filter (it did: a
 * station heard at 1.5 kHz in USB was outside the CW filter = silence). The step
 * becomes 100 Hz, since a 1 kHz step jumps right over the 500 Hz filter.
 * Switching off restores the previous mode, filter and step, still on that signal. */
static struct { int mode, bwi, step; } cw_prev;
static void sstv_toggle(void);

/* Going into CW from mode `from`: moves the dial onto the Morse tone heard in it
 * (USB: dial + tone, LSB: dial - tone; none found: what was at a 500 Hz tone) and
 * sets a 100 Hz step. Returns the tone found, 0 = none. Doesn't retune itself. */
static int cw_land(int from)
{
    long long sig = st.freq;
    int tone = 0;
    if (from == M_USB) { tone = cw_find_tone(200, 3000); sig = st.freq + (tone ? tone : 500); }
    else if (from == M_LSB) { tone = cw_find_tone(200, 3000); sig = st.freq - (tone ? tone : 500); }
    else if (from == M_CW) { tone = cw_find_tone(150, 1500); if (tone) sig = st.freq + tone - 500; }
    st.freq = (sig + 5) / 10 * 10;
    for (int i = 0; i < NSTEPS; i++) if (steps[i] == 100) st.step = i;
    return tone;
}

static void cwdec_toggle(void)
{
    if (!st.cwdec) {
        if (st.sstv) sstv_toggle(); /* one decoder at a time */
        cw_prev.mode = st.mode;
        cw_prev.bwi = st.bwi;
        cw_prev.step = st.step;
        morse_reset(MD);
        int tone = cw_land(st.mode);
        st.mode = M_CW;
        st.bwi = 0; /* 500 Hz */
        apply_tune(0);
        st.cwdec = 1;
        char m[96];
        if (tone) snprintf(m, sizeof m, "Morse decoder ON - on the tone at %.2f kHz", st.freq / 1000.0);
        else snprintf(m, sizeof m, "Morse decoder ON - no Morse tone heard, tune with Left/Right (100 Hz)");
        show_toast(m);
    } else {
        st.cwdec = 0;
        /* the same signal stays audible: at a 500 Hz tone in USB / LSB */
        if (cw_prev.mode == M_USB) st.freq -= 500;
        else if (cw_prev.mode == M_LSB) st.freq += 500;
        st.mode = cw_prev.mode;
        st.bwi = cw_prev.bwi;
        st.step = cw_prev.step;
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
    MI_HDR_LOCAL, MI_HDR_ONLINE, MI_LOCAL_RTL, /* main menu sections: LOCAL (own RTL-SDR) / ONLINE (Kiwi, OWRX, Spy) */
    MI_BROWSE_SPY,
    MI_HDR_STN, MI_HDR_RX, MI_STN, MI_NOSTN, /* Favourites: STATIONS / RECEIVERS sections */
    MI_HDR_FAV, /* main menu category FAVOURITES (above LOCAL / ONLINE) */
    /* (menu / settings items stay before MI_CW_DEC: the ranges below are checked with >=) */
    MI_SETTINGS, MI_CLOCK, MI_TIMESYNC, MI_TOASTS, MI_VOLOSD, MI_SCRTIMER, MI_AUTORC, MI_RC_TRIES, MI_SSH, MI_MONITOR, MI_REMOTE_INFO,
    MI_DEBUG, /* Settings > Debugging page (SSH server, live monitor) */
    MI_SSH_HOWTO, /* Debugging: "How to connect from a PC" (opens the how-to panel) */
    MI_MON_MUTE,  /* Debugging: mute the device while the live monitor page plays the sound */
    MI_BUTTONS, MI_BTN_SETUP,
    MI_WIFI, MI_BT,
    MI_WIFI_POWER, MI_WIFI_SCAN, MI_WIFI_NET, MI_WIFI_NONE,
    MI_BT_POWER, MI_BT_SOUND, MI_BT_SCAN, MI_BT_DEV, MI_BT_NONE, MI_BT_UNINSTALL,
    MI_BT_TEST,
    MI_AP_BATT, MI_AP_EARS, MI_AP_MODE, MI_AP_CA, MI_AP_DISCONNECT,
    MI_SQL, MI_SQL_LO, MI_SQL_HI, MI_SQL_STEP, MI_SQL_NOW, MI_SQL_LIST, MI_SQL_RESET,
    MI_STT, MI_STT_ON, MI_STT_SIZE, MI_STT_MAIN, MI_STT_LANG,
    MI_CW_DEC, MI_CW_CENTRE, MI_CW_AFC, MI_CW_SENS, MI_CW_WPM, MI_CW_SPACING, MI_CW_FILTER, MI_CW_TEXT, MI_CW_CLEAR,
    MI_SS_OFF, MI_SS_SAVE, MI_SS_AUTOSAVE, MI_SS_GALLERY, MI_SS_SIZE, MI_SS_MODE, MI_SS_START, MI_SS_CLEAR,
};
typedef struct { int kind, arg; } menu_item;
#define MENU_MAX 128 /* lines on one page (Favourites: 2 headings + 64 stations + 32 receivers) */

/* PG_CW and PG_SSTV are the decoders' own settings pages (Start on the decoder
 * screen); they are not part of the menu and never reopened by Menu. */
enum { PG_MAIN, PG_FAVS, PG_CW, PG_SSTV, PG_BROWSE, PG_HELP, PG_SETTINGS, PG_WIFI, PG_BT, PG_AIRPODS, PG_STT, PG_SQL, PG_STT_LANG,
       PG_DEBUG, PG_COUNT };
static char ap_page_mac[18]; /* the AirPods the AirPods page is about */
static int howto_open;         /* Debugging > How to connect from a PC: the steps panel (draw_howto) */
static int howto_port, howto_keys;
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

/* Favourites order (X on the Favourites page cycles; servers.txt itself is never reordered) */
enum { FS_ADDED, FS_NAME, FS_COUNTRY, FS_DIST, FS_TYPE, FS_FREQ, FS_COUNT };
static const char *const fav_sort_label[FS_COUNT] = { "DATE ADDED", "NAME A-Z", "COUNTRY A-Z", "DISTANCE", "TYPE", "FREQUENCY" };
static double fav_km(const server_def *s)
{
    if (!s->has_pos || isnan(st.my_lat)) return 1e9; /* unknown: last */
    double r = M_PI / 180, la1 = st.my_lat * r, la2 = s->lat * r, dl = (s->lon - st.my_lon) * r;
    double c = sin(la1) * sin(la2) + cos(la1) * cos(la2) * cos(dl);
    return 6371.0 * acos(c > 1 ? 1 : c < -1 ? -1 : c);
}
static int net_rank(int net) { return net == NET_RTL ? 3 : net == NET_OWRX ? 1 : net == NET_SPY ? 2 : 0; }
/* the same orders for stations (by their receiver; FREQUENCY and ties by frequency) */
static int stn_cmp(const void *a, const void *b)
{
    int i = *(const int *)a, j = *(const int *)b, c = 0;
    const fav_station *s = &stn[i], *t = &stn[j];
    const server_def *x = &s->rx, *y = &t->rx;
    switch (st.fav_sort) {
    case FS_ADDED: return i - j;
    case FS_NAME: c = strcasecmp(x->name, y->name); break;
    case FS_COUNTRY:
        c = (y->country[0] != 0) - (x->country[0] != 0);
        if (!c) c = strcmp(x->country, y->country);
        if (!c) c = strcasecmp(x->name, y->name);
        break;
    case FS_DIST: { double dx = x->net == NET_RTL ? 0 : fav_km(x), dy = y->net == NET_RTL ? 0 : fav_km(y); c = dx < dy ? -1 : dx > dy; break; }
    case FS_TYPE: c = net_rank(x->net) - net_rank(y->net); break;
    }
    if (!c) c = s->freq < t->freq ? -1 : s->freq > t->freq;
    return c ? c : i - j;
}
static int fav_cmp(const void *a, const void *b)
{
    int i = *(const int *)a, j = *(const int *)b, c = 0;
    const server_def *x = &st.list[i], *y = &st.list[j];
    switch (st.fav_sort) {
    case FS_FREQ: c = strcasecmp(x->name, y->name); break; /* (receivers have no frequency: by name) */
    case FS_NAME: c = strcasecmp(x->name, y->name); break;
    case FS_COUNTRY:
        c = (y->country[0] != 0) - (x->country[0] != 0); /* unknown country last */
        if (!c) c = strcmp(x->country, y->country);
        if (!c) c = strcasecmp(x->name, y->name);
        break;
    case FS_DIST: { double dx = fav_km(x), dy = fav_km(y); c = dx < dy ? -1 : dx > dy; break; }
    case FS_TYPE: /* Kiwi, OpenWebRX, SpyServer, then by name */
        c = (x->net == NET_OWRX ? 1 : x->net == NET_SPY ? 2 : 0) - (y->net == NET_OWRX ? 1 : y->net == NET_SPY ? 2 : 0);
        if (!c) c = strcasecmp(x->name, y->name);
        break;
    }
    return c ? c : i - j;
}

/* Favourites: two sections, collapsed by default; A on a heading opens / shuts it (saved).
 * Shown in the main menu under FAVOURITES. */
static int build_fav_items(menu_item *it, int n)
{
    fav_countries_fill();
    int idx[STN_MAX > 32 ? STN_MAX : 32], m = 0;
        it[n++] = (menu_item){ MI_HDR_STN, 0 };
        if (st.fav_stn_open) {
            for (int i = 0; i < stn_n; i++) idx[m++] = i;
            if (st.fav_sort != FS_ADDED) qsort(idx, (size_t)m, sizeof idx[0], stn_cmp);
            for (int i = 0; i < m; i++) it[n++] = (menu_item){ MI_STN, idx[i] }; /* arg = index in stn */
            if (!m) it[n++] = (menu_item){ MI_NOSTN, 0 };
        }
        it[n++] = (menu_item){ MI_HDR_RX, 0 };
        if (st.fav_rx_open) {
            m = 0;
            for (int i = 0; i < st.nlist && m < 32; i++) idx[m++] = i;
            if (st.fav_sort != FS_ADDED) qsort(idx, (size_t)m, sizeof idx[0], fav_cmp);
            for (int i = 0; i < m; i++) it[n++] = (menu_item){ MI_FAV, idx[i] }; /* arg = index in st.list */
            if (!m) it[n++] = (menu_item){ MI_NOFAV, 0 };
        }
        return n;
}

static int build_menu(menu_item *it)
{
    int n = 0;
    if (menu_page == PG_FAVS) return build_fav_items(it, n); /* (no longer opened from the menu: dev aid page) */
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
        static const int k[] = { MI_CLOCK, MI_TIMESYNC, MI_TOASTS, MI_VOLOSD, MI_SCRTIMER, MI_AUTORC, MI_RC_TRIES, MI_SQL, MI_WIFI, MI_BT, MI_STT,
                                 MI_BUTTONS, MI_BTN_SETUP, MI_DEBUG };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++)
            if ((k[i] != MI_BT || BT_ENABLED) && (k[i] != MI_RC_TRIES || st.autorc))
                it[n++] = (menu_item){ k[i], 0 };
        return n;
    }
    if (menu_page == PG_DEBUG) { /* SSH server + live monitor (moved here from Settings, 2026-12-22) */
        it[n++] = (menu_item){ MI_SSH, 0 };
        it[n++] = (menu_item){ MI_MONITOR, 0 };
        if (st.web_on) it[n++] = (menu_item){ MI_MON_MUTE, 0 };
        if (st.ssh_on || st.web_on) it[n++] = (menu_item){ MI_REMOTE_INFO, 0 };
        it[n++] = (menu_item){ MI_SSH_HOWTO, 0 };
        return n;
    }
    if (menu_page == PG_SQL) {
        static const int k[] = { MI_SQL_LO, MI_SQL_HI, MI_SQL_RESET, MI_SQL_NOW, MI_SQL_STEP };
        for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) it[n++] = (menu_item){ k[i], 0 };
        for (int i = 1; i < NSQL; i += 5) it[n++] = (menu_item){ MI_SQL_LIST, i }; /* arg = first level of the row */
        return n;
    }
    if (menu_page == PG_STT) {
        it[n++] = (menu_item){ MI_STT_ON, 0 };
        it[n++] = (menu_item){ MI_STT_SIZE, 0 };
        it[n++] = (menu_item){ MI_STT_MAIN, 0 };
        return n;
    }
    if (menu_page == PG_STT_LANG) {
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
    it[n++] = (menu_item){ MI_HDR_FAV, 0 }; /* FAVOURITES / LOCAL / ONLINE */
    if (!st.menu_fav_shut) n = build_fav_items(it, n);
    it[n++] = (menu_item){ MI_HDR_LOCAL, 0 };
    if (!st.menu_local_shut) it[n++] = (menu_item){ MI_LOCAL_RTL, 0 };
    it[n++] = (menu_item){ MI_HDR_ONLINE, 0 };
    if (!st.menu_online_shut) {
        /* (Favourites moved out of ONLINE to its own FAVOURITES category) */
        it[n++] = (menu_item){ MI_BROWSE_KIWI, 0 };
        it[n++] = (menu_item){ MI_BROWSE_OWRX, 0 };
        it[n++] = (menu_item){ MI_BROWSE_SPY, 0 };
        /* (Reconnect item removed, Right on a dropped receiver reconnects it) */
    }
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
    menu_item it[MENU_MAX];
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
    menu_item it[MENU_MAX];
    return build_menu(it);
}

/* An RTL-SDR dongle on USB (any RTL2832U the driver knows: Blog V3/V4, NooElec, generic
 * DVB-T ... - list in rtl.c)? Checked at most every 2 s. */
static int rtl_present(void)
{
    static Uint32 last;
    static int found;
    Uint32 now = SDL_GetTicks();
    if (last && now - last < 2000) return found;
    last = now ? now : 1;
    found = rtl_usb_present();
    return found;
}

/* squelch page: rows that only show something, the cursor skips them */
static int menu_info_row(int kind) { return kind == MI_SQL_STEP || kind == MI_SQL_NOW || kind == MI_SQL_LIST; }
static int menu_is_header(int kind)
{
    return kind == MI_HDR_LOCAL || kind == MI_HDR_ONLINE || kind == MI_HDR_FAV || kind == MI_HDR_STN || kind == MI_HDR_RX;
}
/* which Favourites section line i is in: 1 STATIONS, 2 RECEIVERS, 0 none (the heading above says) */
static int fav_section(const menu_item *it, int i)
{
    for (; i >= 0; i--) {
        int k = it[i].kind;
        if (k == MI_HDR_STN) return 1;
        if (k == MI_HDR_RX) return 2;
        if (menu_is_header(k)) return 0;
    }
    return 0;
}
/* the cursor is somewhere in the favourites (their keys: X sort, L2 remove, L2 + R2 clear) */
static int fav_area(const menu_item *it, int i) { return fav_section(it, i) || it[i].kind == MI_HDR_FAV; }
static void fav_stn_keys(char *out, size_t n); /* the buttons that save a station ("UP+X+Y") */
static void station_go(int i);
static const char *net_tag(int net) { return net == NET_RTL ? "[RTL] " : net == NET_OWRX ? "[OWRX]" : net == NET_SPY ? "[SPY] " : "[KIWI]"; }

static void menu_label(const menu_item *m, char *out, size_t n)
{
    switch (m->kind) {
    case MI_RESUME: snprintf(out, n, "Resume"); break;
    case MI_HDR_FAV:
        snprintf(out, n, "[%c] FAVOURITES - STATIONS, RECEIVERS", st.menu_fav_shut ? '+' : '-');
        break;
    case MI_HDR_LOCAL:
        snprintf(out, n, "[%c] LOCAL - YOUR RTL-SDR", st.menu_local_shut ? '+' : '-');
        break;
    case MI_HDR_ONLINE:
        snprintf(out, n, "[%c] ONLINE - INTERNET RECEIVERS", st.menu_online_shut ? '+' : '-');
        break;
    case MI_LOCAL_RTL:
        snprintf(out, n, "RTL-SDR dongle%s\t%s", rtl_present() ? " (plugged in)" : " (not found)", power_live(PW_RTL) ? "ON" : "OFF");
        break;
    case MI_BROWSE_KIWI: snprintf(out, n, "Browse KiwiSDRs (HF 0-30 MHz)\t%s", power_live(PW_KIWI) ? "ON" : "OFF"); break;
    case MI_BROWSE_OWRX: snprintf(out, n, "Browse OpenWebRX (HF+VHF+UHF)\t%s", power_live(PW_OWRX) ? "ON" : "OFF"); break;
    case MI_BROWSE_SPY: snprintf(out, n, "Browse SpyServers (HF+VHF+UHF)\t%s", power_live(PW_SPY) ? "ON" : "OFF"); break;
    case MI_FAVS: snprintf(out, n, "Favourites (%d stations, %d receivers)", stn_n, st.nlist); break;
    case MI_HDR_STN: snprintf(out, n, "[%c] STATIONS (%d)", st.fav_stn_open ? '-' : '+', stn_n); break;
    case MI_HDR_RX: snprintf(out, n, "[%c] RECEIVERS (%d)", st.fav_rx_open ? '-' : '+', st.nlist); break;
    case MI_NOSTN: {
        char k[40];
        fav_stn_keys(k, sizeof k);
        snprintf(out, n, "No stations yet (%s saves one)", k);
        break;
    }
    case MI_STN: { /* "[KIWI] 9.650 MHz AM  receiver\tCOUNTRY" */
        const fav_station *s = &stn[m->arg];
        char fq[24], cn[25];
        stn_freq_str(s->freq, fq, sizeof fq);
        snprintf(cn, sizeof cn, "%s", s->rx.country);
        cn[12] = 0;
        /* (the whole name: the menu cuts it at the edge and scrolls it on the highlighted row) */
        snprintf(out, n, "%s %s %s  %s%s%s", net_tag(s->rx.net), fq, modes[s->mode].name,
                 s->rx.net == NET_RTL ? "this device" : s->rx.name, cn[0] ? "\t" : "", cn);
        break;
    }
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
        cn[16] = 0; /* very long country names are cut, so the name keeps room */
        snprintf(out, n, "%s %s%s%s", net_tag(s->net), s->name, cn[0] ? "\t" : "", cn); /* (name scrolls when highlighted) */
        break;
    }
    case MI_NOFAV: snprintf(out, n, "No favourites yet"); break;
    case MI_RECONNECT: snprintf(out, n, "Reconnect"); break;
    case MI_SETTINGS: snprintf(out, n, "Settings  >"); break;
    case MI_CLOCK: snprintf(out, n, "Clock format\t< %s >", st.clock24 ? "24-HOUR" : "12-HOUR"); break;
    case MI_TIMESYNC: snprintf(out, n, "Set device clock from internet\t< %s >", st.timesync ? "ON" : "OFF"); break;
    case MI_TOASTS: snprintf(out, n, "Pop-up messages\t< %s >", st.toasts ? "ON" : "OFF"); break;
    case MI_VOLOSD: snprintf(out, n, "Volume overlay\t< %s >", st.vol_osd ? "ON" : "OFF"); break;
    case MI_SCRTIMER: {
        static const char *const nm[] = { "NEVER", "15 S", "30 S", "1 MIN", "3 MIN", "5 MIN" };
        snprintf(out, n, "Screen off timer\t< %s >", nm[st.scr_timer]);
        break;
    }
    case MI_AUTORC: snprintf(out, n, "Auto reconnect\t< %s >", st.autorc ? "ON" : "OFF"); break;
    case MI_BUTTONS: snprintf(out, n, "Buttons (all apps)\t< %s >", bm_layout_label()); break;
    case MI_BTN_SETUP: snprintf(out, n, "Controls (change buttons and combos)"); break;
    case MI_RC_TRIES:
        if (st.rc_tries == RC_ALWAYS) snprintf(out, n, "    Retries\t< ALWAYS >");
        else snprintf(out, n, "    Retries\t< %d >", st.rc_tries);
        break;
    case MI_SSH:
        if (st.ssh_on && !remote_ssh_running()) snprintf(out, n, "SSH server (PC access)\t< FAILED >");
        else if (st.ssh_on && !remote_ssh_keys()) snprintf(out, n, "SSH server (PC access)\t< ON - NO KEYS >");
        else snprintf(out, n, "SSH server (PC access)\t< %s >", st.ssh_on ? "ON" : "OFF");
        break;
    case MI_MONITOR:
        snprintf(out, n, "Live monitor (web page)\t< %s >",
                 !st.web_on ? "OFF" : remote_web_running() ? "ON" : "FAILED");
        break;
    case MI_REMOTE_INFO: { /* where to connect */
        char ip[48];
        remote_ip(ip, sizeof ip);
        if (!ip[0]) snprintf(out, n, "    No Wi-Fi address");
        else if (st.web_on) snprintf(out, n, "    %s:%d\tPIN %s", ip, REMOTE_WEB_PORT, st.remote_pin);
        else if (remote_ssh_port() != 22) snprintf(out, n, "    ssh -p %d root@%s", remote_ssh_port(), ip);
        else snprintf(out, n, "    ssh root@%s", ip);
        break;
    }
    case MI_SSH_HOWTO: snprintf(out, n, "How to connect from a PC  >"); break;
    case MI_MON_MUTE:
        snprintf(out, n, "    Mute device while PC listens\t< %s >", st.web_mute ? "ON" : "OFF");
        break;
    case MI_DEBUG: {
        int s = st.ssh_on, w = st.web_on;
        snprintf(out, n, "Debugging  >\t%s", s && w ? "SSH + MONITOR" : s ? "SSH ON" : w ? "MONITOR ON" : "OFF");
        break;
    }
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
        snprintf(out, n, "%s\t%s", w->name, v);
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
        snprintf(out, n, "%s\t%s", d->name, v);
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
        snprintf(out, n, "Speech to text  >\t%.20s", li >= 0 ? stt_lang_at(li)->name : "NO LANGUAGE");
        break;
    }
#define DBM FONT_d "B" FONT_m
    case MI_SQL: snprintf(out, n, "Squelch parameters  >\t%d TO %d " DBM, st.sql_lo, st.sql_hi); break;
    case MI_SQL_LO: snprintf(out, n, "Lowest (SQL 1)\t< %d " DBM " >", st.sql_lo); break;
    case MI_SQL_HI: snprintf(out, n, "Highest (SQL %d)\t< %d " DBM " >", NSQL - 1, st.sql_hi); break;
    case MI_SQL_STEP: snprintf(out, n, "Between levels\t%.1f " FONT_d "B", (double)(st.sql_hi - st.sql_lo) / (NSQL - 2)); break;
    case MI_SQL_NOW: /* live */
        if (r_status(NULL, 0) == KIWI_CONNECTED) snprintf(out, n, "Signal now\t%.0f " DBM, r_smeter());
        else snprintf(out, n, "Signal now\tNOT CONNECTED");
        break;
    case MI_SQL_LIST: {
        int a = m->arg;
        snprintf(out, n, "SQL %d-%d\t%d  %d  %d  %d  %d", a, a + 4, sql_db[a], sql_db[a + 1], sql_db[a + 2], sql_db[a + 3], sql_db[a + 4]);
        break;
    }
    case MI_SQL_RESET: snprintf(out, n, "Reset to normal (%d to %d " DBM ")", SQL_LO_DEF, SQL_HI_DEF); break;
    case MI_STT_ON: snprintf(out, n, "Captions (X)\t< %s >", st.stt ? "ON" : "OFF"); break;
    case MI_STT_SIZE: snprintf(out, n, "Caption size (SELECT+X)\t< %s >", st.stt_large ? "BIG" : "NORMAL"); break;
    case MI_STT_MAIN: {
        int li = stt_pick_lang();
        snprintf(out, n, "Live Caption  >\t%.20s", li >= 0 ? stt_lang_at(li)->name : "NONE YET");
        break;
    }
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

/* Squelch parameters changed: saved, and sent to an OpenWebRX receiver, once the button
 * has been quiet for a moment (holding it changes the value many times a second) */
static Uint32 sql_change_t;
static void sql_changed(void) { sql_change_t = SDL_GetTicks() | 1; }
static void sql_change_poll(int now)
{
    if (!sql_change_t || (!now && SDL_GetTicks() - sql_change_t < 700)) return;
    sql_change_t = 0;
    sql_sync();
    save_settings();
}

/* Settings / Wi-Fi / Bluetooth items. dir 0 = A, -1 / +1 = Left / Right. */
static void settings_item(int kind, int arg, int dir)
{
    switch (kind) {
    case MI_SQL: if (dir == 0) menu_open_page(PG_SQL); break;
    case MI_SQL_LO: /* the two stay SQL_MIN_RANGE apart: each stops at the other */
    case MI_SQL_HI:
        if (kind == MI_SQL_LO) {
            int v = st.sql_lo + dir;
            if (v >= SQL_LO_MIN && v <= st.sql_hi - SQL_MIN_RANGE) st.sql_lo = v;
        } else {
            int v = st.sql_hi + dir;
            if (v <= SQL_HI_MAX && v >= st.sql_lo + SQL_MIN_RANGE) st.sql_hi = v;
        }
        sql_calc();
        sql_changed();
        break;
    case MI_SQL_RESET:
        if (dir) break;
        st.sql_lo = SQL_LO_DEF;
        st.sql_hi = SQL_HI_DEF;
        sql_calc();
        sql_changed();
        show_toast("Squelch levels back to normal");
        break;
    case MI_SQL_STEP: case MI_SQL_NOW: case MI_SQL_LIST: break; /* (shown only) */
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
    case MI_VOLOSD:
        st.vol_osd = dir == 0 ? !st.vol_osd : dir > 0;
        save_settings();
        break;
    case MI_SCRTIMER: /* Never -> 15 s -> ... -> 5 min (A goes round, Left/Right stop at the ends) */
        if (dir == 0) st.scr_timer = (st.scr_timer + 1) % SCR_TIMER_N;
        else if (dir > 0 && st.scr_timer < SCR_TIMER_N - 1) st.scr_timer++;
        else if (dir < 0 && st.scr_timer > 0) st.scr_timer--;
        last_input = SDL_GetTicks(); /* the count starts now */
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
    case MI_SSH: {
        int on = dir == 0 ? !st.ssh_on : dir > 0;
        if (on == st.ssh_on && (!on || remote_ssh_running())) break;
        st.ssh_on = on;
        save_settings();
        if (remote_ssh_set(on) != 0) show_toast(remote_ssh_msg());
        else if (on && !remote_ssh_keys()) show_toast("SSH on - add a PC key to RG35xxSDR/ssh/authorized_keys");
        else if (on) {
            char m[64];
            snprintf(m, sizeof m, "SSH server on (port %d)", remote_ssh_port());
            show_toast(m);
        }
        break;
    }
    case MI_DEBUG: if (dir == 0) menu_open_page(PG_DEBUG); break;
    case MI_MON_MUTE:
        st.web_mute = dir == 0 ? !st.web_mute : dir > 0;
        save_settings();
        break;
    case MI_SSH_HOWTO:
        if (dir) break;
        howto_open = 1;
        howto_port = remote_ssh_port_guess(); /* (2222 on the H: its own OpenSSH holds 22) */
        howto_keys = remote_ssh_keys();
        break;
    case MI_MONITOR: {
        int on = dir == 0 ? !st.web_on : dir > 0;
        if (on == st.web_on && (!on || remote_web_running())) break;
        st.web_on = on;
        save_settings();
        if (remote_web_set(on, st.remote_pin) != 0) show_toast("Live monitor could not start (port 8090 busy?)");
        break;
    }
    case MI_REMOTE_INFO: break;
    case MI_BUTTONS:
        bm_layout_cycle(dir < 0 ? -1 : 1);
        show_toast("Button layout set for every app");
        break;
    case MI_BTN_SETUP: if (dir == 0) ctl_open(); break;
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
        rtl_stop(R);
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
    case MI_STT_MAIN: if (dir == 0) menu_open_page(PG_STT_LANG); break;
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
    menu_sel = menu_pos_on(PG_STT, MI_STT_MAIN);
    menu_open_page(PG_STT_LANG); /* the languages to download */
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
    menu_item it[MENU_MAX];
    int n = build_menu(it);
    if (i < 0 || i >= n) return;
    int k = it[i].kind;
    if (k >= MI_SS_OFF) { sstv_item(k, 0); return; }
    if (k >= MI_CW_DEC) { cw_item(k, 0); return; }
    switch (k) {
    case MI_FAVS: menu_open_page(PG_FAVS); return;
    case MI_CW: menu_open_page(PG_CW); return;
    case MI_NOFAV: case MI_NOSTN: return;
    case MI_HDR_FAV:
        st.menu_fav_shut = !st.menu_fav_shut;
        save_settings();
        return;
    case MI_HDR_STN: /* Favourites sections: open / shut, remembered; the cursor stays on the heading */
        st.fav_stn_open = !st.fav_stn_open;
        save_settings();
        return;
    case MI_HDR_RX:
        st.fav_rx_open = !st.fav_rx_open;
        save_settings();
        return;
    case MI_HDR_LOCAL: /* expand / collapse the section; the cursor stays on the heading */
        st.menu_local_shut = !st.menu_local_shut;
        save_settings();
        return;
    case MI_HDR_ONLINE:
        st.menu_online_shut = !st.menu_online_shut;
        save_settings();
        return;
    case MI_LOCAL_RTL:
        if (!rtl_present() && !getenv("SDR_RTL_FILE")) {
            show_toast("No RTL-SDR dongle found - plug it into a USB-C OTG port");
            return;
        }
        {
            server_def s;
            if (is_rtl()) s = st.server;
            else parse_server("rtl", &s);
            connect_to(&s);
        }
        break;
    case MI_SETTINGS: menu_open_page(PG_SETTINGS); return;
    }
    if (k >= MI_CLOCK && k <= MI_STT_LANG) { settings_item(k, it[i].arg, 0); return; } /* in place */
    page_sel[menu_page] = menu_sel;
    menu_open = 0;
    switch (k) {
    case MI_BROWSE_KIWI: browse_open(NET_KIWI); break; /* the list is now the page to reopen */
    case MI_BROWSE_OWRX: browse_open(NET_OWRX); break;
    case MI_BROWSE_SPY: browse_open(NET_SPY); break;
    case MI_HELP: help_open = 1; help_scroll = 0; break;
    case MI_FAV: /* connect; Menu brings you back to this line */
        last_page = menu_page;
        if (connect_to(&st.list[it[i].arg])) save_settings();
        break;
    case MI_STN: /* tune (connecting to its receiver first if needed); Menu brings you back */
        last_page = menu_page;
        station_go(it[i].arg);
        break;
    case MI_RECONNECT: last_page = PG_MAIN; connect_server(); break;
    case MI_RESUME: last_page = PG_MAIN; break;
    case MI_EXIT: fprintf(stderr, "[quit] Exit chosen in the menu\n"); quit = 1; break;
    }
}

/* ---- receiver browser ---- */

static directory kiwi_dir, owrx_dir, spy_dir;
static directory *dir_of(net_type t) { return t == NET_OWRX ? &owrx_dir : t == NET_SPY ? &spy_dir : &kiwi_dir; }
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
    directory *d = dir_of(t);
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
    menu_open = help_open = browse_open_flag = gallery_open = bl_open = 0;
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
    case PG_BROWSE: browse_open(bdir->type); break; /* same list keeps its line */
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
    if (browse_open_flag) kind = bdir->type == NET_OWRX ? MI_BROWSE_OWRX : bdir->type == NET_SPY ? MI_BROWSE_SPY : MI_BROWSE_KIWI;
    else if (help_open) kind = MI_HELP;
    else if (menu_open && menu_page == PG_FAVS) kind = MI_FAVS;
    else if (menu_open && menu_page == PG_SETTINGS) kind = MI_SETTINGS;
    if (menu_open && (menu_page == PG_CW || menu_page == PG_SSTV)) { menu_close(); return; } /* back to the decoder */
    if (menu_open && menu_page == PG_AIRPODS) { /* back to the Bluetooth page, on the AirPods line */
        page_sel[menu_page] = menu_sel;
        menu_page = PG_BT;
        menu_item it[MENU_MAX];
        int n = build_menu(it);
        menu_sel = 0;
        for (int i = 0; i < n; i++)
            if (it[i].kind == MI_BT_DEV && !strcasecmp(ns.bt[it[i].arg].mac, ap_page_mac)) menu_sel = i;
        return;
    }
    if (menu_open && menu_page == PG_STT_LANG) { /* one level up, on that line */
        page_sel[menu_page] = menu_sel;
        menu_page = PG_STT;
        menu_sel = menu_pos_on(menu_page, MI_STT_MAIN);
        return;
    }
    if (menu_open && (menu_page == PG_WIFI || menu_page == PG_BT || menu_page == PG_STT || menu_page == PG_SQL ||
                      menu_page == PG_DEBUG)) { /* back to Settings, on that line */
        int k = menu_page == PG_WIFI ? MI_WIFI : menu_page == PG_BT ? MI_BT : menu_page == PG_SQL ? MI_SQL
              : menu_page == PG_DEBUG ? MI_DEBUG : MI_STT;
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
    if (s->net == NET_RTL) return;
    directory *d = dir_of(s->net);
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
    for (int i = 0; i < stn_n; i++) if (stn[i].rx.net != NET_RTL) find_country(&stn[i].rx);
}

static void add_favourite_server(const server_def *s)
{
    if (!s->host[0]) { show_toast("Not connected to a receiver"); return; }
    if (s->net == NET_RTL) { /* it lives under LOCAL; its stations can be saved */
        char k[40], t[120];
        fav_stn_keys(k, sizeof k);
        snprintf(t, sizeof t, "The RTL-SDR is already under LOCAL - %s saves this station", k);
        show_toast(t);
        return;
    }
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

/* ---- favourite STATIONS: Up + X + Y on the radio screen saves the
 * frequency, mode and filter you are on, with its receiver; A on it in Favourites goes back
 * there (connecting to that receiver first if another one is playing). */

/* puts a frequency into a receiver's memory, so connecting to it lands there */
static void mem_put(const server_def *rx, long long freq, int mode, int bwi, const char *band)
{
    char k[300];
    mem_key_of(rx, k, sizeof k);
    mem_load();
    rx_mem *m = mem_find(k), n;
    memset(&n, 0, sizeof n);
    snprintf(n.key, sizeof n.key, "%s", k);
    n.freq = freq;
    n.mode = mode;
    n.bwi = bwi;
    n.zoom = m ? m->zoom : -1; /* the receiver's own zoom (-1 = its default) */
    snprintf(n.band, sizeof n.band, "%s", band);
    int at = m ? (int)(m - mem) : (mem_n < MEM_MAX ? mem_n++ : MEM_MAX - 1);
    memmove(&mem[1], &mem[0], sizeof mem[0] * (size_t)at);
    mem[0] = n;
    mem_dirty = 1;
    mem_write();
}

static void station_name(const fav_station *s, char *out, size_t n)
{
    char fq[24];
    stn_freq_str(s->freq, fq, sizeof fq);
    snprintf(out, n, "%s %s", fq, modes[s->mode].name);
}

static void add_station(void)
{
    char t[160], nm[48];
    if (!radio_started || !st.server.host[0]) { show_toast("Not connected to a receiver"); return; }
    if (freq_wait) { show_toast("Wait until the receiver shows its frequency"); return; }
    fav_station s;
    memset(&s, 0, sizeof s);
    s.freq = st.freq;
    s.mode = st.mode;
    s.bwi = st.bwi;
    s.rx = st.server;
    if (is_owrx()) {
        int c = owrx_profile_current(O);
        if (c >= 0) owrx_profile_name(O, c, s.band, sizeof s.band);
    }
    station_name(&s, nm, sizeof nm);
    char k1[300], k2[300];
    mem_key_of(&s.rx, k1, sizeof k1);
    for (int i = 0; i < stn_n; i++) {
        mem_key_of(&stn[i].rx, k2, sizeof k2);
        if (stn[i].freq == s.freq && stn[i].mode == s.mode && !strcmp(k1, k2)) {
            snprintf(t, sizeof t, "%s is already in favourite stations", nm);
            show_toast(t);
            return;
        }
    }
    if (stn_n >= STN_MAX) { snprintf(t, sizeof t, "Favourite stations full (%d) - remove one first", STN_MAX); show_toast(t); return; }
    stn[stn_n++] = s;
    if (!save_stations()) { stn_n--; show_toast("Could not write stations.txt"); return; }
    snprintf(t, sizeof t, "Saved station %s (START > Favourites > Stations)", nm);
    show_toast(t);
    fprintf(stderr, "[favourites] station saved: %lld Hz %s on %s\n", s.freq, modes[s.mode].name, k1);
}

static void station_go(int i)
{
    if (i < 0 || i >= stn_n) return;
    const fav_station *s = &stn[i];
    char t[160], nm[48];
    station_name(s, nm, sizeof nm);
    if (already_on(&s->rx)) { /* same receiver: just tune */
        if (is_owrx()) { /* only inside the band it is on now: the app never switches a shared band */
            owrx_info in;
            owrx_get_info(O, &in);
            if (in.center_hz > 0 && (s->freq < in.center_hz - in.samp_rate / 2 || s->freq > in.center_hz + in.samp_rate / 2)) {
                if (s->band[0]) snprintf(t, sizeof t, "%s is on band %.30s - L1/R1 to switch", nm, s->band);
                else snprintf(t, sizeof t, "%s is on another band - L1/R1 to switch", nm);
                show_toast(t);
                return;
            }
        }
        st.freq = s->freq;
        st.mode = s->mode;
        st.bwi = s->bwi;
        user_tune_time = SDL_GetTicks();
        apply_tune(1);
        snprintf(t, sizeof t, "Tuned to %s", nm);
        show_toast(t);
        return;
    }
    /* another receiver: it starts on the station (its per-receiver memory is set to it) */
    if (s->rx.net == NET_RTL && !rtl_present() && !getenv("SDR_RTL_FILE")) {
        show_toast("No RTL-SDR dongle found - plug it into a USB-C OTG port");
        return;
    }
    mem_track();  /* the receiver we leave keeps its own frequency */
    mem_live = 0; /* (so it isn't written again over what is put in below) */
    mem_put(&s->rx, s->freq, s->mode, s->bwi, s->band);
    stn_keep_mode = s->rx.net != NET_SPY; /* (a SpyServer never runs Auto on connect) */
    if (connect_to(&s->rx)) save_settings();
    snprintf(t, sizeof t, "%s - connecting to %.60s", nm, s->rx.name);
    show_toast(t);
}

static void remove_station(int k)
{
    if (k < 0 || k >= stn_n) return;
    char nm[48], t[96];
    station_name(&stn[k], nm, sizeof nm);
    fav_station keep = stn[k];
    memmove(&stn[k], &stn[k + 1], sizeof stn[0] * (size_t)(stn_n - k - 1));
    stn_n--;
    if (!save_stations()) { /* put it back */
        memmove(&stn[k + 1], &stn[k], sizeof stn[0] * (size_t)(stn_n - k));
        stn[k] = keep;
        stn_n++;
        show_toast("Could not write stations.txt");
        return;
    }
    int n = menu_count();
    if (menu_sel >= n) menu_sel = n - 1;
    snprintf(t, sizeof t, "Removed station %s", nm);
    show_toast(t);
}

/* L2 + R2 in the STATIONS section: asks first, clears on a second L2 + R2 within 4 s */
static void clear_stations_request(void)
{
    static Uint32 armed;
    Uint32 now = SDL_GetTicks();
    if (!stn_n) { show_toast("No stations to clear"); return; }
    if (armed && now - armed < 4000) {
        armed = 0;
        int had = stn_n;
        stn_n = 0;
        if (!save_stations()) { stn_n = had; show_toast("Could not write stations.txt"); return; }
        menu_sel = 0;
        show_toast("All favourite stations cleared");
        return;
    }
    armed = now;
    char m[64];
    snprintf(m, sizeof m, "Clear ALL %d stations? L2 + R2 again", stn_n);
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
            server_def s;
            entry_to_server(&bdir->e[browse_idx[browse_sel]], &s);
            dir_unlock(bdir);
            menu_close(); /* Menu brings you back to this list, on the same line */
            if (connect_to(&s)) save_settings();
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
    if (bdir->type != NET_KIWI && bdir->type != NET_SPY) return; /* only KiwiSDR and SpyServer report free slots */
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

static int cur_screen(void) { return browse_open_flag ? 1 : (menu_open || help_open || gallery_open || bl_open) ? 2 : 0; }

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

/* ---- Settings > Controls: what each button / combo does (common/controls.h, as in Audiobooks).
 * Menus, lists, the song page and the gallery keep their fixed buttons. */
/* Order here = order on the Settings > Controls page (and the same sections in Controls help).
 * The keys ("tune_down" ...) are what controls.cfg stores, so reordering is safe. */
enum {
    FN_LOCK, FN_SCREEN, FN_EXIT,
    FN_TUNE_DN, FN_TUNE_UP, FN_STEP_UP, FN_STEP_DN, FN_BAND_DN, FN_BAND_UP, FN_BANDLIST, FN_ZOOM_OUT, FN_ZOOM_IN, FN_ATS,
    FN_MODE, FN_FILTER, FN_AUTO, FN_SQL_DN, FN_SQL_UP, FN_NR_UP, FN_NR_DN, FN_STEREO, FN_MUTE,
    FN_LS_TUNE_DN, FN_LS_TUNE_UP, FN_LS_STEP_UP, FN_LS_STEP_DN, FN_LS_WCLOCK,
    FN_RS_SQL_DN, FN_RS_SQL_UP, FN_RS_NR_UP, FN_RS_NR_DN, FN_RS_SONG,
    FN_FAV, FN_FAV_STN,
    FN_CAPTIONS, FN_CAPSIZE, FN_CW, FN_SSTV, FN_SONG,
    FN_WCLOCK, FN_SLEEP, FN_MENU, FN_START,
    FN_GAIN_UP, FN_GAIN_DN, FN_RATE_DN, FN_RATE_UP, FN_PPM_DN, FN_PPM_UP, FN_BIAS, FN_COUNT
};
/* sections: 0 everywhere; 1..6 the radio screen (G_STICKS: RG35XX H only); 7 the radio screen with
 * the local dongle. CTL_SUBGROUP_FROM 2: sections 2.. clash-check against section 1 (all one screen). */
enum { G_ALL, G_TUNE, G_MODE, G_STICKS, G_FAV, G_DECODE, G_TOOLS, G_RTL, G_COUNT };
#define B1(x) CTL_BIT(BM_##x)
#define B2(x, y) (CTL_BIT(BM_##x) | CTL_BIT(BM_##y))
#define B3(x, y, z) (CTL_BIT(BM_##x) | CTL_BIT(BM_##y) | CTL_BIT(BM_##z))
static const ctl_fn ctl_fns[FN_COUNT] = {
    { "lock", "Lock / unlock buttons", B2(SELECT, MENU), G_ALL, CTL_COMBO },
    { "screen_off", "Screen off / on", B2(SELECT, B), G_ALL, CTL_COMBO },
    { "exit", "Exit the app", B2(SELECT, START), G_ALL, CTL_COMBO },

    { "tune_down", "Tune down (ATS: previous station)", B1(LEFT), G_TUNE, CTL_REPEAT },
    { "tune_up", "Tune up (ATS: next station)", B1(RIGHT), G_TUNE, CTL_REPEAT },
    { "step_up", "Bigger tuning step", B1(UP), G_TUNE, CTL_REPEAT },
    { "step_down", "Smaller tuning step", B1(DOWN), G_TUNE, CTL_REPEAT },
    { "band_down", "Band down", B1(L1), G_TUNE, 0 },
    { "band_up", "Band up", B1(R1), G_TUNE, 0 },
    { "band_list", "Band list (pick a band)", B2(B, RIGHT), G_TUNE, 0 },
    { "zoom_out", "Zoom out", B1(L2), G_TUNE, 0 },
    { "zoom_in", "Zoom in", B1(R2), G_TUNE, 0 },
    { "auto_scan", "Auto scan (ATS) on / off", B2(SELECT, A), G_TUNE, 0 },

    { "mode", "Mode (AM / FM / SSB ...)", B1(B), G_MODE, 0 },
    { "filter", "Filter width", B1(A), G_MODE, 0 },
    { "auto_mode", "Auto mode and step (AMS) on / off", B1(Y), G_MODE, 0 },
    { "squelch_down", "Squelch down", B2(SELECT, LEFT), G_MODE, CTL_REPEAT },
    { "squelch_up", "Squelch up", B2(SELECT, RIGHT), G_MODE, CTL_REPEAT },
    { "noise_up", "Noise filter up", B2(SELECT, UP), G_MODE, CTL_REPEAT },
    { "noise_down", "Noise filter down", B2(SELECT, DOWN), G_MODE, CTL_REPEAT },
    { "stereo", "FM stereo / mono", B2(START, X), G_MODE, 0 },
    { "mute", "Mute / unmute", B1(SELECT), G_MODE, 0 },

    /* JOYSTICKS (RG35XX H; the whole section is hidden on the Plus, which has no sticks). On the
     * page each stick's on/off row comes first, then its rows (controls.h ctl_build_rows). */
    { "tune_down_stick", "Tune down (left stick)", CTL_BIT(CTL_LS_LEFT), G_STICKS, CTL_REPEAT },
    { "tune_up_stick", "Tune up (left stick)", CTL_BIT(CTL_LS_RIGHT), G_STICKS, CTL_REPEAT },
    { "step_up_stick", "Bigger tuning step (left stick)", CTL_BIT(CTL_LS_UP), G_STICKS, CTL_REPEAT },
    { "step_down_stick", "Smaller tuning step (left stick)", CTL_BIT(CTL_LS_DOWN), G_STICKS, CTL_REPEAT },
    /* pressing a stick (L3 / R3): open / close the world clock and the song page (user, 2026-12-22) */
    { "world_clock_stick", "World clock (press the left stick)", CTL_BIT(BM_L3), G_STICKS, 0 },
    { "squelch_down_stick", "Squelch down (right stick)", CTL_BIT(CTL_RS_LEFT), G_STICKS, CTL_REPEAT },
    { "squelch_up_stick", "Squelch up (right stick)", CTL_BIT(CTL_RS_RIGHT), G_STICKS, CTL_REPEAT },
    { "noise_up_stick", "Noise filter up (right stick)", CTL_BIT(CTL_RS_UP), G_STICKS, CTL_REPEAT },
    { "noise_down_stick", "Noise filter down (right stick)", CTL_BIT(CTL_RS_DOWN), G_STICKS, CTL_REPEAT },
    { "songs_stick", "Song recognition (press the right stick)", CTL_BIT(BM_R3), G_STICKS, 0 },

    { "favourite", "Save receiver as favourite", B2(X, Y), G_FAV, 0 },
    /* Up and X + Y in any order (a step change Up makes on the way is undone; X + Up,
     * Bias-T on the dongle, waits until it is let go and is dropped if Y joins) */
    { "favourite_station", "Save station as favourite", B3(UP, X, Y), G_FAV, 0 },

    { "captions", "Captions on / off", B1(X), G_DECODE, 0 },
    { "caption_size", "Big / normal captions", B2(SELECT, X), G_DECODE, 0 },
    { "morse", "Morse decoder", B2(A, B), G_DECODE, 0 },
    { "sstv", "SSTV picture decoder", B2(Y, B), G_DECODE, 0 },
    { "songs", "Song recognition", B2(SELECT, R2), G_DECODE, 0 },

    { "world_clock", "World clock", B2(SELECT, L2), G_TOOLS, 0 },
    { "sleep", "Sleep timer", B2(SELECT, Y), G_TOOLS, 0 },
    { "menu", "Menu", B1(MENU), G_TOOLS, 0 },
    { "start", "Menu (or the decoder's settings)", B1(START), G_TOOLS, 0 },

    /* one step per press, no hold-repeat (it ran on like a slider) */
    { "rtl_gain_up", "Gain up (AUTO, 0 .. 49.6 dB)", B2(A, UP), G_RTL, 0 },
    { "rtl_gain_down", "Gain down", B2(A, DOWN), G_RTL, 0 },
    { "rtl_rate_down", "Sample rate down (0.25 .. 3.2 MHz)", B2(A, LEFT), G_RTL, 0 },
    { "rtl_rate_up", "Sample rate up", B2(A, RIGHT), G_RTL, 0 },
    { "rtl_ppm_down", "PPM correction -1", B2(X, LEFT), G_RTL, CTL_REPEAT },
    { "rtl_ppm_up", "PPM correction +1", B2(X, RIGHT), G_RTL, CTL_REPEAT },
    { "rtl_bias_tee", "Bias-T on / off (asks before ON)", B2(X, UP), G_RTL, 0 },
};
static void fav_stn_keys(char *out, size_t n) { snprintf(out, n, "%s", ctl_str(FN_FAV_STN)); }
static const char *const ctl_groups[G_COUNT] = { "EVERYWHERE", "RADIO: TUNING", "RADIO: MODE AND SOUND", "JOYSTICKS", "RADIO: FAVOURITES",
                                                 "RADIO: CAPTIONS AND DECODERS", "RADIO: CLOCK, TIMER AND MENUS",
                                                 "LOCAL DONGLE (RTL-SDR)" };

/* the radio screen's functions work on the radio screen (not in menus, lists, the song page) */
static int ctl_ctx(int g) { return ((g >= G_TUNE && g < G_RTL) || (g == G_RTL && is_rtl())) && cur_screen() == 0 && !song_open; }
static void ctl_toast(const char *m) { show_toast(m); }
static unsigned swallowed; /* presses that only woke the screen: their release does nothing */

static void locked_toast(void)
{
    char s[160];
    snprintf(s, sizeof s, "LOCKED - %s mutes, %s unlocks", ctl_str(FN_MUTE), ctl_str(FN_LOCK));
    show_toast(s);
}

/* the dongle's settings from the radio screen (A + d-pad, X + d-pad by default) */
static void show_prompt(const char *m);
static void help_keys(int f1, int f2, char *out, size_t n);
static Uint32 rate_pend_time, rate_sent_time; /* sample rate chosen, not yet sent to the dongle */

/* every frame: sends the chosen rate 0.7 s after the last press, at most once per 1.5 s */
static void rtl_rate_pending(void)
{
    if (!rate_pend_time) return;
    if (!is_rtl()) { rate_pend_time = 0; return; } /* (the next start uses st.rtl_rate anyway) */
    Uint32 now = SDL_GetTicks();
    if (now - rate_pend_time < 700) return;
    if (rate_sent_time && now - rate_sent_time < 1500) return;
    rate_pend_time = 0;
    rate_sent_time = now ? now : 1;
    fprintf(stderr, "[rtl] sample rate -> %d\n", st.rtl_rate);
    rtl_set_rate(R, st.rtl_rate); /* the stream restarts; the pages follow the new width */
    apply_tune(1);
}

static void rtl_control(int f, int repeat)
{
    static const int r820t[] = { 0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197, 207, 229, 254,
                                 280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496 };
    char m[96];
    if ((f == FN_GAIN_UP || f == FN_GAIN_DN) && repeat) return; /* (also if remapped with repeat) */
    if (f == FN_GAIN_UP || f == FN_GAIN_DN) {
        /* the steps: AUTO (by band), then the tuner's real gains. No tuner-AGC step
         *: it does worse than a fixed gain on these dongles. */
        int g[64], n = rtl_get_gains(R, g, 64);
        if (n <= 0) { n = (int)(sizeof r820t / sizeof r820t[0]); memcpy(g, r820t, sizeof r820t); }
        int list[66], nl = 0;
        list[nl++] = RTL_GAIN_BY_BAND;
        for (int i = 0; i < n; i++) list[nl++] = g[i];
        int cur = 0; /* the current one, or the nearest step at or below it */
        for (int i = 0; i < nl; i++) if (list[i] <= st.rtl_gain) cur = i;
        int nx = cur + (f == FN_GAIN_UP ? 1 : -1);
        if (nx < 0 || nx >= nl) {
            show_toast(nx < 0 ? "Gain: already AUTO (lowest step)" : "Gain: already at the maximum");
            return;
        }
        st.rtl_gain = list[nx];
        rtl_set_gain(R, st.rtl_gain);
        if (st.rtl_gain == RTL_GAIN_BY_BAND) snprintf(m, sizeof m, "Gain AUTO (49.6 dB below 28.8 MHz, 29.7 above)");
        else snprintf(m, sizeof m, "Gain %.1f dB", st.rtl_gain / 10.0);
        show_toast(m);
    } else if (f == FN_RATE_DN || f == FN_RATE_UP) {
        int cur = -1;
        for (int i = 0; i < RTL_NRATES; i++) if (rtl_rates[i] == st.rtl_rate) cur = i;
        if (cur < 0) cur = 5; /* 2.048 */
        int nx = cur + (f == FN_RATE_UP ? 1 : -1);
        if (nx < 0 || nx >= RTL_NRATES) {
            show_toast(nx < 0 ? "Sample rate: 0.250 MHz is the lowest" : "Sample rate: 3.200 MHz is the highest");
            return;
        }
        if (repeat) return;
        st.rtl_rate = rtl_rates[nx];
        /* the dongle is closed and reopened for a new rate: done once the presses stop
         * (rtl_rate_pending), never once per press - quick reopens froze the RG35XX Plus */
        rate_pend_time = SDL_GetTicks();
        if (!rate_pend_time) rate_pend_time = 1;
        if (st.rtl_rate > RTL_RATE_STABLE_MAX) /* experimental: the dongle may drop samples */
            snprintf(m, sizeof m, "Sample rate %.3f MHz - EXPERIMENTAL, may crackle / drop. 2.4 is the stable max", st.rtl_rate / 1e6);
        else snprintf(m, sizeof m, "Sample rate %.3f MHz (%.0f kHz on screen)", st.rtl_rate / 1e6, st.rtl_rate / 1e3);
        show_toast(m);
    } else if (f == FN_PPM_DN || f == FN_PPM_UP) {
        static Uint32 last;
        Uint32 now = SDL_GetTicks();
        if (repeat && now - last < 120) return;
        last = now;
        int p = st.rtl_ppm + (f == FN_PPM_UP ? 1 : -1);
        if (p < -100 || p > 100) { show_toast("PPM: the range is -100 .. +100"); return; }
        st.rtl_ppm = p;
        rtl_set_ppm(R, p);
        snprintf(m, sizeof m, "PPM correction %+d", p);
        show_toast(p ? m : "PPM correction 0");
    } else if (f == FN_BIAS) {
        static Uint32 asked;
        Uint32 now = SDL_GetTicks();
        if (rtl_bias) {
            rtl_bias = 0;
            rtl_set_bias_tee(R, 0);
            show_toast("Bias-T OFF");
        } else if (asked && now - asked < 4000) {
            asked = 0;
            rtl_bias = 1;
            rtl_set_bias_tee(R, 1);
            show_prompt("Bias-T ON - 4.5 V on the antenna socket");
        } else {
            asked = now;
            char k[64];
            help_keys(FN_BIAS, -1, k, sizeof k); /* "X+UP", or whatever it is mapped to */
            snprintf(m, sizeof m, "Bias-T powers the antenna (4.5 V). %s again to turn ON", k);
            show_prompt(m); /* a safety question: shows even with pop-ups off */
        }
        return;
    }
    save_settings();
}

/* for Up + X + Y (favourite station): what the buttons on the way changed - the dial (a custom
 * Left/Right binding), the step (Up), the PPM (X + Left/Right on the dongle) - undone on save */
static Uint32 stn_tune_t, stn_ppm_t, stn_step_t, bias_pending;
static long long stn_tune_freq;
static int stn_tune_mode, stn_tune_bwi, stn_ppm_before, stn_step_before;
static Uint32 fav_rx_pending; /* X + Y waits until let go: it may be the start of Up + X + Y */
static void ats_keep_here(void);

static void run_fn(int f, int repeat)
{
    if (st.locked && f != FN_LOCK && f != FN_SCREEN && f != FN_MUTE) {
        if (!repeat) locked_toast();
        return;
    }
    /* left-stick rows do the same as their D-pad originals */
    if (f == FN_LS_TUNE_DN) f = FN_TUNE_DN;
    else if (f == FN_LS_TUNE_UP) f = FN_TUNE_UP;
    else if (f == FN_LS_STEP_UP) f = FN_STEP_UP;
    else if (f == FN_LS_STEP_DN) f = FN_STEP_DN;
    else if (f == FN_LS_WCLOCK) f = FN_WCLOCK; /* stick presses (L3 / R3) */
    else if (f == FN_RS_SONG) f = FN_SONG;
    switch (f) {
    case FN_LOCK:
        st.locked = !st.locked;
        if (st.locked) { menu_close(); locked_toast(); }
        else show_toast("Buttons unlocked");
        break;
    case FN_SCREEN: screen_set(0); break; /* (the screen is always on here: any press wakes it) */
    case FN_EXIT:
        fprintf(stderr, "[quit] %s\n", ctl_str(FN_EXIT));
        quit = 1;
        break;
    case FN_MUTE:
        st.muted = !st.muted;
        vol_time = SDL_GetTicks(); /* unmuting: the overlay stays 1.5 s more with the speaker back */
        break;
    case FN_TUNE_DN:
    case FN_TUNE_UP: {
        int up = f == FN_TUNE_UP;
        /* X or Y already held: this Left / Right is part of a combo with X / Y, not a tune (H log) */
        if (ctl_held(BM_X) || ctl_held(BM_Y)) break;
        if (!repeat) { /* where the dial was: a save-station combo with Left / Right saves this */
            stn_tune_t = SDL_GetTicks();
            if (!stn_tune_t) stn_tune_t = 1;
            stn_tune_freq = st.freq;
            stn_tune_mode = st.mode;
            stn_tune_bwi = st.bwi;
        }
        if (ats_on) { /* ATS: previous / next station (hold repeats slowly) */
            static Uint32 last_seek;
            Uint32 now = SDL_GetTicks();
            if (repeat && now - last_seek < 400) break;
            last_seek = now;
            ats_seek(up ? 1 : -1, repeat);
            break;
        }
        user_tune_time = SDL_GetTicks(); /* auto-centre leaves the dial alone for a while */
        long long s = steps[st.step];
        long long fr = st.freq;
        if (up) fr = (fr / s + 1) * s;
        else fr = ((fr + s - 1) / s - 1) * s;
        long long from = st.freq;
        st.freq = fr;
        auto_on_tune(from);
        apply_tune(0);
        break;
    }
    case FN_STEP_UP:
    case FN_STEP_DN:
        /* X or Y already held: this Up / Down is part of Up + X + Y (save station), not a step */
        if (ctl_held(BM_X) || ctl_held(BM_Y)) break;
        if (!repeat) { stn_step_t = SDL_GetTicks(); stn_step_before = st.step; } /* (undone by Up + X + Y) */
        if (f == FN_STEP_UP && st.step < NSTEPS - 1) st.step++;
        if (f == FN_STEP_DN && st.step > 0) st.step--;
        break;
    case FN_BAND_DN:
    case FN_BAND_UP: {
        int up = f == FN_BAND_UP;
        if (is_owrx()) { owrx_band_step(up ? 1 : -1); break; }
        if (is_rtl()) { rtl_page_step(up ? 1 : -1); break; }
        /* the next band above / below where the dial is now (not a stored band
         * number, which can be stale after tuning or a receiver's memory), and
         * no wrap-around from LW to 10 m or back: that was a jump across 28 MHz */
        int nb = -1;
        int nbn = band_count();
        double wl = 0, wh = 0;
        int shared = spy_shared(&wl, &wh); /* shared SpyServer: only bands inside its window */
        if (up) {
            for (int i = 0; i < nbn; i++)
                if (band_at(i)->hz > st.freq + 500 && (!shared || (band_at(i)->hi >= wl && band_at(i)->lo <= wh))) { nb = i; break; }
        } else {
            for (int i = nbn - 1; i >= 0; i--)
                if (band_at(i)->hz < st.freq - 500 && (!shared || (band_at(i)->hi >= wl && band_at(i)->lo <= wh))) { nb = i; break; }
        }
        if (nb < 0 && shared) { spy_blocked(); break; }
        if (nb < 0) { show_toast(up ? "Highest band" : "Lowest band"); break; }
        kiwi_band_go(nb, 0);
        break;
    }
    case FN_BANDLIST: bandlist_toggle(); break;
    case FN_ZOOM_OUT: zoom_step(-1); break;
    case FN_ZOOM_IN: zoom_step(+1); break;
    case FN_MODE: {
        int from = st.mode;
        do st.mode = (st.mode + 1) % M_COUNT; while (!mode_ok(st.mode));
        st.bwi = 0;
        if (st.mode == M_CW) { /* USB -> CW: stay on the Morse station you hear (it went silent) */
            int tone = cw_land(from);
            char m[80];
            snprintf(m, sizeof m, tone ? "CW - on the tone at %.2f kHz, step 100 Hz" : "CW - step 100 Hz", st.freq / 1000.0);
            show_toast(m);
        }
        apply_tune(0);
        break;
    }
    case FN_FILTER:
        st.bwi = (st.bwi + 1) % modes[st.mode].nbw;
        apply_tune(0);
        break;
    case FN_AUTO: automode_toggle(); break;
    case FN_CAPTIONS: stt_toggle(); break;
    case FN_MENU: menu_reopen(); break;
    case FN_START:
        if (st.sstv) decoder_settings_open(PG_SSTV);
        else if (st.cwdec) decoder_settings_open(PG_CW);
        else menu_reopen();
        break;
    case FN_FAV: /* done in fav_rx_poll when X and Y are let go, unless Up joins in (Up + X + Y) */
        fav_rx_pending = SDL_GetTicks();
        if (!fav_rx_pending) fav_rx_pending = 1;
        break;
    case FN_CW: cwdec_toggle(); break;
    case FN_SSTV: sstv_toggle(); break;
    case FN_CAPSIZE: stt_size_toggle(); break;
    case FN_ATS: ats_toggle(); break;
    case FN_STEREO: stereo_toggle(); break;
    case FN_RS_SQL_DN: case FN_RS_SQL_UP: case FN_RS_NR_UP: case FN_RS_NR_DN: /* right stick = same */
    case FN_SQL_DN:
    case FN_SQL_UP:
    case FN_NR_UP:
    case FN_NR_DN: { /* holding repeats, slowly enough to read each level */
        static Uint32 last_lvl;
        Uint32 now = SDL_GetTicks();
        if (repeat && now - last_lvl < 300) break;
        last_lvl = now;
        if (f == FN_RS_SQL_DN) f = FN_SQL_DN;
        else if (f == FN_RS_SQL_UP) f = FN_SQL_UP;
        else if (f == FN_RS_NR_UP) f = FN_NR_UP;
        else if (f == FN_RS_NR_DN) f = FN_NR_DN;
        if (f == FN_SQL_DN || f == FN_SQL_UP) squelch_set(st.sql + (f == FN_SQL_UP ? 1 : -1));
        else noise_filter_set(st.nr + (f == FN_NR_UP ? 1 : -1));
        break;
    }
    case FN_WCLOCK: worldclock_toggle(); break;
    case FN_SONG: songpage_toggle(); break;
    case FN_SLEEP: sleep_timer_cycle(); break;
    case FN_GAIN_UP:
    case FN_GAIN_DN:
    case FN_RATE_DN:
    case FN_RATE_UP:
    case FN_PPM_DN:
    case FN_PPM_UP:
        if (!repeat) { stn_ppm_t = SDL_GetTicks(); stn_ppm_before = st.rtl_ppm; } /* (undone by Up + X + Y) */
        rtl_control(f, repeat);
        break;
    case FN_BIAS: /* done in bias_poll when let go: X + Up can be the start of Up + X + Y */
        if (!repeat) { bias_pending = SDL_GetTicks(); if (!bias_pending) bias_pending = 1; }
        break;
    case FN_FAV_STN: {
        Uint32 now = SDL_GetTicks();
        bias_pending = 0; /* (X + Up on the way here was not Bias-T) */
        if (stn_step_t && now - stn_step_t < 5000 && (ctl_held(BM_UP) || ctl_held(BM_DOWN)) && st.step != stn_step_before)
            st.step = stn_step_before; /* the step Up changed on the way */
        stn_step_t = 0;
        /* a Left / Right in a custom binding (and X on the dongle) already did their own thing on
         * the way: back to the frequency from before that press, and the PPM from before X + Left */
        if (stn_tune_t && now - stn_tune_t < 5000 && (ctl_held(BM_LEFT) || ctl_held(BM_RIGHT))) {
            if (st.freq != stn_tune_freq || st.mode != stn_tune_mode) {
                st.freq = stn_tune_freq;
                st.mode = stn_tune_mode;
                st.bwi = stn_tune_bwi;
                apply_tune(0);
            }
            stn_tune_t = 0;
        }
        if (stn_ppm_t && now - stn_ppm_t < 5000 && is_rtl() && st.rtl_ppm != stn_ppm_before) {
            st.rtl_ppm = stn_ppm_before;
            rtl_set_ppm(R, st.rtl_ppm);
            save_settings();
        }
        stn_ppm_t = 0;
        fav_rx_pending = 0; /* (X + Y on the way here was not "save receiver") */
        add_station();
        ats_keep_here(); /* ATS stays on the station just saved */
        break;
    }
    }
}

/* On the song page the radio functions are off, but their combos (e.g. the one that
 * closes the page) still work. */
static int song_combo(void)
{
    /* (also a stick press alone: R3 closes the page it opened, L3 swaps to the world clock) */
    if (!song_open || (ctl_popcnt(ctl.held) < 2 && !(ctl.held & (CTL_BIT(BM_L3) | CTL_BIT(BM_R3))))) return -1;
    for (int f = 0; f < FN_COUNT; f++)
        if (ctl_fns[f].group >= G_TUNE && ctl_fns[f].group < G_RTL && ctl.bind[f] == ctl.held) return f;
    return -1;
}

/* Favourites in the menu (long lists): Left = collapse the STATIONS / RECEIVERS section the cursor
 * is in (from any of its rows; the cursor jumps to its heading), Right = expand it (on the heading).
 * The FAVOURITES heading itself works the same. Returns 1 if the press was used. */
static int fav_fold(int expand)
{
    menu_item it[MENU_MAX];
    int n = build_menu(it);
    if (menu_sel < 0 || menu_sel >= n) return 0;
    int sec = fav_section(it, menu_sel), k = it[menu_sel].kind;
    if (k == MI_HDR_FAV) {
        if (st.menu_fav_shut == !expand) return 1; /* already so */
        st.menu_fav_shut = !expand;
    } else if (sec) {
        int h = menu_sel; /* the section's heading */
        while (h > 0 && it[h].kind != (sec == 1 ? MI_HDR_STN : MI_HDR_RX)) h--;
        int *open = sec == 1 ? &st.fav_stn_open : &st.fav_rx_open;
        if (expand && menu_sel != h) return 1; /* Right inside an open section: nothing */
        if (*open == expand) { menu_sel = h; return 1; }
        *open = expand;
        menu_sel = h;
    } else return 0;
    save_settings();
    return 1;
}

/* LOCAL / ONLINE in the main menu: Left / Right on the heading = collapse / expand; Left on a
 * receiver row that is already OFF collapses its section (cursor to the heading). A receiver
 * that is ON is first switched OFF by Left as before (power_set). Returns 1 if the press was used. */
static int main_fold(int expand)
{
    menu_item it[MENU_MAX];
    int n = build_menu(it);
    if (menu_sel < 0 || menu_sel >= n) return 0;
    int k = it[menu_sel].kind;
    if (k == MI_HDR_LOCAL || k == MI_HDR_ONLINE) {
        int *shut = k == MI_HDR_LOCAL ? &st.menu_local_shut : &st.menu_online_shut;
        if (*shut == !expand) return 1;
        *shut = !expand;
        save_settings();
        return 1;
    }
    int w = k == MI_LOCAL_RTL ? PW_RTL : k == MI_BROWSE_KIWI ? PW_KIWI : k == MI_BROWSE_OWRX ? PW_OWRX :
            k == MI_BROWSE_SPY ? PW_SPY : -1;
    if (w < 0 || expand || power_on(w)) return 0;
    int h = menu_sel;
    while (h > 0 && it[h].kind != MI_HDR_LOCAL && it[h].kind != MI_HDR_ONLINE) h--;
    if (it[h].kind == MI_HDR_LOCAL) st.menu_local_shut = 1;
    else if (it[h].kind == MI_HDR_ONLINE) st.menu_online_shut = 1;
    else return 0;
    menu_sel = h;
    save_settings();
    return 1;
}

static void do_action(int a, int repeat)
{
    int vol = a == A_VOLUP || a == A_VOLDN;
    /* a stick press with that stick OFF (Settings > Controls) or no sticks at all: nothing */
    if ((a == BM_L3 && (ctl.ls_off || ctl.no_sticks)) || (a == BM_R3 && (ctl.rs_off || ctl.no_sticks))) return;
    /* Screen off: any button turns it back on. That press does nothing else, and
     * neither does any other button until all are released - so the screen-off combo
     * pressed to wake the screen doesn't switch it straight off again. Locking is not
     * changed. Volume keys change the volume but leave the screen dark, locked or not.
     * L1 / R1 / L2 / R2 are ignored while it is off: no wake, no action (easy to
     * press by accident, e.g. in a pocket). */
    if (screen_off && (a == A_L1 || a == A_R1 || a == A_L2 || a == A_R2 || a >= A_RS_UP)) { /* + right stick */
        if (!repeat) { swallow(a); swallowed |= 1u << a; }
        return;
    }
    if (screen_off && !vol) {
        wake_hold = 1;
        screen_set(1);
    }
    if (wake_hold && !vol) {
        if (!repeat) { swallow(a); swallowed |= 1u << a; }
        return;
    }
    if (vol) { /* works on every screen, also while locked */
        int was = st.vol;
        st.vol = a == A_VOLUP ? (st.vol <= 95 ? st.vol + 5 : 100) : (st.vol >= 5 ? st.vol - 5 : 0);
        vol_time = SDL_GetTicks();
        if (st.vol == was) vol_limit_time = vol_time; /* already at 0 / 100: the end block flashes */
        nc_hp_volume_set(st.vol); /* one volume: Bluetooth headphones follow */
        return;
    }
    int f = ctl_press(a, repeat); /* Settings > Controls */
    if (f == CTL_EAT) return;
    if (f >= 0) { run_fn(f, repeat); return; }
    if (!repeat && (f = song_combo()) >= 0) { ctl.used |= ctl.held; run_fn(f, 0); return; }
    if (a >= A_COUNT) { /* sticks (directions, L3 / R3): only what Settings > Controls binds them to */
        if (!repeat && st.locked) locked_toast();
        return;
    }
    if (st.locked) {
        if (!repeat) locked_toast();
        return;
    }
    if (gallery_open) {
        gallery_action(a, repeat);
        return;
    }
    if (howto_open) { /* the SSH how-to panel: A, B, Start or Menu closes it (back to Debugging) */
        if (!repeat && (a == A_A || a == A_B || a == A_START || a == A_MENU)) howto_open = 0;
        return;
    }
    if (bl_open) {
        bandlist_action(a, repeat);
        return;
    }
    if (help_open) { /* Up/Down scroll, Menu / Start close, any other button goes back to the menu */
        if (a == A_UP || a == A_DOWN) { help_scroll += a == A_DOWN ? 1 : -1; return; }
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
        case A_UP:
        case A_DOWN: { /* (rows that only show something are skipped) */
            menu_item it[MENU_MAX];
            build_menu(it);
            for (int k = 0; k < n; k++) {
                menu_sel = (menu_sel + (a == A_UP ? n - 1 : 1)) % n;
                if (!menu_info_row(it[menu_sel].kind)) break;
            }
            break;
        }
        case A_A: if (!repeat) menu_choose(menu_sel); break;
        case A_X: /* Favourites: next sort order (the cursor stays on the same receiver) */
            if (!repeat && (menu_page == PG_FAVS || menu_page == PG_MAIN) && (st.nlist || stn_n)) {
                menu_item it[MENU_MAX];
                int n = build_menu(it), cur = menu_sel < n ? it[menu_sel].arg : -1, ck = menu_sel < n ? it[menu_sel].kind : -1;
                if (menu_page == PG_MAIN && (menu_sel >= n || !fav_area(it, menu_sel))) break; /* main menu: in FAVOURITES only */
                st.fav_sort = (st.fav_sort + 1) % FS_COUNT;
                if (st.fav_sort == FS_DIST && isnan(st.my_lat)) st.fav_sort = FS_TYPE; /* no location: skip */
                n = build_menu(it);
                for (int i = 0; i < n; i++) if (it[i].kind == ck && it[i].arg == cur) menu_sel = i;
                save_settings();
                char t[48];
                snprintf(t, sizeof t, "Sorted by %s", fav_sort_label[st.fav_sort]);
                show_toast(t);
            }
            break;
        case A_LEFT: /* Morse page: change the highlighted setting (hold repeats) */
        case A_RIGHT:
            if ((menu_page == PG_MAIN || menu_page == PG_FAVS) && !repeat && fav_fold(a == A_RIGHT)) {
                /* Favourites: Left collapses / Right expands (done in fav_fold) */
            } else if (menu_page == PG_MAIN && !repeat && main_fold(a == A_RIGHT)) {
                /* LOCAL / ONLINE: heading open/shut, Left on an OFF receiver shuts its section */
            } else if (menu_page == PG_MAIN) { /* LOCAL / ONLINE master power: Left OFF, Right ON */
                menu_item it[MENU_MAX];
                int n = build_menu(it);
                if (!repeat && menu_sel < n) {
                    int k = it[menu_sel].kind;
                    int w = k == MI_LOCAL_RTL ? PW_RTL : k == MI_BROWSE_KIWI ? PW_KIWI : k == MI_BROWSE_OWRX ? PW_OWRX :
                            k == MI_BROWSE_SPY ? PW_SPY : -1;
                    if (w >= 0) power_set(w, a == A_RIGHT);
                }
            } else if (menu_page == PG_CW || menu_page == PG_SSTV) {
                menu_item it[MENU_MAX];
                build_menu(it);
                int k = it[menu_sel].kind;
                if (menu_page == PG_SSTV) { if (!repeat || k == MI_SS_MODE) sstv_item(k, a == A_RIGHT ? 1 : -1); }
                else if (!repeat || k == MI_CW_WPM) cw_item(k, a == A_RIGHT ? 1 : -1);
            } else if (menu_page == PG_SQL) { /* (hold repeats) */
                menu_item it[MENU_MAX];
                int n = build_menu(it);
                if (menu_sel < n && (it[menu_sel].kind == MI_SQL_LO || it[menu_sel].kind == MI_SQL_HI))
                    settings_item(it[menu_sel].kind, 0, a == A_RIGHT ? 1 : -1);
            } else if ((menu_page == PG_SETTINGS || menu_page == PG_WIFI || menu_page == PG_BT ||
                        menu_page == PG_AIRPODS || menu_page == PG_STT || menu_page == PG_DEBUG) && !repeat) {
                menu_item it[MENU_MAX];
                int n = build_menu(it);
                if (menu_sel < n) {
                    int k = it[menu_sel].kind;
                    /* only the on/off style items; Left/Right never connect or open pages */
                    if (k == MI_CLOCK || k == MI_TIMESYNC || k == MI_TOASTS || k == MI_VOLOSD || k == MI_SCRTIMER || k == MI_AUTORC || k == MI_RC_TRIES ||
                        k == MI_SSH || k == MI_MONITOR || k == MI_MON_MUTE || k == MI_BUTTONS || k == MI_WIFI_POWER || k == MI_BT_POWER || k == MI_BT_SOUND ||
                        k == MI_AP_MODE || k == MI_AP_CA || k == MI_STT_ON || k == MI_STT_SIZE)
                        settings_item(k, it[menu_sel].arg, a == A_RIGHT ? 1 : -1);
                }
            }
            break;
        case A_B: if (!repeat) menu_back(); break;
        case A_START: case A_MENU: if (!repeat) menu_close(); break;
        case A_L2: /* L2 alone (remove one) acts on release, in set_pressed */
        case A_R2:
            if (!repeat && (menu_page == PG_FAVS || menu_page == PG_MAIN) && pressed[A_L2] && pressed[A_R2]) {
                fav_combo = 1;
                menu_item it[MENU_MAX]; /* clears the section the cursor is in */
                int n = build_menu(it), sec = menu_sel < n ? fav_section(it, menu_sel) : 0;
                if (sec == 1) clear_stations_request();
                else if (sec == 2) clear_favourites_request();
                else if (menu_sel < n && it[menu_sel].kind == MI_HDR_FAV) show_toast("Open STATIONS or RECEIVERS, then L2 + R2 there");
            }
            break;
        }
        return;
    }
    if (song_open) songpage_action(a, repeat);
    /* radio screen: every button is a function in Settings > Controls (run above) */
}

static void set_pressed(int a, int down)
{
    if (!down != !pressed[a]) last_input = SDL_GetTicks(); /* a real press / release: screen off timer starts again */
    if (down && !pressed[a]) {
        pressed[a] = 1;
        press_time[a] = repeat_time[a] = SDL_GetTicks();
        if (a == A_SELECT) sel_screen = cur_screen();
        do_action(a, 0);
    } else if (!down && pressed[a]) {
        pressed[a] = 0;
        if (wake_hold) { /* wake gesture over once every button is up */
            int any = 0;
            for (int i = 0; i < A_ALL; i++) any |= pressed[i];
            if (!any) wake_hold = 0;
        }
        int f = ctl_release(a);
        if (swallowed & (1u << a)) { swallowed &= ~(1u << a); return; }
        if (a == A_SELECT) sel_combo = 0;
        if (f >= 0) { /* a button that waited for its release (it is also part of a combo) */
            if (!quit && !screen_off && !wake_hold) run_fn(f, 0);
            return;
        }
        if (f == CTL_EAT || st.locked || screen_off || quit) {
            if (a == A_L2 || a == A_R2) { if (!pressed[A_L2] && !pressed[A_R2]) fav_combo = 0; }
            return;
        }
        if (a == A_SELECT) { /* lists: Select picks */
            if (sel_screen == 1 && cur_screen() == 1) browse_select();
            return;
        }
        if (a == A_L2 || a == A_R2) { /* Favourites: L2 alone removes the highlighted one */
            if (fav_combo) {
                if (!pressed[A_L2] && !pressed[A_R2]) fav_combo = 0;
            } else if (a == A_L2 && menu_open && (menu_page == PG_FAVS || menu_page == PG_MAIN || menu_page == PG_BT || menu_page == PG_STT_LANG)) {
                menu_item it[MENU_MAX];
                int n = build_menu(it);
                if (menu_sel < n && it[menu_sel].kind == MI_FAV) remove_favourite(it[menu_sel].arg);
                else if (menu_sel < n && it[menu_sel].kind == MI_STN) remove_station(it[menu_sel].arg);
                else if (menu_sel < n && it[menu_sel].kind == MI_BT_DEV) bt_forget(it[menu_sel].arg);
                else if (menu_sel < n && it[menu_sel].kind == MI_STT_LANG) stt_delete_item(it[menu_sel].arg);
            }
            return;
        }
        if (song_open && !menu_open && !browse_open_flag && !help_open && !gallery_open)
            songpage_release(a); /* song page: X recognises, A details, B closes */
    }
}

static void fav_rx_poll(void)
{
    if (!fav_rx_pending) return;
    if (ctl.held & ctl.bind[FN_FAV_STN] & ~ctl.bind[FN_FAV]) { fav_rx_pending = 0; return; } /* becoming Up + X + Y */
    Uint32 age = SDL_GetTicks() - fav_rx_pending;
    /* X + Y alone saves the receiver when X and Y are let go (or held 3 s), so the D-pad can
     * still join late: the Plus log showed it coming well after 0.4 s */
    if ((ctl_held(BM_X) || ctl_held(BM_Y)) && age < 3000) return;
    if (age < 150) return;
    fav_rx_pending = 0;
    add_favourite_server(&st.server);
}

/* Bias-T (X + Up on the dongle) acts when its buttons are let go, and not at all if the
 * rest of the save-station combo (Y) joins in: Up + X + Y must never switch Bias-T off */
static void bias_poll(void)
{
    if (!bias_pending) return;
    unsigned rest = ctl.bind[FN_FAV_STN] & ~ctl.bind[FN_BIAS];
    if (rest && (ctl.held & rest)) { bias_pending = 0; return; }
    if ((ctl.held & ctl.bind[FN_BIAS]) && SDL_GetTicks() - bias_pending < 3000) return;
    bias_pending = 0;
    if (!quit && !screen_off && is_rtl()) rtl_control(FN_BIAS, 0);
}

/* Right stick (RG35XX H, 4 axes; the Plus has only 3 and never gets here): its four
 * directions are buttons of their own (A_RS_*), bound in Settings > Controls (default:
 * Up/Down = noise filter, Left/Right = squelch). Axis 2 = left/right, axis 3 = up/down. */
static int rstick_d, rstick_ok; /* bits 1 up, 2 down, 4 left, 8 right */

static void rstick_axis(int axis, int v)
{
    int d = rstick_d;
    if (ctl.rs_off) v = 0; /* Right stick OFF (Settings > Controls) */
    if (axis == 2) d = (d & ~12) | (v < -16000 ? 4 : 0) | (v > 16000 ? 8 : 0);
    else d = (d & ~3) | (v < -16000 ? 1 : 0) | (v > 16000 ? 2 : 0);
    if (d & ~rstick_d) fprintf(stderr, "joy right stick axis %d = %d\n", axis, v);
    rstick_d = d;
    set_pressed(A_RS_UP, (d & 1) != 0);
    set_pressed(A_RS_DOWN, (d & 2) != 0);
    set_pressed(A_RS_LEFT, (d & 4) != 0);
    set_pressed(A_RS_RIGHT, (d & 8) != 0);
}

static void process_repeat(void)
{
    ctl_poll(); /* RIGHT + Y + B + A held 2 s = reset all controls */
    { /* Settings > Screen off timer: no button for that long -> screen off (waking is unchanged) */
        Uint32 t = SDL_GetTicks();
        static int was_off;
        if (was_off && !screen_off) last_input = t; /* just woken (any way, e.g. the power key): count from now */
        was_off = screen_off;
        for (int a = 0; a < A_ALL; a++) if (pressed[a]) last_input = t; /* a held button counts */
        if (st.scr_timer && !screen_off && t - last_input >= (Uint32)scr_timer_s[st.scr_timer] * 1000u) {
            fprintf(stderr, "[screen] off after %d s without a button press (Settings > Screen off timer)\n",
                    scr_timer_s[st.scr_timer]);
            screen_set(0);
        }
    }
    fav_rx_poll();
    bias_poll();
    sql_change_poll(0);
    Uint32 now = SDL_GetTicks();
    for (int a = 0; a < A_ALL; a++) {
        if (!pressed[a]) continue;
        if (!(a <= A_DOWN || a == A_VOLUP || a == A_VOLDN || (a >= A_LS_UP && a <= A_LS_RIGHT))) {
            /* other buttons repeat only for a function that repeats (Settings > Controls) */
            int f = ctl_popcnt(ctl.held) >= 2 ? ctl_find(ctl.held) : ctl_find(CTL_BIT(a));
            if (f < 0 || !(ctl_fns[f].flags & CTL_REPEAT)) continue;
        }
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
        if (e->key.keysym.sym == SDLK_POWER || e->key.keysym.scancode == SDL_SCANCODE_POWER) {
            /* power button: screen off at once / back on; the radio keeps playing */
            if (down) screen_set(screen_off);
            break;
        }
        switch (e->key.keysym.sym) {
        case SDLK_LEFT: a = A_LEFT; break;
        case SDLK_RIGHT: a = A_RIGHT; break;
        case SDLK_UP: a = A_UP; break;
        case SDLK_DOWN: a = A_DOWN; break;
        /* PC keyboard: letters match the button names */
        case SDLK_a: a = A_A; break;
        case SDLK_b: a = A_B; break;
        case SDLK_x: a = A_X; break;
        case SDLK_y: a = A_Y; break;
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
        int a = bm_action(e->jbutton.button); /* shared layout: Roms/APPS/buttons.cfg (btnmap.h) */
        if (a >= 0 && a < A_COUNT) set_pressed(a, down);
        /* pressing a stick (RG35XX H): bindable in Settings > Controls > JOYSTICKS; that stick
         * OFF there = its press does nothing too */
        else if ((a == BM_L3 && !ctl.ls_off) || (a == BM_R3 && !ctl.rs_off)) set_pressed(a, down);
        break;
    }
    /* D-pad: the hat and the axes each keep their own state and a direction is held while
     * either says so. The RG35XX Plus reports both, and an axis event at rest used to let go
     * of a hat direction still held: the save-station combo never saw the D-pad. */
    case SDL_JOYHATMOTION:
    case SDL_JOYAXISMOTION: {
        static int hat_d, axis_d, ls_d, ls_own; /* bits 1 up, 2 down, 4 left, 8 right; ls_own = sent as L-STICK */
        if (e->type == SDL_JOYHATMOTION) {
            int v = e->jhat.value, d = 0;
            if (v & SDL_HAT_UP) d |= 1;
            if (v & SDL_HAT_DOWN) d |= 2;
            if (v & SDL_HAT_LEFT) d |= 4;
            if (v & SDL_HAT_RIGHT) d |= 8;
            if (d && d != hat_d) fprintf(stderr, "joy hat %d\n", v); /* log only */
            hat_d = d;
        } else {
            int v = e->jaxis.value, d = ls_d;
            if (rstick_ok && ctl.ls_off && e->jaxis.axis < 2) v = 0; /* H: Left stick OFF (Settings > Controls) */
            if (e->jaxis.axis == 0) d = (d & ~12) | (v < -16000 ? 4 : 0) | (v > 16000 ? 8 : 0);
            else if (e->jaxis.axis == 1) d = (d & ~3) | (v < -16000 ? 1 : 0) | (v > 16000 ? 2 : 0);
            else {
                if (rstick_ok && (e->jaxis.axis == 2 || e->jaxis.axis == 3)) rstick_axis(e->jaxis.axis, v);
                break;
            }
            if (d != ls_d && (d & ~ls_d)) fprintf(stderr, "joy axis %d = %d\n", e->jaxis.axis, v);
            /* RG35XX H left stick: on the radio screen (and in Settings > Controls, to bind it) each
             * direction is its own L-STICK button; elsewhere (menus, lists, song page) it is the D-pad.
             * A direction is let go as the same kind it was pressed as. */
            static const int lsa[4] = { A_LS_UP, A_LS_DOWN, A_LS_LEFT, A_LS_RIGHT };
            for (int k = 0; k < 4; k++) {
                int bit = 1 << k, now = (d & bit) != 0, was = (ls_d & bit) != 0;
                if (now && !was) {
                    if (rstick_ok && (ctl.open || (cur_screen() == 0 && !song_open))) ls_own |= bit;
                    else ls_own &= ~bit;
                }
                if (ls_own & bit) {
                    set_pressed(lsa[k], now);
                    if (!now) ls_own &= ~bit;
                }
            }
            ls_d = d;
            axis_d = d & ~ls_own;
        }
        int d = hat_d | axis_d;
        set_pressed(A_UP, (d & 1) != 0);
        set_pressed(A_DOWN, (d & 2) != 0);
        set_pressed(A_LEFT, (d & 4) != 0);
        set_pressed(A_RIGHT, (d & 8) != 0);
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

/* left = first x the battery may use (BW/STEP frame edge + gap): when "100%" plus the
 * full 28 px icon would not fit, the icon gets shorter (min 18 px), then the
 * icon-text gap shrinks (6 -> 4), so it never touches the frame */
static void draw_battery(int right, int y, int left)
{
    if (bat_pct < 0) return;
    char t[16];
    snprintf(t, sizeof t, "%d%%", bat_pct);
    int tw = text_w(t, 2);
    int bw = 28, bh = 14, gap = 6;
    int room = right - tw - 3 - left; /* for icon + gap */
    if (bw + gap > room) bw = room - gap;
    if (bw < 18) { bw = 18; gap = room - bw; if (gap < 4) gap = 4; }
    int bx = right - bw - 3 - gap - tw;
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
/* right = where the reading ends; left = first free x (after the BW/STEP frame): the
 * reading picks the first format that fits between them (overlapped the frame on
 * the H with STEP 100K) */
static void draw_bt_battery(int right, int y, int left)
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
    ap_state a;
    ap_get(&a);
    if (getenv("SDR_FAKE_AIRPODS")) { /* dev aid: "L,R" battery %, for PC screenshots */
        snprintf(ns.audio_mac, sizeof ns.audio_mac, "00:11:22:33:44:55");
        ns.audio_airpods = 1;
        a.linked = 1;
        snprintf(a.mac, sizeof a.mac, "%s", ns.audio_mac);
        a.left = a.right = -1;
        sscanf(getenv("SDR_FAKE_AIRPODS"), "%d,%d", &a.left, &a.right);
    }
    if (!BT_ENABLED || !ns.audio_mac[0]) return;
    /* candidates, best first: { text, scale } */
    char cand[4][24];
    int csc[4], nc = 0;
    int low = -1;
    if (ns.audio_airpods && a.linked && !strcasecmp(a.mac, ns.audio_mac) && (a.left >= 0 || a.right >= 0)) {
        low = a.left >= 0 && (a.right < 0 || a.left < a.right) ? a.left : a.right;
        if (a.left >= 0 && a.right >= 0 && a.left != a.right) {
            snprintf(cand[nc], 24, "L%d R%d", a.left, a.right); csc[nc++] = 1;
            snprintf(cand[nc], 24, "%d|%d", a.left, a.right); csc[nc++] = 1; /* L|R as the earbud icon (| not /) */
            snprintf(cand[nc], 24, "%d%%", low); csc[nc++] = 1;               /* the lower one only */
        } else {
            snprintf(cand[nc], 24, "%d%%", low); csc[nc++] = 2;
            snprintf(cand[nc], 24, "%d%%", low); csc[nc++] = 1;
        }
    } else {
        if (!last_req || now - last_req > 60000) { /* ask BlueZ again now and then */
            last_req = now;
            nc_request(NC_BT_BATTERY, ns.audio_mac);
        }
        if (ns.audio_battery >= 0) {
            low = ns.audio_battery;
            snprintf(cand[nc], 24, "%d%%", low); csc[nc++] = 2;
            snprintf(cand[nc], 24, "%d%%", low); csc[nc++] = 1;
        }
    }
    if (!nc) return;
    const int ICON = 16; /* icon + gap */
    int k = nc - 1;
    for (int i = 0; i < nc; i++)
        if (right - text_w(cand[i], csc[i]) - ICON >= left) { k = i; break; }
    const char *t = cand[k];
    int sc = csc[k];
    int show_icon = right - text_w(t, sc) - ICON >= left; /* last resort: the number alone */
    uint32_t c = low >= 0 && low <= 20 ? C_BAD : C_TEXT, ic = C_ACCENT;
    int tw = text_w(t, sc), x = right - tw;
    const char *bar = strchr(t, '|');
    if (bar) { /* "80|75": the bar dim, so it can't be read as a 1 */
        char l[12];
        snprintf(l, sizeof l, "%.*s", (int)(bar - t), t);
        int ty = sc == 1 ? y + 4 : y, lx = x + text_w(l, sc) + sc;
        text(x, ty, sc, c, l);
        text(lx, ty, sc, C_DIM, "|");
        text(lx + 6 * sc, ty, sc, c, bar + 1);
    } else text(x, sc == 1 ? y + 4 : y, sc, c, t);
    if (!show_icon) return;
    x -= ICON;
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

/* antenna symbol (ANT_W x ANT_H): a lattice radio tower with a dot on top and two
 * radio waves either side, drawn anti-aliased from shapes (4x4 samples a pixel).
 * Waves light up with the signal: the inner one above about S3, the outer one
 * above about S9. Tower in the accent colour while receiving, dim while not.
 * (User 2026-12-07: preferred over the plain schematic symbol.) */
#define ANT_W 23
#define ANT_H 18
static float seg_dist(float px, float py, float ax, float ay, float bx, float by)
{
    float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
    float t = (vx * wx + vy * wy) / (vx * vx + vy * vy);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    float dx = wx - t * vx, dy = wy - t * vy;
    return sqrtf(dx * dx + dy * dy);
}

static void draw_antenna(int x, int y, int connected, float dbm)
{
    const float cx = 11.5f, cy = 4.5f; /* top of the tower: centre of the dot and the waves */
    const uint32_t on = connected ? C_ACCENT : C_DIM, off = 0xFF2E3B4Cu;
    uint32_t wave[2] = { connected && dbm > -109 ? on : off, connected && dbm > -73 ? on : off };
    for (int r = 0; r < ANT_H; r++)
        for (int k = 0; k < ANT_W; k++) {
            int hit[3] = { 0, 0, 0 }; /* tower, inner wave, outer wave */
            for (int s = 0; s < 16; s++) {
                float px = k + (s % 4 + 0.5f) / 4, py = r + (s / 4 + 0.5f) / 4;
                float dx = px - cx, dy = py - cy, d = sqrtf(dx * dx + dy * dy);
                if (d < 2.0f) { hit[0]++; continue; } /* the dot */
                /* waves: arcs left and right of the dot, +-45 degrees */
                if (fabsf(dy) < fabsf(dx) * 0.9f) {
                    if (fabsf(d - 5.3f) < 0.8f) { hit[1]++; continue; }
                    if (fabsf(d - 9.0f) < 0.8f) { hit[2]++; continue; }
                }
                /* tower: two legs, a cross brace and a cross bar */
                const float top = 6.5f, bot = ANT_H - 0.5f, lx = cx - 4.8f, rx = cx + 4.8f;
                float t1 = 0.45f, t2 = 0.78f; /* brace heights along the legs */
                float y1 = top + (bot - top) * t1, y2 = top + (bot - top) * t2;
                float l1 = cx + (lx - cx) * t1, r1 = cx + (rx - cx) * t1, l2 = cx + (lx - cx) * t2, r2 = cx + (rx - cx) * t2;
                if (seg_dist(px, py, cx, top, lx, bot) < 0.75f || seg_dist(px, py, cx, top, rx, bot) < 0.75f ||
                    seg_dist(px, py, l1, y1, r1, y1) < 0.55f ||
                    seg_dist(px, py, l1, y1, r2, y2) < 0.55f || seg_dist(px, py, r1, y1, l2, y2) < 0.55f ||
                    seg_dist(px, py, cx, cy + 1.5f, cx, top) < 0.75f)
                    hit[0]++;
            }
            int best = hit[0] >= hit[1] && hit[0] >= hit[2] ? 0 : hit[1] >= hit[2] ? 1 : 2;
            int cov = hit[0] + hit[1] + hit[2];
            if (!cov) continue;
            uint32_t c = best == 0 ? on : wave[best - 1];
            fill(x + k, y + r, 1, 1, mix_colour(C_PANEL, c, cov * 255 / 16));
        }
}

static void draw_header(void)
{
    fill(0, 0, W, HDR_H, C_PANEL);

    char f[32];
    fmt_freq(st.freq, f, sizeof f);
    if (freq_wait) snprintf(f, sizeof f, "---.---.---"); /* receiver not answered yet: its frequency is unknown */
    const char *unit = !freq_wait && freq_in_khz(st.freq) ? FONT_k "H" FONT_z : "MH" FONT_z;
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
    for (int i = len - 1; i >= 0 && !freq_wait; i--) {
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
    /* row under the mode (x 373..436): AMS (Auto Mode & Step) then the ATS badge; both always
     * shown, grey outline = off (AMS used to vanish when off). STR (audio) sits on the right, next to the Bluetooth battery
     * (AUTO and ATS were fighting for space with STR here). */
    int show_str = (st.mode == M_WFM && (is_owrx() || is_iq()) && stereo_seen) || getenv("SDR_FAKE_STR"); /* (dev aid) */
    int rx = 373;
    { /* on: filled green box, flashes for 2 s when Auto acts; off: grey outline, like ATS off */
        Uint32 since = SDL_GetTicks() - ams_flash_t;
        /* same rhythm as the ATS badge: 500 ms filled / 500 ms outline on the shared clock */
        int outline = !st.automode || (ams_flash_t && since < AMS_FLASH_MS && !((SDL_GetTicks() / 500) % 2));
        uint32_t c = st.automode ? C_GOOD : C_DIM;
        if (outline) {
            fill(rx, 28, 23, 1, c);
            fill(rx, 38, 23, 1, c);
            fill(rx, 28, 1, 11, c);
            fill(rx + 22, 28, 1, 11, c);
            text(rx + 3, 30, 1, c, "AMS");
        } else {
            fill(rx, 28, 23, 11, C_GOOD);
            text(rx + 3, 30, 1, C_PANEL, "AMS");
        }
        rx += 27;
    }
    ats_draw_badge(rx, 28);
    if (show_str) {
        /* STR: this station broadcasts stereo. Filled green = playing stereo,
         * outlined = stereo station played as mono (Start + X switches). */
        int bw = 23, bh = 11, bx = W - 3 - bw, by = 29; /* (a little further right) */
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
    int frame_right = 551; /* (set below: right edge of the BW/STEP frame) */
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
        frame_right = fx0 + fw;
        uint32_t fc = 0xFF46557Eu;
        fill(fx0, fy0, fw, 1, fc);
        fill(fx0, fy0 + fh - 1, fw, 1, fc);
        fill(fx0, fy0, 1, fh, fc);
        fill(fx0 + fw - 1, fy0, 1, fh, fc);
    }
    text(440, 10, 2, C_GOOD, buf);
    /* orange while ATS is on: Left/Right jump between stations, the step is not used */
    text(440, 28, 2, ats_on ? C_WARN : C_GOOD, sbuf);
    draw_battery(W - 6, 6, frame_right + 6);
    draw_bt_battery(show_str ? W - 3 - 23 - 4 : W - 3, 28, frame_right + 4); /* (STR to its right when shown) */

    /* S-meter: segmented LED bar. 45 segments: S0..S9 = 27 (3 per S-unit, 2 dB
     * each), S9..S9+60 = 18 (3 per 10 dB). Lit segments shade cyan -> green ->
     * yellow up to S9, then yellow -> orange -> red; unlit ones stay faintly
     * visible. Falls back smoothly; a white peak-hold segment stays 1.5 s. */
    char cst[8];
    int on_air = r_status(cst, sizeof cst) == KIWI_CONNECTED;
    /* not connected (e.g. at start, nothing picked yet): an empty meter, not the
     * receiver's stale or default 0 dBm (that showed as S9+73) */
    float dbm = on_air ? r_smeter() : -150.0f;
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
    if (on_air) snprintf(dbuf, sizeof dbuf, "%.0f" FONT_d "B" FONT_m, dbm);
    else snprintf(dbuf, sizeof dbuf, "---" FONT_d "B" FONT_m);
    { /* 1.75x, smoothed, on the bar's middle line, centred between the meter and
       * the BW / STEP frame: the S level ends just left of the centre point and
       * dBm starts just right of it, so the pair stays centred and the point
       * never moves while the numbers change. */
        /* dBm is centred under the mode name; the S level is centred in
         * the space between the meter and the widest dBm reading */
        const int NUM = 7, DEN = 4, th = (7 * NUM + DEN - 1) / DEN;
        int mcx = 372 + text_w(modes[st.mode].name, 3) / 2; /* mode name's middle */
        int wmax_d = text_aa_w("-127" FONT_d "B" FONT_m, NUM, DEN);
        int dslot = mcx - wmax_d / 2; /* left end of the widest dBm reading */
        int ty = by + mh / 2 - th / 2;
        int ws = text_aa_w(buf, NUM, DEN);
        /* S level | antenna | dBm as one group: the antenna sits at a fixed spot
         * just left of the dBm slot and the S level ends just left of the antenna, so
         * there is no wide gap and nothing jumps while the numbers change */
        /* the antenna is the fixed anchor; S level right-aligned to its left and dBm
         * left-aligned to its right with the same gap, so the trio looks centred on
         * the icon. Its spot leaves room for the widest dBm ("-127dBm") before the
         * SQL column, so nothing ever moves while the readings change. */
        const int AW = ANT_W, GAP = 6;
        const int right_lim = 440 - 6; /* SQL / NR column */
        (void)dslot; (void)mcx;
        int ax = right_lim - wmax_d - GAP - AW;
        int left_lim = mx - 2 + mw + 4 + 3; /* just right of the meter frame */
        if (ax - GAP - ws < left_lim) ax = left_lim + ws + GAP; /* S9+60 on a narrow screen layout */
        char sm[8];
        (void)sm;
        draw_antenna(ax, ty + th / 2 - ANT_H / 2, on_air, dbm);
        text_aa(ax - GAP - ws, ty, NUM, DEN, C_TEXT, C_PANEL, buf);
        text_aa(ax + AW + GAP, ty, NUM, DEN, C_TEXT, C_PANEL, dbuf);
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
    /* row order: SQL (column of BW / STEP), NR, STT (right edge);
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
        if (x - tw / 2 > 0 && x + tw / 2 < W) text(x - tw / 2, SCALE_Y + 4, 1, C_TEXT, lb); /* white: easy to read, and stands apart from the
                                                                    * yellow / orange station markers in the same strip */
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
    tint(x0, SPEC_Y, x1 - x0 + 1, SPEC_H, C_ACCENT, 50); /* (both end pixels, so the needle is in the middle) */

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
    /* the needle's head: a triangle that fits into the funnel of an ATS marker */
    fill(mx - 4, SPEC_Y - 3, 9, 3, C_MARK);
    for (int r = 0; r < 4; r++) fill(mx - (4 - r), SPEC_Y + r, 2 * (4 - r) + 1, 1, C_MARK);
}

static void draw_waterfall(void)
{
    for (int y = 0; y < WF_H; y++)
        memcpy(fb + (WF_Y + y) * W, wf_pix[(wf_top + y) % WF_HMAX], W * 4);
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

/* one line in the Unicode font at 1x (keeps lower case: commands must be typed as shown);
 * without stt/unifont.bin the small font is used (capitals only) */
static void uf_line(int x, int y, uint32_t col, const char *s)
{
    if (!uf_load()) { text(x, y + 4, 1, col, s); return; }
    while (*s) {
        uint32_t cp = utf8_next(&s);
        uf_draw(x, y, 2, col, cp);
        x += uf_w(cp);
    }
}

/* Settings > Debugging > How to connect from a PC */
static void draw_howto(void)
{
    char ip[48], l_ssh[96], l_mon[128], l_keys[64];
    remote_ip(ip, sizeof ip);
    const char *ipt = ip[0] ? ip : "<device IP>";
    if (howto_port == 22) snprintf(l_ssh, sizeof l_ssh, "     ssh root@%s", ipt);
    else snprintf(l_ssh, sizeof l_ssh, "     ssh -p %d root@%s", howto_port, ipt);
    snprintf(l_mon, sizeof l_mon, "Live monitor: in a browser open  http://%s:%d/?pin=%s", ipt, REMOTE_WEB_PORT, st.remote_pin);
    snprintf(l_keys, sizeof l_keys, "Keys in authorized_keys now: %d%s", howto_keys, howto_keys ? "" : "  (nobody can log in yet)");
    struct { const char *s; uint32_t c; } L[] = {
        { "1. On the PC, make a key once (Windows / macOS / Linux terminal):", C_TEXT },
        { "     ssh-keygen -t ed25519", C_FREQ },
        { "   Press Enter at each question. It makes id_ed25519 (keep it private)", C_DIM },
        { "   and id_ed25519.pub in the .ssh folder of your user folder.", C_DIM },
        { "2. Open id_ed25519.pub in a text editor, copy its one line into", C_TEXT },
        { "     RG35xxSDR/ssh/authorized_keys", C_FREQ },
        { "   on this device (FTP, or the SD card in a PC). One line per PC.", C_DIM },
        { "3. Turn \"SSH server\" ON on the Debugging page.", C_TEXT },
        { "4. On the PC, connect with:", C_TEXT },
        { l_ssh, C_FREQ },
        { "   Files: WinSCP / FileZilla (SFTP) or scp, with the same key.", C_DIM },
        { "No passwords: a PC whose key is not in the file is refused.", C_WARN },
        { l_keys, howto_keys ? C_GOOD : C_WARN },
        { l_mon, C_DIM },
        { "   Its SOUND button plays the radio on the PC (about 0.3 s behind).", C_DIM },
    };
    int n = (int)(sizeof L / sizeof L[0]);
    int x = 16, y = 40, w = W - 32, h = 52 + n * 18 + 26;
    fill(x, y, w, h, C_PANEL);
    fill(x, y, w, 2, C_ACCENT);
    text(x + 14, y + 12, 2, C_ACCENT, "HOW TO CONNECT FROM A PC (SSH)");
    for (int i = 0; i < n; i++) uf_line(x + 12, y + 40 + i * 18, L[i].c, L[i].s);
    text(x + 14, y + h - 16, 1, C_DIM, "A / B CLOSE");
}

static int uf_word_w(const char *s, int len)
{
    int w = 0;
    const char *e = s + len;
    while (s < e) w += uf_w(utf8_next(&s));
    return w;
}

/* Arabic letters change shape with their neighbours: first of its presentation forms
 * (alone, end, start, middle) and how many it has (2 = never joins the next letter) */
static const struct { uint16_t c, f; uint8_t n; } ar_forms[] = {
    { 0x621, 0xFE80, 1 }, { 0x622, 0xFE81, 2 }, { 0x623, 0xFE83, 2 }, { 0x624, 0xFE85, 2 }, { 0x625, 0xFE87, 2 },
    { 0x626, 0xFE89, 4 }, { 0x627, 0xFE8D, 2 }, { 0x628, 0xFE8F, 4 }, { 0x629, 0xFE93, 2 }, { 0x62A, 0xFE95, 4 },
    { 0x62B, 0xFE99, 4 }, { 0x62C, 0xFE9D, 4 }, { 0x62D, 0xFEA1, 4 }, { 0x62E, 0xFEA5, 4 }, { 0x62F, 0xFEA9, 2 },
    { 0x630, 0xFEAB, 2 }, { 0x631, 0xFEAD, 2 }, { 0x632, 0xFEAF, 2 }, { 0x633, 0xFEB1, 4 }, { 0x634, 0xFEB5, 4 },
    { 0x635, 0xFEB9, 4 }, { 0x636, 0xFEBD, 4 }, { 0x637, 0xFEC1, 4 }, { 0x638, 0xFEC5, 4 }, { 0x639, 0xFEC9, 4 },
    { 0x63A, 0xFECD, 4 }, { 0x641, 0xFED1, 4 }, { 0x642, 0xFED5, 4 }, { 0x643, 0xFED9, 4 }, { 0x644, 0xFEDD, 4 },
    { 0x645, 0xFEE1, 4 }, { 0x646, 0xFEE5, 4 }, { 0x647, 0xFEE9, 4 }, { 0x648, 0xFEED, 2 }, { 0x649, 0xFEEF, 2 },
    { 0x64A, 0xFEF1, 4 }, { 0x679, 0xFB66, 4 }, { 0x67E, 0xFB56, 4 }, { 0x686, 0xFB7A, 4 }, { 0x688, 0xFB88, 2 },
    { 0x691, 0xFB8C, 2 }, { 0x698, 0xFB8A, 2 }, { 0x6A9, 0xFB8E, 4 }, { 0x6AD, 0xFBD3, 4 }, { 0x6AF, 0xFB92, 4 },
    { 0x6BA, 0xFB9E, 2 }, { 0x6BE, 0xFBAA, 4 }, { 0x6C1, 0xFBA6, 4 }, { 0x6C6, 0xFBD9, 2 }, { 0x6C7, 0xFBD7, 2 },
    { 0x6C8, 0xFBDB, 2 }, { 0x6CB, 0xFBDE, 2 }, { 0x6CC, 0xFBFC, 4 }, { 0x6D0, 0xFBE4, 4 }, { 0x6D2, 0xFBAE, 2 },
    { 0x6D5, 0xFEE9, 2 },
};
static int ar_find(uint32_t c)
{
    for (unsigned i = 0; i < sizeof ar_forms / sizeof ar_forms[0]; i++) if (ar_forms[i].c == c) return (int)i;
    return -1;
}

static int cp_rtl(uint32_t c) { return (c >= 0x590 && c < 0x900) || (c >= 0xFB1D && c < 0xFE00) || (c >= 0xFE70 && c < 0xFEFF); }

/* a word as the letters to draw (Arabic letters joined); returns their number */
static int cap_letters(const char *s, int len, uint32_t *o, int max, int *rtl)
{
    uint32_t c[64];
    int n = 0, k = 0;
    const char *e = s + len;
    while (s < e && n < 64) c[n++] = utf8_next(&s);
    *rtl = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (cp_rtl(c[i])) *rtl = 1;
        int f = ar_find(c[i]);
        if (f < 0) { o[k++] = c[i]; continue; }
        int p = i - 1, q = i + 1; /* neighbours, vowel marks skipped */
        while (p >= 0 && uf_w(c[p]) == 0) p--;
        while (q < n && uf_w(c[q]) == 0) q++;
        int pf = p >= 0 ? ar_find(c[p]) : -1, nf = q < n ? ar_find(c[q]) : -1;
        int jp = p >= 0 && (c[p] == 0x640 || (pf >= 0 && ar_forms[pf].n == 4)) && ar_forms[f].n > 1;
        int jn = ar_forms[f].n == 4 && q < n && (c[q] == 0x640 || (nf >= 0 && ar_forms[nf].n > 1));
        if (c[i] == 0x644 && q == i + 1 && q < n && (c[q] == 0x627 || c[q] == 0x622 || c[q] == 0x623 || c[q] == 0x625)) {
            o[k++] = (c[q] == 0x627 ? 0xFEFB : c[q] == 0x622 ? 0xFEF5 : c[q] == 0x623 ? 0xFEF7 : 0xFEF9) + (jp ? 1 : 0); /* lam + alef */
            i++;
            continue;
        }
        o[k++] = ar_forms[f].f + (uint32_t)(jp ? jn ? 3 : 1 : jn ? 2 : 0);
    }
    return k;
}

typedef struct { const char *s; int len, w; uint32_t col; uint8_t rtl, brk, glue; } cap_word;
#define CAP_WORDS 1200
static cap_word cap_wd[CAP_WORDS];
static int cap_nw;

/* Adds text to the caption words. brk = it starts on a new line. Chinese, Japanese and
 * Thai have no spaces: there every letter may start a new line. */
static void cap_add(const char *p, uint32_t col, int rtl, int brk, int hs)
{
    int glue = 0;
    while (*p && cap_nw < CAP_WORDS) {
        while (*p == ' ') { p++; glue = 0; }
        if (!*p) break;
        const char *b = p;
        int first = 1, free_prev = 0, w = 0, cps = 0;
        for (const char *q = p; *q && *q != ' '; q++) cps += (*q & 0xC0) != 0x80;
        const int hang = glue || cps > 14; /* Korean normally has spaces, its speech model writes none */
        while (*p && *p != ' ') {
            const char *q = p;
            uint32_t c = utf8_next(&q);
            int wc = uf_w(c), fr = (c >= 0x2E80 && c < 0xA000) || (c >= 0xFF00 && c < 0xFFF0) || (c >= 0xE00 && c < 0xE80) ||
                         (hang && c >= 0xAC00 && c < 0xD7A4);
            /* closing punctuation stays with the letter before it */
            int close = c == 0x3001 || c == 0x3002 || c == 0xFF0C || c == 0xFF01 || c == 0xFF1F || c == 0x300D || c == 0xFF09 || c == 0x30FC;
            if (!first && wc && !close && (fr || free_prev)) break;
            free_prev = fr;
            first = 0;
            p = q;
        }
        uint32_t o[64];
        int isr, n = cap_letters(b, (int)(p - b), o, 64, &isr);
        for (int i = 0; i < n; i++) w += uf_w(o[i]);
        cap_wd[cap_nw++] = (cap_word){ b, (int)(p - b), w * hs / 2, col, (uint8_t)rtl, (uint8_t)brk, (uint8_t)glue };
        brk = 0;
        glue = 1; /* (a space resets it) */
    }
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

    /* the finished text, then the words being heard (other colour) */
    const int rtl = L && L->rtl;
    cap_nw = 0;
    cap_add(done, C_TEXT, rtl, 0, hs);
    cap_add(part, 0xFFB8C4D0u, rtl, 0, hs);
    const int nw = cap_nw;
    const cap_word *wd = cap_wd;
    if (!nw) return;
    /* word-wrap into lines (a word wider than a line gets a line of its own and is cut) */
    static int line_of[CAP_WORDS];
    int nlines = 0, lw = 0;
    const int space = 3 * hs;
    for (int i = 0; i < nw; i++) {
        int sp = wd[i].glue ? 0 : space;
        if (i == 0) { line_of[i] = 0; lw = wd[i].w; nlines = 1; continue; }
        if (wd[i].brk || lw + sp + wd[i].w > maxw) { nlines++; lw = wd[i].w; }
        else lw += sp + wd[i].w;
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
    int cur = -1, x = 0;
    for (int i = 0; i < nw; i++) {
        if (line_of[i] < first) continue;
        const int r = wd[i].rtl;
        if (line_of[i] != cur) {
            cur = line_of[i];
            x = r ? W - 10 : 10;
        } else if (!wd[i].glue) x += r ? -space : space;
        int y = y0 + (cur - first) * lh;
        uint32_t o[64];
        int isr, n = cap_letters(wd[i].s, wd[i].len, o, 64, &isr);
        if (r && !isr) { /* a number or a Latin word in right-to-left text reads left to right */
            x -= wd[i].w;
            int xx = x;
            for (int k = 0; k < n; k++) {
                int w = uf_w(o[k]) * hs / 2;
                if (xx >= 4 && xx + w <= W - 4) uf_draw(xx, y, hs, wd[i].col, o[k]);
                xx += w;
            }
            continue;
        }
        for (int k = 0; k < n; k++) {
            int w = uf_w(o[k]) * hs / 2;
            if (r) {
                x -= w;
                if (x < 4) break;
                /* (a mark of zero width is drawn half a letter to the left: move it onto its letter) */
                uf_draw(w ? x : x + 8 * hs / 2, y, hs, wd[i].col, o[k]);
            } else {
                if (x + w > W - 4) break;
                uf_draw(x, y, hs, wd[i].col, o[k]);
                x += w;
            }
        }
    }
}
/* ---- Morse decoder text: where the live captions are, over the lower half
 * of the waterfall in the caption font; Text size LARGE = like big captions, the
 * whole waterfall. The spectrum stays visible for tuning. A thin status line
 * (tone, speed, SNR, key lamp, tuning hint) sits on top of the text. If captions
 * are on too, the Morse text moves up into the upper half. ---- */

static void draw_cwdec(void)
{
    morse_status ms;
    morse_get_status(MD, &ms);
    uf_load();
    const int big = st.cw_large;
    const int hs = big ? 4 : 3, lh = 17 * hs / 2 + 3, maxw = W - 20, info_h = 16;
    const int bottom = big || !st.stt ? BAR_Y : WF_Y + WF_H / 2; /* captions on: their half stays free */
    /* same lines as the captions (draw_captions): the status line goes above the text
     * (normal) or below it (big), not in place of a line - except with captions on,
     * where the upper half has to hold it too */
    const int NL = big ? (WF_H - 12 - info_h) / lh : st.stt ? (WF_H / 2 - info_h) / lh : (WF_H / 2) / lh;
    const int space = 3 * hs; /* the captions' gap between words */
#define CW_ADV(c) ((c) == ' ' ? space : uf_w(c) * hs / 2)

    static char buf[2048];
    int len = morse_get_text(MD, buf, sizeof buf);
    /* word-wrap (Morse text is plain ASCII), keep the last NL lines */
    enum { MAXL = 64 };
    static int ls[MAXL], ll[MAXL];
    int total = 0, p = 0;
    while (p < len && total < MAXL) {
        while (p < len && buf[p] == ' ') p++;
        if (p >= len) break;
        int w = 0, end = p, lastsp = -1;
        while (end < len) {
            if (buf[end] == ' ' && end > p && buf[end - 1] == ' ') { end++; continue; } /* (one gap) */
            int cw = CW_ADV((unsigned char)buf[end]);
            if (w + cw > maxw) break;
            if (buf[end] == ' ') lastsp = end;
            w += cw;
            end++;
        }
        if (end < len && lastsp > p) end = lastsp;
        if (end == p) end = p + 1;
        ls[total] = p;
        ll[total] = end - p;
        total++;
        p = end;
        if (total == MAXL && p < len) { /* (only the newest lines matter) */
            memmove(ls, ls + MAXL / 2, sizeof ls / 2);
            memmove(ll, ll + MAXL / 2, sizeof ll / 2);
            total = MAXL / 2;
        }
    }
    int first = total > NL ? total - NL : 0, shown = total - first;
    if (shown < 1) shown = 1; /* (room for the "listening" line) */
    int y0;
    int iy; /* status line */
    if (big) { /* as big captions: fills from the top, under the status line (it stays on top) */
        fill(0, WF_Y, W, bottom - WF_Y, 0xFF000000u);
        iy = WF_Y + 4;
        y0 = WF_Y + 8 + info_h;
    } else { /* as normal captions, status line above */
        y0 = bottom - shown * lh - 4;
        fill(0, y0 - 6 - info_h, W, bottom - y0 + 6 + info_h, 0xFF000000u);
        iy = y0 - info_h - 2;
    }

    text(10, iy + 3, 1, C_ACCENT, "CW");
    char info[96];
    snprintf(info, sizeof info, "TONE %.0f HZ   %.0f WPM%s   SNR %.0f DB%s", ms.pitch_hz, ms.wpm,
             st.cw_wpm ? " FIXED" : "", ms.snr_db, st.cw_afc ? "   AUTO-CENTRE" : "");
    text(30, iy + 3, 1, ms.locked ? C_TEXT : C_DIM, info);
    int lx = W - 10 - 10; /* key lamp: lights with each dot / dash */
    fill(lx, iy + 2, 10, 10, ms.key ? C_GOOD : 0xFF1A232Du);
    if (!ms.locked) text(lx - 8 - text_w("NO CW SIGNAL", 1), iy + 3, 1, C_WARN, "NO CW SIGNAL");
    else if (st.mode == M_CW && fabsf(ms.pitch_hz - 500) >= 100) {
        /* CW mode hears a signal at 500 Hz + (signal - dial). Off-centre signals sit
         * at the filter edge and decode badly: say which way to tune. */
        char hint[32];
        int off = (int)lroundf((ms.pitch_hz - 500) / 50) * 50;
        snprintf(hint, sizeof hint, "TUNE %+d HZ", off);
        text(lx - 8 - text_w(hint, 1), iy + 3, 1, C_WARN, hint);
    }

    if (total == 0) {
        const char *m = "LISTENING FOR MORSE...   START: SETTINGS   A + B: OFF";
        text(10, y0 + (lh - 7) / 2, 1, C_DIM, m);
        return;
    }
    for (int i = first; i < total; i++) {
        int x = 10, y = y0 + (i - first) * lh;
        for (int k = 0; k < ll[i]; k++) {
            uint32_t c = (unsigned char)buf[ls[i] + k];
            if (c == ' ' && k > 0 && buf[ls[i] + k - 1] == ' ') continue; /* (one gap) */
            if (c != ' ') uf_draw(x, y, hs, C_TEXT, c); /* decoded text is final: white like finished captions */
            x += CW_ADV(c);
        }
    }
#undef CW_ADV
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

/* local dongle settings row, between the S-meter row and the spectrum's scale */
static void draw_rtl_row(void)
{
    const int y = HDR_H, ty = y + (RTL_ROW_H - 14) / 2 + 1;
    fill(0, y, W, RTL_ROW_H, C_BG);
    fill(0, y, W, 1, C_GRID);
    char g[24], r[16], p[16];
    int now = R ? rtl_gain_now(R) : -1;
    if (st.rtl_gain == RTL_GAIN_BY_BAND) {
        if (now >= 0) snprintf(g, sizeof g, "AUTO %.1f", now / 10.0);
        else snprintf(g, sizeof g, "AUTO"); /* not open yet / no tuner gains */
    }
    else snprintf(g, sizeof g, "%.1f", st.rtl_gain / 10.0);
    snprintf(r, sizeof r, "%.3fM", st.rtl_rate / 1e6);
    snprintf(p, sizeof p, "%+d", st.rtl_ppm);
    if (st.rtl_ppm == 0) snprintf(p, sizeof p, "0");
    const char *lab[4] = { "GAIN", "RATE", "PPM", "BIAS-T" };
    const char *val[4] = { g, r, p, rtl_bias ? "ON" : "OFF" };
    /* one line from the left edge, same size as SQL/NR: label dim + value bright,
     * groups two spaces apart; bias-T ON in the warning colour */
    /* justified: 8 px margins, the spare width shared out equally between the groups */
    const int M = 8, LV = 10; /* margin, label-to-value gap */
    int gw[4], used = 0;
    for (int i = 0; i < 4; i++) used += gw[i] = text_w(lab[i], 2) + LV + text_w(val[i], 2);
    int spare = W - 2 * M - used, x = M;
    for (int i = 0; i < 4; i++) {
        if (i == 3) x = W - M - gw[3]; /* last group ends exactly on the right margin */
        text(x, ty, 2, C_DIM, lab[i]);
        text(x + text_w(lab[i], 2) + LV, ty, 2, (i == 3 && rtl_bias) || (i == 1 && st.rtl_rate > RTL_RATE_STABLE_MAX) ? C_WARN : C_TEXT, val[i]);
        x += gw[i] + spare / 3;
    }
}

/* ---- listeners on the receiver: "two people  users/max" in the bottom bar ----
 * KiwiSDR: asked every 5 s over the sound connection, like its own web page (kiwi_users; was
 * its /status page every 30 s - lagged, said 1/8 while user_cb showed 2). SpyServer: the protocol has no
 * count - the airspy.com directory has it (currentClientCount / maxClients), every 90 s.
 * OpenWebRX: the receiver says "clients" itself whenever it changes; it has no maximum.
 * Until the first answer the count from the receiver list (when it was opened) is shown. */
static struct {
    pthread_mutex_t m;
    char host[200];
    int port, tls, net, on;
    unsigned gen;
    int users, max;
    int started;
} rxu = { .m = PTHREAD_MUTEX_INITIALIZER, .users = -1, .max = -1 };

static void *rxu_thread(void *arg)
{
    (void)arg;
    unsigned done_gen = 0;
    Uint32 next = 0;
    for (;;) {
        SDL_Delay(1000);
        char host[200];
        int port, tls, net, on;
        unsigned gen;
        pthread_mutex_lock(&rxu.m);
        snprintf(host, sizeof host, "%s", rxu.host);
        port = rxu.port; tls = rxu.tls; net = rxu.net; on = rxu.on; gen = rxu.gen;
        pthread_mutex_unlock(&rxu.m);
        if (!on) continue;
        Uint32 now = SDL_GetTicks();
        if (gen != done_gen) { done_gen = gen; next = now + 2000; } /* a new receiver: ask soon */
        if ((Sint32)(now - next) < 0) continue;
        int u = -1, mx = -1, ok = 0;
        char *body = NULL, err[160];
        size_t len = 0;
        (void)tls;
        if (net == NET_SPY) { /* (KiwiSDR: not polled here - kiwi.c asks over its connection) */
            if (http_get("airspy.com", 443, "/directory/status.json", 1, &body, &len, NULL, err, sizeof err) >= 0 && body) {
                dir_entry *e = NULL;
                int n = dir_parse_spy(body, &e, 0, 0);
                for (int i = 0; i < n; i++)
                    if (!strcasecmp(e[i].host, host) && e[i].port == port) { u = e[i].users; mx = e[i].users_max; ok = 1; break; }
                free(e);
            }
            next = now + (ok ? 90000 : 120000);
            if (getenv("SDR_SPY_FAKE_LIST")) { u = atoi(getenv("SDR_SPY_FAKE_LIST")); ok = 1; } /* dev aid: the list says */
        } else next = now + 60000;
        free(body);
        if (getenv("SDR_USERS_DEBUG")) fprintf(stderr, "[users] %s:%d -> %d/%d%s\n", host, port, u, mx, ok ? "" : " (no answer)");
        if (!ok) continue; /* keep what is shown */
        pthread_mutex_lock(&rxu.m);
        if (rxu.gen == gen) { rxu.users = u; rxu.max = mx; }
        pthread_mutex_unlock(&rxu.m);
    }
    return NULL;
}

/* UI thread, every frame: which receiver to ask about (connected KiwiSDR / SpyServer only) */
static void rxu_follow(int connected)
{
    int net = st.server.net, on = connected && (net == NET_KIWI || net == NET_SPY);
    pthread_mutex_lock(&rxu.m);
    rxu.on = on;
    if (on && (strcmp(rxu.host, st.server.host) || rxu.port != st.server.port || rxu.net != net)) {
        snprintf(rxu.host, sizeof rxu.host, "%s", st.server.host);
        rxu.port = st.server.port;
        rxu.tls = st.server.tls;
        rxu.net = net;
        rxu.gen++;
        rxu.users = rxu.max = -1;
        directory *d = dir_of(net); /* the count from the receiver list, until the receiver answers */
        dir_lock(d);
        for (int i = 0; i < d->n; i++)
            if (!strcasecmp(d->e[i].host, st.server.host) && d->e[i].port == st.server.port) {
                rxu.users = d->e[i].users;
                rxu.max = d->e[i].users_max;
                break;
            }
        dir_unlock(d);
    }
    if (on && !rxu.started) {
        pthread_t t;
        if (pthread_create(&t, NULL, rxu_thread, NULL) == 0) { pthread_detach(t); rxu.started = 1; }
    }
    pthread_mutex_unlock(&rxu.m);
}

/* users now (and the maximum, or -1); 0 = nothing known */
static int rx_users(int *u, int *mx)
{
    *u = *mx = -1;
    if (is_owrx()) {
        owrx_info in;
        owrx_get_info(O, &in);
        if (in.clients > 0) *u = in.clients;
    } else if (st.server.net == NET_KIWI || is_spy()) {
        pthread_mutex_lock(&rxu.m); /* SpyServer: the list; KiwiSDR: the list until it answers */
        *u = rxu.users;
        *mx = rxu.max;
        pthread_mutex_unlock(&rxu.m);
        if (st.server.net == NET_KIWI) { /* live: asked every 5 s on the sound connection */
            int km, ku = kiwi_users(K, &km);
            if (ku >= 0) { *u = ku; if (km > 0) *mx = km; }
        }
    }
    if (is_spy()) {
        /* the airspy.com list lags (each server reports now and then): H 2026-12-22, Japan showed
         * 1/2 while another listener held the radio and this device could not change band. What
         * the server itself says now wins: connected = this device listens; no control = someone
         * else holds the radio, so at least 2 of us */
        double lo, hi;
        int chg, shared = spy_shared(&lo, &hi), ctl = rtl_spy_control(R, &chg);
        /* the other way round - H log 2026-12-22, Japan: "control LOST" then at once "control
         * GAINED" (the other listener came and left); icon green but still 2/2 from the list.
         * Control coming back to this device = the one who held it has gone: one fewer than
         * shown, kept until the list itself reports a new number. Goes by the server's change
         * counter, not by frames seen shared (LOST + GAINED can fall between two frames). */
        static int chg_seen = -1, shown = -1, ovr = -1, ovr_list = -2;
        static unsigned gen_seen;
        unsigned g;
        pthread_mutex_lock(&rxu.m);
        g = rxu.gen;
        int listu = rxu.users;
        pthread_mutex_unlock(&rxu.m);
        if (g != gen_seen) { gen_seen = g; chg_seen = -1; shown = -1; ovr = -1; } /* another receiver */
        if (ctl >= 0) {
            if (chg_seen >= 0 && chg != chg_seen && ctl == 1) {
                int before = shown > listu ? shown : listu; /* (LOST + GAINED unseen: the list's count) */
                ovr = before > 1 ? before - 1 : 1;
                ovr_list = listu;
                fprintf(stderr, "[users] control came back: the other listener left - showing %d until the list updates\n", ovr);
            }
            chg_seen = chg;
        }
        if (ovr >= 0 && listu != ovr_list) ovr = -1; /* the list has caught up */
        if (ovr >= 0) *u = ovr;
        int floor = shared ? 2 : ctl >= 0 ? 1 : 0;
        if (*u < floor) *u = floor;
        shown = *u;
    } else if (*u == 0) *u = 1; /* KiwiSDR list snapshot from before this device joined */
    return *u >= 0;
}

/* two people, 15 x 13 px: the one behind up-right, the front one with a gap round it;
 * one person (only this device listening): a single figure in the same box */
static void draw_people(int x, int y, uint32_t c, uint32_t bg, int single)
{
    for (int pass = single ? 2 : 0; pass < 3; pass++) {
        int cx = pass == 0 ? x + 10 : single ? x + 8 : x + 5, cy = pass == 0 || single ? y + 1 : y + 2;
        int h = pass == 1; /* the gap: the front person 1 px fatter in the background colour */
        uint32_t col = pass == 1 ? bg : c;
        fill(cx - 1 - h, cy - h, 3 + 2 * h, 1 + h, col);      /* head */
        fill(cx - 2 - h, cy + 1, 5 + 2 * h, 3, col);
        fill(cx - 1 - h, cy + 4, 3 + 2 * h, 1 + h, col);
        fill(cx - 2 - h, cy + 6 - h, 5 + 2 * h, 1 + h, col); /* shoulders */
        fill(cx - 4 - h, cy + 7, 9 + 2 * h, 4 + h, col);     /* body */
    }
}

static void draw_vol_bar(int x, uint32_t now);
static int vol_osd_alpha(uint32_t now);

/* osd = 1: the volume indicator layout (see draw_vol_bar): country, volume, time - the receiver
 * name, listeners and the date make room for it */
static void draw_bar_base(int osd)
{
    fill(0, BAR_Y, W, BAR_H, C_PANEL);
    char msg[160], buf[200];
    kiwi_state s = r_status(msg, sizeof msg);
    uint32_t c = s == KIWI_CONNECTED ? C_GOOD : s == KIWI_ERROR ? C_BAD : s == KIWI_CONNECTING ? C_WARN : C_DIM;
    fill(8, BAR_Y + 8, 8, 8, c);
    if (!st.server.host[0]) snprintf(buf, sizeof buf, "NO SERVER - PRESS START");
    else if (!radio_started) snprintf(buf, sizeof buf, "RADIO OFF - TURN ON IN MENU");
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
    else if (s == KIWI_CONNECTED) snprintf(buf, sizeof buf, "%s", st.server.name); /* (whole: it scrolls) */
    else if (s == KIWI_ERROR && rc_never_up && rc_unreachable(msg)) /* (see rc_never_up) */
        snprintf(buf, sizeof buf, "%.60s does not answer - its owner's router lets no visitors in. Pick another receiver",
                 st.server.name[0] ? st.server.name : st.server.host);
    else snprintf(buf, sizeof buf, "%s", msg);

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
    /* Volume indicator ON: the time stays, the date goes while it shows; mute is its crossed-out
     * speaker. OFF: "VOL nn" for 2 s and the word MUTE, as before. */
    const char *tp = strstr(clock_s, "  "); /* "TUE 22 DEC  20:21:33" -> the time part */
    if (!st.vol_osd && vol_time && now - vol_time < 2000) snprintf(right, sizeof right, "VOL %d", st.vol);
    else if (osd && tp) snprintf(right, sizeof right, "%s", tp + 2);
    else snprintf(right, sizeof right, "%s", clock_s);
    int rx = W - 8 - text_w(right, 2);
    if (osd) {
        rxu_follow(s == KIWI_CONNECTED); /* (the listeners count keeps following while hidden) */
        text(rx, BAR_Y + 6, 2, rc, right);
        enum { VW = 287 }; /* draw_vol_bar's width */
        int lx = 22, vx;
        if (s == KIWI_CONNECTED && !conn_pending && st.server.country[0])
            lx = text_marquee(lx, BAR_Y + 6, 2, C_FREQ, st.server.country, rx - 24 - VW - 16 - lx, 1) + 16;
        vx = (lx - 16 + rx) / 2 - VW / 2; /* centred (user) in the room between the country and the time */
        if (vx < lx) vx = lx;
        if (vx + VW > rx - 24) vx = rx - 24 - VW;
        draw_vol_bar(vx, now);
        return;
    }
    if (st.muted && !st.vol_osd) {
        rx -= text_w("MUTE  ", 2);
        text(rx, BAR_Y + 6, 2, C_WARN, "MUTE");
    }
    /* lock is shown in the header only */
    text(W - 8 - text_w(right, 2), BAR_Y + 6, 2, rc, right);
    { /* listeners: people + "users/max" (OpenWebRX: users only); one person = only this device.
       * Green = this device controls its tuning (KiwiSDR / OpenWebRX always, SpyServer when it
       * holds the radio); orange = a SpyServer where another listener controls the radio (tuning
       * limited - with pop-ups OFF this is the only sign). The user's colours, 2026-12-22 (the
       * earlier grey normal / red full are gone). Before the clock; the name stops before it. */
        rxu_follow(s == KIWI_CONNECTED);
        double lo, hi;
        int u, mx, shared = s == KIWI_CONNECTED && spy_shared(&lo, &hi);
        int known = s == KIWI_CONNECTED && rx_users(&u, &mx);
        if (known || shared) {
            char us[24] = "";
            if (known && mx > 0) snprintf(us, sizeof us, "%d/%d", u, mx);
            else if (known) snprintf(us, sizeof us, "%d", u);
            uint32_t uc = shared ? C_WARN : C_GOOD;
            int tw = us[0] ? text_w(us, 2) : 0;
            int bx = rx - 16 - tw - (tw ? 5 : 0) - 15;
            draw_people(bx, BAR_Y + 5, uc, C_PANEL, known && u <= 1 && !shared);
            if (tw) text(bx + 15 + 5, BAR_Y + 6, 2, uc, us);
            rx = bx;
        }
    }

    /* left: country + receiver name (or status). Both stop before the clock / MUTE; a name
     * too long for the room scrolls back and forth (it was cut off, or ran under the clock) */
    int lx = 22;
    if (s == KIWI_CONNECTED && !conn_pending && st.server.country[0]) {
        int cmaxw = (rx - 12 - lx) / 2; /* country gets at most half the room */
        lx = text_marquee(lx, BAR_Y + 6, 2, C_FREQ, st.server.country, cmaxw, 1) + 12;
    }
    text_marquee(lx, BAR_Y + 6, 2, C_TEXT, buf, rx - 28 - lx, 1); /* clear gap before the clock */
}

/* ---------- volume indicator (user 2026-12-22) ----------
 * In the bar, on one line with the country and the time: it takes the receiver name's place
 * (the name, listeners and date are hidden while it shows). Square, no box: speaker icon,
 * 20 bars of 5 % - white = level, grey = the rest - and the number. Shown while VOL is pressed /
 * held, 1.5 s after the last change, then a 0.2 s cross-fade back; while muted it stays, the
 * speaker grey and crossed out in red, the bars grey. Headphones icon = Bluetooth output.
 * A VOL press at 100 blinks the top bar off, at 0 the bottom bar on.
 * Settings > Volume overlay OFF = the old "VOL nn" / MUTE text. */
static int vol_osd_alpha(uint32_t now)
{
    if (!st.vol_osd) return 0;
    if (st.muted) return 255;
    if (!vol_time) return 0;
    Uint32 t = now - vol_time;
    return t < 1500 ? 255 : t < 1700 ? 255 - (int)((t - 1500) * 255 / 200) : 0;
}

static void draw_bits(int x, int y, const char *const *rows, int nr, uint32_t c)
{
    for (int j = 0; j < nr; j++)
        for (int i = 0; rows[j][i]; i++)
            if (rows[j][i] == '#') fill(x + i, y + j, 1, 1, c);
}

static void draw_vol_bar(int x, uint32_t now)
{
    int muted = st.muted, bt = out_bt || bt_pa != NULL;
    uint32_t ic = muted ? C_DIM : C_TEXT;
    int iy = BAR_Y + 6; /* the bar's text row: 14 px */
    if (bt) {
        static const char *const hp[] = {
            "....######....", "..##......##..", ".#..........#.", ".#..........#.", "#............#",
            "#............#", "#............#", "###........###", "####......####", "####......####",
            "####......####", "####......####", ".##........##." };
        draw_bits(x + 1, iy, hp, 13, ic);
    } else {
        static const char *const sp[] = {
            "......#", ".....##", "....###", "#######", "#######", "#######", "#######",
            "#######", "#######", "#######", "....###", ".....##", "......#" };
        draw_bits(x, iy, sp, 13, ic);
        int waves = muted || st.vol == 0 ? 0 : st.vol <= 50 ? 1 : 2;
        for (int w = 0; w < waves; w++) { /* sound waves right of the cone */
            double r = w ? 8.5 : 5.0;
            for (int dy = -7; dy <= 7; dy++)
                for (int dx = 2; dx <= 10; dx++) {
                    double d = sqrt((double)dx * dx + (double)dy * dy);
                    if (fabs(d - r) <= 0.75 && abs(dy) <= r * 0.72) fill(x + 5 + dx, iy + 6 + dy, 1, 1, C_TEXT);
                }
        }
    }
    if (muted) { /* crossed out in red */
        int len = bt ? 16 : 11;
        for (int t = 0; t <= 32; t++) fill(x - 2 + len * t / 32, iy - 1 + 14 * t / 32, 2, 2, C_BAD);
    }
    const uint32_t on = muted ? C_DIM : C_TEXT, off = muted ? 0xFF262F3Au : 0xFF3A4654u;
    int bx = x + 26, n = (st.vol + 2) / 5;
    int blink = vol_limit_time && now - vol_limit_time < 300;
    for (int i = 0; i < 20; i++) {
        uint32_t c = i < n ? on : off;
        if (blink && st.vol >= 100 && i == 19) c = off;
        if (blink && st.vol <= 0 && i == 0) c = on;
        fill(bx + i * 11, iy, 8, 14, c);
    }
    char num[8];
    snprintf(num, sizeof num, "%d", st.vol);
    text(bx + 20 * 11 - 3 + 12, iy, 2, muted ? C_DIM : C_TEXT, num); /* right after the bars */
}

static void draw_bar(void)
{
    uint32_t now = SDL_GetTicks();
    int a = vol_osd_alpha(now);
    if (a <= 0) { draw_bar_base(0); return; }
    if (a >= 255) { draw_bar_base(1); return; }
    static uint32_t base[W * BAR_H]; /* fading out: mix the volume layout into the normal bar */
    draw_bar_base(0);
    memcpy(base, fb + BAR_Y * W, sizeof base);
    draw_bar_base(1);
    uint32_t *p = fb + BAR_Y * W;
    for (int i = 0; i < W * BAR_H; i++) {
        uint32_t v = p[i], b = base[i];
        uint32_t r = (((v >> 16) & 255) * a + ((b >> 16) & 255) * (255 - a)) / 255;
        uint32_t g = (((v >> 8) & 255) * a + ((b >> 8) & 255) * (255 - a)) / 255;
        uint32_t bl = ((v & 255) * a + (b & 255) * (255 - a)) / 255;
        p[i] = 0xFF000000u | (r << 16) | (g << 8) | bl;
    }
}

/* Controls Help: built from the live button mapping (Settings > Controls, controls.cfg),
 * so it always shows what the buttons do on THIS device. Up/Down scroll. */
static void help_keys(int f1, int f2, char *out, size_t n)
{
    /* modifiers first, the d-pad last: "SELECT+LEFT/RIGHT", "A+UP/DOWN" */
    static const int order[] = { BM_SELECT, BM_MENU, BM_START, BM_L1, BM_R1, BM_L2, BM_R2, BM_A, BM_B, BM_X, BM_Y,
                                 BM_UP, BM_DOWN, BM_LEFT, BM_RIGHT,
                                 CTL_LS_UP, CTL_LS_DOWN, CTL_LS_LEFT, CTL_LS_RIGHT, BM_L3,
                                 CTL_RS_UP, CTL_RS_DOWN, CTL_RS_LEFT, CTL_RS_RIGHT, BM_R3 };
    unsigned m1 = ctl.bind[f1], m2 = f2 >= 0 ? ctl.bind[f2] : 0;
    char a[48] = "", b[48] = "", c[48] = "";
    unsigned com = f2 >= 0 ? m1 & m2 : 0, d1 = m1 & ~com, d2 = m2 & ~com;
    int pair_ok = f2 >= 0 && m1 && m2 && ctl_popcnt(d1) == 1 && ctl_popcnt(d2) == 1;
    for (int pass = 0; pass < 3; pass++) {
        unsigned m = pass == 0 ? (pair_ok ? com : m1) : pass == 1 ? (pair_ok ? d1 : m2) : d2;
        char *dst = pass == 0 ? a : pass == 1 ? b : c;
        for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
            if (m & CTL_BIT(order[i])) {
                size_t l = strlen(dst);
                snprintf(dst + l, 48 - l, "%s%s", l ? "+" : "", ctl_blabel(order[i]));
            }
    }
    if (f2 < 0) snprintf(out, n, "%s", m1 ? a : "NOT SET");
    else if (pair_ok && b[1] == '-' && !strncmp(b + 1, "-STICK ", 7) && !strncmp(c + 1, "-STICK ", 7) && b[0] == c[0])
        snprintf(out, n, "%s%s%cS %s/%s", a, a[0] ? "+" : "", b[0], b + 8, c + 8); /* "RS LEFT/RIGHT", "LS UP/DOWN" (fits) */
    else if (pair_ok) snprintf(out, n, "%s%s%s/%s", a, a[0] ? "+" : "", b, c);
    else snprintf(out, n, "%s / %s", m1 ? a : "NOT SET", m2 ? b : "NOT SET");
}

static void draw_help(void)
{
    typedef struct { int f1, f2; const char *keys, *desc; } hl; /* f1 < 0 and no keys: a heading */
    static const hl L[] = {
        /* same sections and order as Settings > Controls (ctl_fns) */
        { -1, -1, NULL, "EVERYWHERE" },
        { FN_LOCK, -1, NULL, "LOCK / UNLOCK BUTTONS" },
        { FN_SCREEN, -1, NULL, "SCREEN OFF (ANY KEY: ON)" },
        { FN_EXIT, -1, NULL, "EXIT" },
        { -1, -1, "VOL +/-", "VOLUME (ALSO AIRPODS)" },
        { -1, -1, NULL, "TUNING" },
        { FN_TUNE_DN, FN_TUNE_UP, NULL, "TUNE (ATS: PREV/NEXT STATION)" },
        { FN_STEP_UP, FN_STEP_DN, NULL, "TUNING STEP BIGGER/SMALLER" },
        { FN_BAND_DN, FN_BAND_UP, NULL, "PREV / NEXT BAND (DONGLE: PAGE)" },
        { FN_BANDLIST, -1, NULL, "BAND LIST (A: TUNE, B: CLOSE)" },
        { -1, -1, "", "(OWRX: AFFECTS ALL USERS, 1/12 S)" },
        { FN_ZOOM_OUT, FN_ZOOM_IN, NULL, "ZOOM OUT / IN" },
        { FN_ATS, -1, NULL, "ATS AUTO SCAN ON/OFF" },
        { -1, -1, NULL, "MODE AND SOUND" },
        { FN_MODE, -1, NULL, "MODE (AM / FM / SSB ...)" },
        { FN_FILTER, -1, NULL, "FILTER WIDTH" },
        { FN_AUTO, -1, NULL, "AMS AUTO MODE + STEP ON/OFF" },
        { FN_SQL_DN, FN_SQL_UP, NULL, "SQUELCH 0-15 (AM/SSB/NFM)" },
        { FN_NR_DN, FN_NR_UP, NULL, "NOISE FILTER NR 0-5" },
        { FN_STEREO, -1, NULL, "FM STEREO / MONO (WFM)" },
        { FN_MUTE, -1, NULL, "MUTE" },
        /* f1 -9: shown only while some stick line is (RG35XX H, a stick ON) */
        { -9, -1, NULL, "JOYSTICKS" },
        { FN_LS_TUNE_DN, FN_LS_TUNE_UP, NULL, "TUNE" },
        { FN_LS_STEP_UP, FN_LS_STEP_DN, NULL, "TUNING STEP BIGGER/SMALLER" },
        { FN_LS_WCLOCK, -1, NULL, "WORLD CLOCK / MAP" },
        { FN_RS_SQL_DN, FN_RS_SQL_UP, NULL, "SQUELCH" },
        { FN_RS_NR_DN, FN_RS_NR_UP, NULL, "NOISE FILTER" },
        { FN_RS_SONG, -1, NULL, "SONG RECOGNITION" },
        { -9, -1, "", "(ON/OFF: SETTINGS > CONTROLS)" },
        { -1, -1, NULL, "FAVOURITES" },
        { FN_FAV, -1, NULL, "SAVE RECEIVER TO FAVOURITES" },
        { FN_FAV_STN, -1, NULL, "SAVE STATION TO FAVOURITES" },
        { -1, -1, NULL, "CAPTIONS AND DECODERS" },
        { FN_CAPTIONS, -1, NULL, "CAPTIONS (SPEECH TO TEXT)" },
        { FN_CAPSIZE, -1, NULL, "BIG / NORMAL CAPTIONS" },
        { FN_CW, -1, NULL, "MORSE DECODER ON/OFF" },
        { FN_SSTV, -1, NULL, "SSTV PICTURES ON/OFF" },
        { FN_SONG, -1, NULL, "SONG RECOGNITION" },
        { -1, -1, NULL, "CLOCK, TIMER AND MENUS" },
        { FN_WCLOCK, -1, NULL, "WORLD CLOCK / MAP" },
        { FN_SLEEP, -1, NULL, "SLEEP TIMER (30-120 MIN)" },
        { FN_MENU, -1, NULL, "MENU" },
        { FN_START, -1, NULL, "MENU (MORSE/SSTV ON: SETTINGS)" },
        { -1, -1, NULL, "LOCAL DONGLE (RTL-SDR) ONLY" },
        { FN_GAIN_DN, FN_GAIN_UP, NULL, "GAIN DOWN/UP (AUTO, 0-49.6 DB)" },
        { FN_RATE_DN, FN_RATE_UP, NULL, "SAMPLE RATE 0.25 - 3.2 MHZ" },
        { FN_PPM_DN, FN_PPM_UP, NULL, "PPM CORRECTION -1 / +1" },
        { FN_BIAS, -1, NULL, "BIAS-T ON/OFF (ASKS BEFORE ON)" },
        { -1, -1, NULL, "CONTROLS" },
        { -1, -1, "RIGHT+Y+B+A", "HOLD 2 S: RESET ALL CONTROLS" },
        { -1, -1, "", "CHANGE THEM: SETTINGS > CONTROLS" },
    };
    /* stick lines only for a stick that is there and ON; the JOYSTICKS heading only with one of them */
    static hl Lv[sizeof L / sizeof L[0]];
    int n = 0, sticks = !ctl_row_hidden(FN_LS_TUNE_DN) || !ctl_row_hidden(FN_RS_SQL_DN);
    for (size_t i = 0; i < sizeof L / sizeof L[0]; i++)
        if (L[i].f1 == -9 ? sticks : !(L[i].f1 >= 0 && ctl_row_hidden(L[i].f1))) Lv[n++] = L[i];
    const int mw = 624, x = (W - mw) / 2, lh = 19, top = 8, foot = 24;
    const int vis = (H - top * 2 - 12 - foot) / lh;
    int maxs = n - vis > 0 ? n - vis : 0;
    if (help_scroll > maxs) help_scroll = maxs;
    if (help_scroll < 0) help_scroll = 0;
    tint(0, 0, W, H, 0xFF000000u, 160);
    fill(x, top, mw, H - 2 * top, C_PANEL);
    fill(x, top, mw, 2, C_ACCENT);
    const int kx = x + 12, dx = x + 12 + 18 * 12; /* key column 18 characters */
    for (int i = 0; i < vis && help_scroll + i < n; i++) {
        const hl *e = &Lv[help_scroll + i];
        int y = top + 10 + i * lh;
        if (e->f1 < 0 && !e->keys) { text(kx, y, 2, C_ACCENT, e->desc); continue; }
        char k[64];
        if (e->keys) snprintf(k, sizeof k, "%s", e->keys);
        else help_keys(e->f1, e->f2, k, sizeof k);
        int unset = !strcmp(k, "NOT SET");
        int kw = text_w(k, 2);
        if (kw > dx - kx - 8) { /* a long combo: smaller key text (still too long: scrolls) */
            text_marquee(kx, y + 4, 1, unset ? C_DIM : C_FREQ, k, dx - kx - 8, 1);
        } else text(kx, y, 2, unset ? C_DIM : C_FREQ, k);
        text_marquee(dx, y, 2, C_TEXT, e->desc, x + mw - 10 - dx, 1); /* too long: scrolls back and forth */
    }
    int fy = H - top - foot + 4;
    fill(x, fy - 4, mw, 1, C_GRID);
    char ft[80];
    snprintf(ft, sizeof ft, "UP/DOWN: SCROLL %d/%d   B: BACK   MENU: CLOSE", help_scroll + vis < n ? help_scroll + vis : n, n);
    text(W / 2 - text_w(ft, 2) / 2, fy, 2, C_DIM, ft);
}

static void draw_bandlist(void)
{
    int n = bl_count();
    if (n <= 0) { bl_open = 0; return; }
    if (bl_sel >= n) bl_sel = n - 1;
    if (bl_sel < 0) bl_sel = 0;
    const int mw = 560, x = (W - mw) / 2, top = 8, lh = 22, head = 34, foot = 26;
    const int vis = (H - 2 * top - head - foot - 6) / lh;
    if (bl_first < 0) bl_first = bl_sel - vis / 2; /* just opened: the current band in the middle */
    if (bl_sel < bl_first) bl_first = bl_sel;
    if (bl_sel >= bl_first + vis) bl_first = bl_sel - vis + 1;
    if (bl_first > n - vis) bl_first = n - vis;
    if (bl_first < 0) bl_first = 0;
    int kind = bl_kind(), cur = bl_current();
    tint(0, 0, W, H, 0xFF000000u, 160);
    fill(x, top, mw, H - 2 * top, C_PANEL);
    fill(x, top, mw, 2, C_ACCENT);
    text(x + 14, top + 12, 2, C_ACCENT,
         kind == BL_RTL ? "BANDS - LOCAL RTL-SDR" : kind == BL_OWRX ? "BANDS - OPENWEBRX" : kind == BL_SPY ? "BANDS - SPYSERVER" : "BANDS - KIWISDR");
    char cnt[24];
    snprintf(cnt, sizeof cnt, "%d/%d", bl_sel + 1, n);
    text(x + mw - 14 - text_w(cnt, 1), top + 16, 1, C_DIM, cnt);
    for (int k = 0; k < vis && bl_first + k < n; k++) {
        int i = bl_first + k, iy = top + head + 8 + k * lh;
        char nm[64], rng[48];
        bl_label(i, nm, sizeof nm, rng, sizeof rng);
        if (i == bl_sel) fill(x + 6, iy - 4, mw - 12, lh, 0xFF22384Bu);
        uint32_t c = i == cur ? C_GOOD : i == bl_sel ? C_TEXT : 0xFFB8C4D0u; /* now playing: green */
        int rw = rng[0] ? text_w(rng, 2) : 0;
        int room = mw - 28 - 24 - (rw ? rw + 16 : 0);
        if (i == cur) text(x + 14, iy, 2, C_GOOD, ">");
        text_marquee(x + 14 + 24, iy, 2, c, nm, room, i == bl_sel); /* long server profile names: cut, scroll when selected */
        if (rw) text(x + mw - 14 - rw, iy, 2, i == cur ? C_GOOD : C_DIM, rng);
    }
    if (n > vis) { /* scroll bar */
        int th = H - 2 * top - head - foot - 8, bh = th * vis / n;
        if (bh < 10) bh = 10;
        int by = top + head + 4 + (th - bh) * bl_first / (n - vis);
        fill(x + mw - 5, top + head + 4, 2, th, C_GRID);
        fill(x + mw - 6, by, 4, bh, C_ACCENT);
    }
    int fy = H - top - foot + 6;
    fill(x, fy - 6, mw, 1, C_GRID);
    const char *ft = kind == BL_OWRX ? "A: SWITCH (ALL USERS)  B: CLOSE  L1/R1: PAGE"
                                     : "A: TUNE   B: CLOSE   L1/R1: PAGE";
    int sc = text_w(ft, 2) <= mw - 20 ? 2 : 1;
    text(W / 2 - text_w(ft, sc) / 2, fy + (sc == 1 ? 4 : 0), sc, C_DIM, ft);
}

static void draw_overlays(void)
{
    Uint32 now = SDL_GetTicks();
    if (spy_block_t && now - spy_block_t < 4000 && is_spy() && !menu_open && st.toasts) {
        /* shared SpyServer (spy_blocked): a pop-up, so only with Pop-up messages ON (the user turned
         * them off and saw it anyway); with them off the bottom bar's SHARED badge says it */
        char l2[64];
        if (spy_block_hi - spy_block_lo < 30e6)
            snprintf(l2, sizeof l2, "TUNING ONLY %.2f - %.2f MHZ", spy_block_lo / 1e6, spy_block_hi / 1e6);
        else snprintf(l2, sizeof l2, "TUNING ONLY %.0f - %.0f MHZ", spy_block_lo / 1e6, spy_block_hi / 1e6);
        const char *l1 = "SHARED SPYSERVER";
        const char *l3 = "ANOTHER LISTENER CONTROLS ITS RADIO";
        const char *l4 = "TRY AGAIN LATER, OR PICK ANOTHER RECEIVER";
        int bw = text_w(l1, 3);
        if (text_w(l2, 2) > bw) bw = text_w(l2, 2);
        if (text_w(l3, 1) > bw) bw = text_w(l3, 1);
        if (text_w(l4, 1) > bw) bw = text_w(l4, 1);
        int y = SPEC_Y + 30;
        fill(W / 2 - bw / 2 - 14, y, bw + 28, 104, C_PANEL);
        fill(W / 2 - bw / 2 - 14, y, bw + 28, 2, C_WARN);
        text(W / 2 - text_w(l1, 3) / 2, y + 12, 3, C_WARN, l1);
        text(W / 2 - text_w(l2, 2) / 2, y + 44, 2, C_TEXT, l2);
        text(W / 2 - text_w(l3, 1) / 2, y + 70, 1, C_DIM, l3);
        text(W / 2 - text_w(l4, 1) / 2, y + 84, 1, C_DIM, l4);
    } else if (band_msg_time && now - band_msg_time < 1500) {
        /* dongle pages are "NAME n/m  RANGE": the name big, the range on a second
         * line (it used to be cut at 20 characters: "FM RADIO 5/8  97.8-1") */
        char nm[64], rng[48] = "";
        snprintf(nm, sizeof nm, "%s", band_label);
        char *sp = strstr(nm, "  ");
        if (sp) { snprintf(rng, sizeof rng, "%s", sp + 2); *sp = 0; }
        int sc = 4;
        while (sc > 1 && text_w(nm, sc) > W - 40) sc--;
        int tw = text_w(nm, sc);
        Uint32 wait = pend_profile >= 0 && is_owrx() ? band_wait_ms() : 0;
        char sub[48] = "";
        if (wait) snprintf(sub, sizeof sub, "SWITCHING IN %u S (RECEIVER LIMIT)", (unsigned)((wait + 999) / 1000));
        int rw = rng[0] ? text_w(rng, 2) : 0;
        int bw = tw;
        if (rw > bw) bw = rw;
        if (text_w(sub, 1) > bw) bw = text_w(sub, 1);
        int h = 48 + (rng[0] ? 24 : 0) + (sub[0] ? 16 : 0);
        fill(W / 2 - bw / 2 - 12, SPEC_Y + 40, bw + 24, h, C_PANEL);
        text(W / 2 - tw / 2, SPEC_Y + 50, sc, C_FREQ, nm);
        int ly = SPEC_Y + 50 + 7 * sc + 8;
        if (rng[0]) { text(W / 2 - rw / 2, ly, 2, C_TEXT, rng); ly += 22; }
        if (sub[0]) text(W / 2 - text_w(sub, 1) / 2, ly + 2, 1, C_WARN, sub);
    }
    if (menu_open) {
        menu_item it[MENU_MAX];
        int n = build_menu(it);
        const int maxvis = 17;
        int vis = n < maxvis ? n : maxvis;
        int first = menu_sel - vis / 2;
        if (first > n - vis) first = n - vis;
        if (first < 0) first = 0;
        int mh = vis * 22 + 58, mw = 520;
        int x = (W - mw) / 2, y = (H - mh) / 2;
        int dy = menu_page == PG_SQL ? HDR_H : 0; /* squelch page: S-meter, signal and SQL level stay bright */
        tint(0, dy, W, H - dy, 0xFF000000u, 140);
        fill(x, y, mw, mh, C_PANEL);
        int netpage = menu_page == PG_WIFI || menu_page == PG_BT;
        stt_dl_info sd;
        stt_dl_get(&sd);
        if (menu_page == PG_STT_LANG) {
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
            int favfoot = menu_page == PG_FAVS || (menu_page == PG_MAIN && menu_sel < n && fav_area(it, menu_sel));
            text(x + 14, y + mh - 16, 1, C_DIM,
                 favfoot ? (st.nlist || stn_n ? "A OPEN/TUNE   LEFT/RIGHT CLOSE/OPEN   X SORT   L2 REMOVE   L2+R2 CLEAR   B CLOSE"
                                              : "SAVE: X + Y RECEIVER, UP + X + Y STATION   B CLOSE")
                 : menu_page == PG_CW ? "LEFT/RIGHT CHANGE   A SELECT   B / START BACK TO THE DECODER"
                 : menu_page == PG_SSTV ? "LEFT/RIGHT CHANGE   A SELECT   B / START BACK TO THE PICTURE"
                 : menu_page == PG_SQL ? "LEFT/RIGHT CHANGE (HOLD = FASTER)   A ON RESET   B BACK"
                 : menu_page == PG_SETTINGS || menu_page == PG_STT || menu_page == PG_DEBUG ? "LEFT/RIGHT CHANGE   A SELECT / OPEN   B BACK"
                 : menu_page == PG_WIFI ? "A CONNECT TO THE NETWORK   LEFT/RIGHT WI-FI OFF/ON   B BACK"
                 : menu_page == PG_BT ? "A PAIR / CONNECT / DISCONNECT (AIRPODS: OPEN)   L2 FORGET   B BACK"
                 : menu_page == PG_AIRPODS ? "LEFT/RIGHT NOISE CONTROL   A SELECT   B BACK"
                                      : "A SELECT   LEFT/RIGHT RECEIVER OFF/ON (OFF + LEFT: CLOSE SECTION)   B CLOSE");
        }
        fill(x, y, mw, 2, C_ACCENT);
        text(x + 14, y + 12, 2, C_ACCENT,
             menu_page == PG_FAVS ? "FAVOURITES" : menu_page == PG_CW ? "MORSE DECODER SETTINGS"
             : menu_page == PG_SSTV ? "SSTV SETTINGS" : menu_page == PG_SETTINGS ? "SETTINGS"
             : menu_page == PG_WIFI ? "WI-FI" : menu_page == PG_BT ? "BLUETOOTH"
             : menu_page == PG_AIRPODS ? "AIRPODS" : menu_page == PG_STT ? "SPEECH TO TEXT" : menu_page == PG_STT_LANG ? "LIVE CAPTION"
             : menu_page == PG_SQL ? "SQUELCH PARAMETERS" : menu_page == PG_DEBUG ? "DEBUGGING" : "MENU");
        if ((menu_page == PG_FAVS || (menu_page == PG_MAIN && !st.menu_fav_shut)) && (st.nlist > 1 || stn_n > 1)) {
            char so[40];
            snprintf(so, sizeof so, "FAVOURITES SORT: %s", fav_sort_label[st.fav_sort]);
            text(x + 14 + text_w(menu_page == PG_FAVS ? "FAVOURITES" : "MENU", 2) + 16, y + 16, 1, C_DIM, so);
        }
        if (n > vis) {
            char sc[24];
            snprintf(sc, sizeof sc, "%d/%d", menu_sel + 1, n);
            text(x + mw - 14 - text_w(sc, 1), y + 16, 1, C_DIM, sc);
        } else if (menu_page == PG_MAIN && st.menu_fav_shut) { /* credit line (licence: required notice) */
            const char *cr = "RG35XX SDR V" APP_VERSION " - DEVPAUL";
            text(x + mw - 14 - text_w(cr, 1), y + 16, 1, C_DIM, cr);
        }
        for (int k = 0; k < vis; k++) {
            int i = first + k;
            char lb[200];
            menu_label(&it[i], lb, sizeof lb);
            char *val = strchr(lb, '\t'); /* "Name\tvalue": value right-aligned */
            if (val) *val++ = 0;
            int iy = y + 34 + k * 22;
            int kd = it[i].kind;
            if (menu_is_header(kd)) { /* section heading: small accent text + thin line; A expands / collapses */
                if (i == menu_sel) fill(x + 6, iy - 4, mw - 12, 22, 0xFF22384Bu);
                int hx = x + 14 + ((kd == MI_HDR_STN || kd == MI_HDR_RX) && menu_page == PG_MAIN ? 24 : 0); /* under FAVOURITES */
                text(hx, iy, 2, i == menu_sel ? C_TEXT : C_ACCENT, lb);
                int lw = text_w(lb, 2);
                if (hx - x + lw < mw - 36) fill(hx + lw + 10, iy + 7, mw - 24 - (hx - x) - lw, 1, 0xFF46557Eu);
                continue;
            }
            if (i == menu_sel) fill(x + 6, iy - 4, mw - 12, 22, 0xFF22384Bu);
            int dim = menu_info_row(kd) || kd == MI_NOFAV || kd == MI_NOSTN || (kd == MI_LOCAL_RTL && !rtl_present() && !power_local_on()) || /* no dongle: grey */ (kd == MI_CW_FILTER && st.mode != M_CW) || kd == MI_WIFI_NONE ||
                      kd == MI_BT_NONE || (kd == MI_WIFI_POWER && !ns.has_wifi) || (kd == MI_BT_POWER && !ns.has_bt) ||
                      (kd == MI_WIFI_NET && ns.wifi[it[i].arg].signal < 0 && !ns.wifi[it[i].arg].active);
            uint32_t c = dim ? C_DIM : i == menu_sel ? C_TEXT : 0xFFB8C4D0u;
            /* items under a LOCAL / ONLINE heading are indented so they read as part of it */
            int sub = kd == MI_LOCAL_RTL || kd == MI_BROWSE_KIWI || kd == MI_BROWSE_OWRX || kd == MI_BROWSE_SPY || kd == MI_FAVS ||
                      kd == MI_RECONNECT || kd == MI_FAV || kd == MI_STN || kd == MI_NOFAV || kd == MI_NOSTN;
            int deep = menu_page == PG_MAIN && (kd == MI_FAV || kd == MI_STN || kd == MI_NOFAV || kd == MI_NOSTN); /* FAVOURITES > section > line */
            int rdot = val && (kd == MI_LOCAL_RTL || kd == MI_BROWSE_KIWI || kd == MI_BROWSE_OWRX || kd == MI_BROWSE_SPY);
            /* the label stops before the value (or the receiver dot): too long = cut at the edge,
             * and on the highlighted row it scrolls back and forth so it can be read */
            int lx = x + 14 + (deep ? 48 : sub ? 24 : 0);
            int rlim = rdot ? x + mw - 14 - 12 - 10 : val ? x + mw - 14 - text_w(val, 2) - 14 : x + mw - 14;
            text_marquee(lx, iy, 2, c, lb, rlim - lx, i == menu_sel);
            /* favourites: the country in yellow, as in the receiver lists; connected = green */
            uint32_t vc = kd == MI_FAV || kd == MI_STN ? C_FREQ : kd == MI_LOCAL_RTL ? C_GOOD : C_ACCENT; /* dongle ON: green */
            if (kd == MI_STT_LANG && sd.phase != STT_DL_NONE && sd.lang == it[i].arg) vc = C_WARN;
            else if (kd == MI_STT_LANG && stt_installed(it[i].arg)) vc = C_GOOD;
            else if (kd == MI_STT_LANG) vc = C_DIM;
            if ((kd == MI_WIFI_NET && ns.wifi[it[i].arg].active) || (kd == MI_BT_DEV && ns.bt[it[i].arg].connected))
                vc = C_GOOD;
            if (val && (kd == MI_LOCAL_RTL || kd == MI_BROWSE_KIWI || kd == MI_BROWSE_OWRX || kd == MI_BROWSE_SPY)) {
                /* receivers: just a dot, green ON / red OFF (no ON/OFF text) */
                fill_dot(x + mw - 14 - 6, iy + 7, 6, !strcmp(val, "ON") ? C_GOOD : C_BAD);
                val = NULL;
            }
            if (val) text(x + mw - 14 - text_w(val, 2), iy, 2, dim && kd != MI_LOCAL_RTL ? C_DIM : vc, val);
        }
    }
    if (browse_open_flag) {
        fill(0, 0, W, H, C_BG);
        fill(0, 0, W, 30, C_PANEL);
        dir_lock(bdir);
        browse_filter();
        int ow = bdir->type == NET_OWRX, spy = bdir->type == NET_SPY;
        char hdr[96];
        snprintf(hdr, sizeof hdr, "%s RECEIVERS  %d", ow ? "OPENWEBRX" : spy ? "SPYSERVER" : "KIWISDR", browse_n);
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
            char us[24];
            uint32_t uc;
            int nr; /* the name's right edge: clear of the users / HTTPS on the right */
            if (ow) {
                snprintf(us, sizeof us, "%s", e->tls ? "HTTPS" : "");
                uc = C_DIM;
                text(W - 10 - text_w(us, 1), y + 6, 1, uc, us);
                nr = W - 10 - (us[0] ? text_w(us, 1) + 12 : 0);
            } else {
                if (e->users_max > 0) snprintf(us, sizeof us, "%d/%d", e->users, e->users_max);
                else snprintf(us, sizeof us, "?");
                uc = e->users_max > 0 && e->users >= e->users_max ? C_BAD : e->users_max > 0 && e->users >= e->users_max - 1 ? C_WARN : C_GOOD;
                text(W - 10 - text_w(us, 2), y + 4, 2, uc, us);
                nr = W - 10 - text_w(us, 2) - 14;
            }
            /* whole name: cut at the edge, scrolling back and forth on the highlighted row */
            text_marquee(10, y + 4, 2, i == browse_sel ? C_TEXT : 0xFFB8C4D0u, e->name, nr - 10, i == browse_sel);
            char dv[48] = ""; /* SpyServer: the device and its range, bottom right */
            if (spy) {
                snprintf(dv, sizeof dv, "%s%s%s", e->device, e->device[0] && e->bands[0] ? " " : "", e->bands);
                for (char *q = dv; *q; q++) *q = (char)toupper((unsigned char)*q);
                text(W - 10 - text_w(dv, 1), y + 22, 1, C_DIM, dv);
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
            char sn[16] = "";
            if (e->snr >= 0) snprintf(sn, sizeof sn, "SNR %d", e->snr);
            /* keep clear of SNR / version / device on the right; highlighted row: scrolls */
            int sr = W - 10 - (dv[0] ? text_w(dv, 1) + 10 : 0);
            if (sn[0] && !dv[0]) sr = W - 10 - text_w(sn, 1) - 10;
            if (ow && e->version[0]) sr = W - 10 - text_w(e->version, 1) - 6 - 10; /* "V" + version */
            text_marquee(sx, y + 22, 1, C_DIM, sub, sr - sx, i == browse_sel);
            if (sn[0]) text(W - 10 - text_w(sn, 1), y + 22, 1, C_DIM, sn);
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
    if (howto_open && menu_open) draw_howto();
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
    if (help_open) draw_help();
    if (bl_open) draw_bandlist();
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
    dir_resort(&spy_dir, st.my_lat, st.my_lon);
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
        if (st.server.host[0] && radio_started) connect_server(); /* only if you had picked one */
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
            if (radio_started) {
                show_toast("Test finished - reconnecting the radio");
                connect_server();
            } else show_toast("Test finished");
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

/* Live monitor feature buttons ("fn:<controls.cfg key>"): runs the function itself, no button
 * combo needed (a mouse clicks one button at a time). Radio-screen functions close any menu /
 * list first, like pressing them on the radio screen would need. */
static void web_fn(const char *key)
{
    int f = -1;
    for (int i = 0; i < FN_COUNT; i++)
        if (!strcmp(ctl_fns[i].key, key)) { f = i; break; }
    if (f < 0) { fprintf(stderr, "[remote] unknown function %s\n", key); return; }
    fprintf(stderr, "[remote] function %s\n", key);
    if (f == FN_SCREEN) { screen_set(screen_off); return; } /* (toggle: the page can switch it back on) */
    if (ctl_fns[f].group != G_ALL && f != FN_MENU && f != FN_START && (cur_screen() || howto_open)) {
        howto_open = 0;
        menu_close();
    }
    if ((f == FN_MENU || f == FN_START) && cur_screen()) { menu_close(); return; } /* (Menu again closes it) */
    run_fn(f, 0);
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

    trace("app started (v" APP_VERSION ")");
    if (!shot_path) {
        if (access("running.flag", F_OK) == 0) {
            safe_start = 1;
            trace("SAFE START: the last start did not finish - no automatic Wi-Fi / Bluetooth / clock jobs");
        }
        FILE *rf = fopen("running.flag", "w");
        if (rf) { fputs("SDR app running\n", rf); fflush(rf); fsync(fileno(rf)); fclose(rf); }
    }
    load_settings();
    ats_fine_want = ats_on; /* ATS remembered on: the receiver's fine data is wanted from the start */
    nc_hp_volume_set(st.vol); /* Bluetooth headphones start at the app volume */
    load_servers();
    load_stations();
    if (!st.server.host[0] && st.nlist > 0) st.server = st.list[0];
    if (shot_server) parse_server(shot_server, &st.server);
    if (getenv("SDR_DIR_DUMP")) { /* dev aid: the KiwiSDR list as the browser has it (cached files), TSV */
        const char *which = getenv("SDR_DIR_DUMP"); /* 1/kiwi, owrx, spy */
        net_type nt = !strcmp(which, "owrx") ? NET_OWRX : !strcmp(which, "spy") ? NET_SPY : NET_KIWI;
        directory *dd = dir_of(nt);
        dir_init(dd, nt);
        dir_load_cache(dd);
        for (int i = 0; i < dd->n; i++) {
            const dir_entry *e = &dd->e[i];
            printf("%s\t%d\t%s\t%.4f\t%.4f\t%d\t%d\t%s\t%s\t%d\t%s\n", e->host, e->port, e->name, e->has_pos ? e->lat : 999.0,
                   e->has_pos ? e->lon : 999.0, e->users, e->users_max, e->country, e->path, e->tls, e->loc);
        }
        return 0;
    }
    if (getenv("SDR_AMS_DUMP")) { /* dev aid: what AMS picks, per frequency, per receiver location */
        static const double fz[] = { 0.2, 1.0, 7.1, 14.2, 27.185, 28.5, 29.6, 40, 50.125, 52.525, 70, 84.7, 98.7, 121.5, 125,
                                     137.5, 144.3, 145, 156.8, 160, 162.4, 165, 180, 200, 230, 243, 250, 261.807, 275, 300,
                                     350, 385, 399.3, 405, 420, 432.2, 433.92, 435, 446.1, 462.6, 465, 851, 868.3, 915,
                                     1090, 1296.2, 1297 };
        static const struct { const char *nm; double lon; } rg[] = { { "USA", -100 }, { "EUROPE", 10 }, { "PHILIPPINES", 121 }, { "JAPAN", 139.7 }, { "UNKNOWN", NAN } };
        for (int dev = 0; dev < 2; dev++) {
            st.server.net = dev ? NET_RTL : NET_SPY;
            printf("== %s\n%-9s", dev ? "LOCAL DONGLE (location = yours)" : "SPYSERVER (location = the receiver's)", "MHZ");
            for (size_t r = 0; r < sizeof rg / sizeof rg[0]; r++) printf(" | %-24s", rg[r].nm);
            printf("\n");
            for (size_t i = 0; i < sizeof fz / sizeof fz[0]; i++) {
                printf("%-9g", fz[i]);
                for (size_t r = 0; r < sizeof rg / sizeof rg[0]; r++) {
                    st.server.has_pos = !isnan(rg[r].lon);
                    st.server.lon = rg[r].lon;
                    st.my_lon = rg[r].lon;
                    const band_def *b = auto_band_at((long long)(fz[i] * 1e6 + 0.5));
                    char c[40];
                    snprintf(c, sizeof c, "%s %s", b ? modes[b->mode].name : "-", b ? b->name : "(mode kept)");
                    printf(" | %-24s", c);
                }
                printf("\n");
            }
        }
        return 0;
    }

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

    bm_init("."); /* the app runs in its own folder; the shared layout file is ../buttons.cfg */
    ctl_init(ctl_fns, FN_COUNT, ctl_groups, G_COUNT, ".", ctl_ctx, ctl_toast); /* Settings > Controls: controls.cfg */
    ctl.stick_group = G_STICKS; /* the stick on/off rows go in JOYSTICKS */
    ctl.marquee = bm_marquee;   /* long labels / combos scroll instead of overlapping */
    /* save station is UP + X + Y (v1.1.0; Left and Right clashed with tuning / PPM): an older
     * controls.cfg still holding an earlier default (LEFT or RIGHT + X + Y) is moved along,
     * a different own binding is kept */
    {
        unsigned xy = CTL_BIT(BM_X) | CTL_BIT(BM_Y), was = ctl.bind[FN_FAV_STN];
        if (was == (CTL_BIT(BM_LEFT) | xy) || was == (CTL_BIT(BM_RIGHT) | xy)) {
            ctl.bind[FN_FAV_STN] = CTL_BIT(BM_UP) | xy;
            ctl_save();
            fprintf(stderr, "[controls] save station is now UP + X + Y (was an earlier default, %s + X + Y)\n",
                    was & CTL_BIT(BM_LEFT) ? "LEFT" : "RIGHT");
        }
    }
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        SDL_Joystick *j = SDL_JoystickOpen(i);
        if (j && SDL_JoystickNumAxes(j) >= 4) rstick_ok = 1; /* RG35XX H: second stick */
        if (j)
            fprintf(stderr, "joystick %d: %s buttons=%d hats=%d axes=%d\n", i, SDL_JoystickName(j),
                    SDL_JoystickNumButtons(j), SDL_JoystickNumHats(j), SDL_JoystickNumAxes(j));
    }
    /* right-stick rows only on a device that has one (H; not the Plus). PC keeps them (dev tests). */
#ifdef RG35XX
    ctl.no_sticks = !rstick_ok;
#else
    ctl.no_sticks = getenv("SDR_NO_RSTICK") != NULL; /* dev aid: the Plus view */
    if (getenv("SDR_LS_OFF")) ctl.ls_off = 1; /* dev aid: Controls page with the left stick off */
#endif

    build_palette();
    battery_find();
    dir_init(&kiwi_dir, NET_KIWI);
    dir_init(&owrx_dir, NET_OWRX);
    dir_init(&spy_dir, NET_SPY);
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
    R = rtl_create(&cb);
    st.wf_center_req = -1e9;
    /* no automatic connection at start: the menu opens and you pick
     * the local dongle or an online receiver; the last one stays in RECONNECT */
    if (shot_server || getenv("SDR_RTL_FILE") || getenv("SDR_AUTOCONNECT")) { if (st.server.host[0]) connect_server(); } /* dev aids */
    else { menu_open = 1; menu_sel = 1; }
    if (getenv("SDR_SHOT_BROWSE")) { browse_open(atoi(getenv("SDR_SHOT_BROWSE")) == 2 ? NET_OWRX : atoi(getenv("SDR_SHOT_BROWSE")) == 3 ? NET_SPY : NET_KIWI); browse_sel = 2; }
    if (getenv("SDR_SHOT_MENU")) { menu_open = 1; menu_sel = 3; }
    if (getenv("SDR_SHOT_WORLDCLOCK")) wc_open = 1; /* dev aid: world clock screenshot */
    if (getenv("SDR_SHOT_TOAST")) { show_toast(getenv("SDR_SHOT_TOAST")); toast_hold = 1; } /* dev aid */
    if (getenv("SDR_SHOT_PAGE")) { /* dev aid: settings / wifi / bt */
        const char *p = getenv("SDR_SHOT_PAGE");
        if (!strcmp(p, "controls")) ctl_open();
        else if (!strcmp(p, "help")) { help_open = 1; help_scroll = 0; }
        else if (!strcmp(p, "main")) menu_open_page(PG_MAIN);
        else menu_open_page(!strcmp(p, "wifi") ? PG_WIFI : !strcmp(p, "bt") ? PG_BT : !strcmp(p, "stt") ? PG_STT :
                       !strcmp(p, "favs") ? PG_FAVS : !strcmp(p, "sql") ? PG_SQL : !strcmp(p, "debug") ? PG_DEBUG :
                       !strcmp(p, "lang") ? PG_STT_LANG : PG_SETTINGS);
    }
    stt_init(); /* idle until X: nothing is loaded at start */
    {
        char cwd[512];
        remote_init(getcwd(cwd, sizeof cwd) ? cwd : ".");
        if (!st.remote_pin[0]) {
            srand((unsigned)time(NULL) ^ (unsigned)getpid());
            snprintf(st.remote_pin, sizeof st.remote_pin, "%04d", rand() % 10000);
            save_settings();
        }
        if (!shot_path && !safe_start) { /* safe start skips them: a crash must not be repeatable remotely */
            if (st.ssh_on && remote_ssh_set(1) != 0) fprintf(stderr, "[remote] %s\n", remote_ssh_msg());
            if (st.web_on) remote_web_set(1, st.remote_pin);
        } else if (getenv("SDR_REMOTE")) { /* dev aid: live monitor in --shot runs */
            remote_web_set(1, st.remote_pin);
        }
    }

    while (!quit) {
        Uint32 t0 = SDL_GetTicks();
        if (rtl_rate_exp_was) { /* once, on the first frame (a toast set during start-up would time out unseen) */
            if (is_rtl()) {
                char m[120];
                snprintf(m, sizeof m, "Sample rate back to 2.048 MHz at start (%.3f MHz is experimental)", rtl_rate_exp_was / 1e6);
                show_toast(m);
            }
            rtl_rate_exp_was = 0;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) handle_event(&e);
        process_repeat();
        { /* dev aid: SDR_SIM="r2,r2,start,down" presses one button per second from t=6s;
           * the live monitor (remote.c) queues presses the same way */
            static const char *sim;
            static Uint32 next_sim = 6000;
            if (!sim) sim = getenv("SDR_SIM") ? getenv("SDR_SIM") : "";
            char rp[64];
            const char *one = NULL;
            size_t l = 0;
            if (*sim && SDL_GetTicks() >= next_sim) {
                one = sim;
                l = strcspn(sim, ",");
                sim += l;
                if (*sim == ',') sim++;
                next_sim += getenv("SDR_SIM_MS") ? (Uint32)atoi(getenv("SDR_SIM_MS")) : 1000;
            } else if (remote_take_press(rp, sizeof rp)) {
                one = rp;
                l = strlen(rp);
                fprintf(stderr, "[remote] press %s\n", rp);
            }
            if (one && !strncmp(one, "fn:", 3)) {
                char k[64];
                snprintf(k, sizeof k, "%.*s", (int)(l > 3 ? l - 3 : 0), one + 3);
                web_fn(k);
                one = NULL;
            }
            if (one) {
                static const char *names[A_ALL] = { "left", "right", "up", "down", "a", "b", "x", "y", "l1", "r1",
                                                    "l2", "r2", "select", "start", "menu", "volup", "voldn", "l3", "r3",
                                                    "rs_up", "rs_down", "rs_left", "rs_right",
                                                    "ls_up", "ls_down", "ls_left", "ls_right" };
                int held[4], nh = 0; /* "x+y" = hold both, then release */
                for (const char *t = one; t < one + l && nh < 4;) {
                    size_t tl = strcspn(t, "+,");
                    if (t + tl > one + l) tl = (size_t)(one + l - t);
                    for (int a = 0; a < A_ALL; a++)
                        if (names[a][0] && strlen(names[a]) == tl && !strncasecmp(t, names[a], tl)) { set_pressed(a, 1); held[nh++] = a; }
                    t += tl;
                    if (*t == '+') t++;
                }
                for (int i = 0; i < nh; i++) set_pressed(held[i], 0);
            }
        }
        remote_frame(fb, W, H); /* live monitor: copies the last frame only when a client asked */
        if (remote_restart_requested() && !quit) {
            fprintf(stderr, "[quit] restart asked by the live monitor\n");
            quit = 1;
            exit_code = REMOTE_RESTART_CODE;
        }
        {
            static Uint32 last_state;
            if (st.web_on && SDL_GetTicks() - last_state > 500) {
                last_state = SDL_GetTicks();
                char js[1536], rxname[96];
                snprintf(rxname, sizeof rxname, "%s", st.server.name);
                for (char *c = rxname; *c; c++)
                    if (*c == '"' || *c == '\\' || (unsigned char)*c < 32) *c = ' ';
                int bwv = modes[st.mode].bw[st.bwi], sv = steps[st.step];
                char gtxt[24];
                if (st.rtl_gain == RTL_GAIN_BY_BAND) {
                    int gn = R ? rtl_gain_now(R) : -1;
                    if (gn >= 0) snprintf(gtxt, sizeof gtxt, "AUTO %.1f", gn / 10.0);
                    else snprintf(gtxt, sizeof gtxt, "AUTO");
                } else snprintf(gtxt, sizeof gtxt, "%.1f DB", st.rtl_gain / 10.0);
                const char *netn = st.server.net == NET_OWRX ? "owrx" : st.server.net == NET_SPY ? "spy" : is_rtl() ? "rtl" : "kiwi";
                snprintf(js, sizeof js,
                         "{\"freq_hz\":%lld,\"mode\":\"%s\",\"bw\":%d,\"step\":%d,\"vol\":%d,\"muted\":%d,\"sql\":%d,\"nr\":%d,"
                         "\"receiver\":\"%s\",\"host\":\"%s:%d\",\"net\":\"%s\",\"menu_open\":%d,\"menu_page\":%d,"
                         "\"menu_sel\":%d,\"screen_off\":%d,\"stt\":%d,\"stt_large\":%d,\"cwdec\":%d,\"sstv\":%d,"
                         "\"ats\":%d,\"ams\":%d,\"stereo\":%d,\"locked\":%d,\"wclock\":%d,\"songs\":%d,"
                         "\"sleep_min\":%d,\"rtl\":%d,\"bias\":%d,\"gain\":\"%s\",\"rate\":%d,\"ppm\":%d,\"bat\":%d,\"uptime_s\":%u}",
                         st.freq, modes[st.mode].name, bwv, sv, st.vol, st.muted, st.sql, st.nr, rxname,
                         st.server.host, st.server.port, netn, menu_open || cur_screen() != 0,
                         menu_page, menu_sel, screen_off, st.stt, st.stt_large, st.cwdec, st.sstv,
                         ats_on, st.automode, st.stereo, st.locked, wc_open, song_open,
                         sleep_min ? (sleep_left_ms() + 59999) / 60000 : 0, is_rtl(), rtl_bias, gtxt, st.rtl_rate, st.rtl_ppm, bat_pct,
                         SDL_GetTicks() / 1000);
                for (char *c = js; *c; c++)
                    if (*c == '\\' || (unsigned char)*c < 32) *c = ' ';
                remote_set_state(js);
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
        rtl_rate_pending();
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
        rtl_poll();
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
            lay_off = is_rtl() ? RTL_ROW_H : 0;
            draw_header();
            if (lay_off) draw_rtl_row();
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
        ctl_draw(fb, W, H, bm_text, bm_text_w); /* Settings > Controls, over everything while open */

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
    rtl_destroy(R); /* also turns the bias tee off */
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    bt_stop();
    nc_shutdown(); /* stops bluealsa (after the sound device using it is closed) */
    stt_shutdown();
    remote_shutdown(); /* open SSH sessions keep going */
    if (!shot_path) unlink("running.flag"); /* clean exit: next start is a normal one */
    trace("app exited normally");
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return exit_code;
}
