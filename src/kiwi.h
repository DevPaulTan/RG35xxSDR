/* KiwiSDR network client: one audio (SND) and one waterfall (W/F) WebSocket. */
#ifndef KIWI_H
#define KIWI_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    KIWI_IDLE,
    KIWI_CONNECTING,
    KIWI_CONNECTED,
    KIWI_ERROR
} kiwi_state;

typedef struct {
    /* Called from the network thread with decoded mono audio. */
    void (*on_audio)(void *user, const int16_t *samples, int n, double rate);
    /* Called from the network thread with one waterfall line in dBm.
     * start_khz/span_khz describe the frequency range the bins cover. */
    void (*on_wf)(void *user, const float *dbm, int n, double start_khz, double span_khz);
    void *user;
    /* OpenWebRX+ broadcast FM stereo (BCFM): interleaved L,R frames. If NULL the
     * client mixes them down and calls on_audio instead. */
    void (*on_audio_lr)(void *user, const int16_t *lr, int frames, double rate);
} kiwi_callbacks;

typedef struct kiwi kiwi;

kiwi *kiwi_create(const kiwi_callbacks *cb);
void kiwi_destroy(kiwi *k);

/* Starts connecting in the background. ident is shown to other users of the receiver. */
void kiwi_start(kiwi *k, const char *host, int port, const char *ident);
void kiwi_stop(kiwi *k);

/* freq_khz is the dial frequency; mode is a Kiwi mode name (am, usb, lsb, cw, nbfm, sam);
 * lo/hi are the passband edges in Hz relative to freq_khz. Safe to call any time. */
void kiwi_tune(kiwi *k, double freq_khz, const char *mode, int lo, int hi);

/* Waterfall zoom 0..14 and centre frequency. The centre is clamped to the band. */
void kiwi_set_wf(kiwi *k, int zoom, double center_khz);
/* where the waterfall for this zoom/centre will start and how wide (kHz); 0 = not known yet */
int kiwi_wf_predict(kiwi *k, int zoom, double center_khz, double *start_khz, double *span_khz);

/* AGC on (1) or fixed manual gain 0..120 (0). */
void kiwi_set_agc(kiwi *k, int on, int man_gain);

kiwi_state kiwi_status(kiwi *k, char *msg, size_t msglen);
float kiwi_smeter_dbm(kiwi *k);
/* listeners now (this one included; -1 = not known yet), and the channels the receiver has
 * (-1 = unknown): asked every 5 s on the sound connection (SET GET_USERS -> MSG user_cb) */
int kiwi_users(kiwi *k, int *max);
double kiwi_max_khz(kiwi *k);

/* Diagnostics for the --test mode. */
void kiwi_stats(kiwi *k, long *audio_samples, long *wf_frames, double *audio_rate);

#endif
