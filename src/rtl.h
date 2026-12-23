/* Local RTL-SDR source: the driver's rtl_tcp program (rtlsdr/bin, own process) + dsp.c.
 * Same shape as the OpenWebRX client (owrx.h): the tuner covers samp_rate around
 * center_hz, the waterfall is cropped in the app (set_view / view_predict). Unlike a
 * web receiver, tuning outside that window simply moves the tuner. */
#ifndef RTL_H
#define RTL_H

#include <stddef.h>
#include "kiwi.h" /* kiwi_state, kiwi_callbacks */
#include "owrx.h" /* owrx_info */

/* the V4 spec says 500 kHz, but its HF upconverter path tunes lower (weaker): LW included */
#define RTL_MIN_HZ 100000.0
#define RTL_MAX_HZ 1766000000.0

typedef struct rtl rtl;

rtl *rtl_create(const kiwi_callbacks *cb);
void rtl_destroy(rtl *r);

/* Opens the first dongle and starts streaming. Dev aid: src = "file:PATH:CENTRE_HZ:RATE"
 * plays a .cu8 recording in real time (looping) instead. src NULL = the dongle. */
void rtl_start(rtl *r, const char *src);
void rtl_stop(rtl *r);

/* mode = OpenWebRX mode name (am, sam, lsb, usb, cw, nfm, wfm); lo/hi as kiwi_tune */
void rtl_tune(rtl *r, double freq_khz, const char *mode, int lo, int hi);

kiwi_state rtl_status(rtl *r, char *msg, size_t msglen);
float rtl_smeter_dbm(rtl *r);       /* rough dBm (from dBFS and the gain) */
void rtl_get_info(rtl *r, owrx_info *out);

/* zoom >= 0: the tuner window (0) and crops of it; zoom < 0 (down to -RTL_WIDE_LEVELS): a swept wide
 * view 2^-zoom times the tuner window, made by hopping the tuner (no sound while sweeping) */
#define RTL_WIDE_LEVELS 4
void rtl_set_view(rtl *r, int zoom, double center_hz);
int rtl_view_predict(rtl *r, int zoom, double center_hz, double *start_khz, double *span_khz);
int rtl_max_zoom(rtl *r);
int rtl_min_zoom(rtl *r);
/* band jump: if lo..hi fits in the tuner window, centre the tuner on it (whole band on screen) */
void rtl_center_band(rtl *r, double lo_hz, double hi_hz, double dial_hz);

/* settings, safe any time (applied to a running dongle) */
#define RTL_GAIN_BY_BAND (-2)
void rtl_set_gain(rtl *r, int tenth_db);  /* -1 = tuner AGC, RTL_GAIN_BY_BAND = top gain on HF, 29.7 dB above */
#define RTL_NRATES 11
#define RTL_RATE_STABLE_MAX 2400000       /* above: may drop samples (experimental) */
extern const int rtl_rates[RTL_NRATES];   /* 0.25 .. 2.4 MHz clean, 2.56 / 2.88 / 3.2 MHz experimental */
void rtl_set_rate(rtl *r, int sps);       /* one of rtl_rates (default 2048000); restarts the stream */
void rtl_set_ppm(rtl *r, int ppm);
/* FM stereo (WFM): on = L,R audio (on_audio_lr) while the station's 19 kHz pilot is locked */
void rtl_set_stereo(rtl *r, int on);
int rtl_stereo_pilot(rtl *r); /* 1 = the station broadcasts stereo (pilot locked) */
/* rtl_start(r, "spy:HOST:PORT") plays an Airspy SpyServer through the same demodulator.
 * Its tunable range (Hz) once connected: returns 0 when not known (or not a SpyServer). */
int rtl_spy_range(rtl *r, double *lo, double *hi);
int rtl_spy_control(rtl *r, int *changes);
void rtl_set_bias_tee(rtl *r, int on);
int rtl_get_gains(rtl *r, int *tenth_db, int max); /* the tuner's gain steps (0 = not open) */
int rtl_gain_now(rtl *r);                 /* gain in use (tenths), -1 = AGC */

/* Signal report for the log (field tests): ok = 0 until a waterfall line was measured.
 * peak/floor are per FFT bin on the dongle's dBm scale: peak = strongest bin in the passband,
 * floor = median of the whole tuner window. clip_pct = ADC samples at 0/255 since the last call. */
typedef struct {
    int ok;
    float level_dbm, peak_dbm, floor_dbm, clip_pct;
    double rate;
} rtl_sig;
void rtl_get_signal(rtl *r, rtl_sig *s);

/* true if the RTL-SDR driver is in place (rtlsdr/bin/rtl_tcp, run as its own process) */
int rtl_lib_ok(void);
/* 1 = an RTL2832U dongle of any known make (Blog V3/V4, NooElec, generic ...) is on USB */
int rtl_usb_present(void);

#endif
