/* OpenWebRX / OpenWebRX+ network client (one WebSocket: audio, FFT, control). */
#ifndef OWRX_H
#define OWRX_H

#include <stddef.h>
#include "kiwi.h" /* kiwi_state, kiwi_callbacks */

typedef struct owrx owrx;

typedef struct {
    int gen;              /* increments when centre/profile changes */
    double center_hz, samp_rate, start_hz;
    char start_mod[16];   /* already mapped to an analog mode */
    char profile_id[96];
    char receiver_name[80];
    int has_sam, has_wfm;
    int has_bcfm;         /* OpenWebRX+ broadcast FM stereo decoder (used for WFM) */
    int clients;          /* listeners now, this app included ("clients" message); 0 = not told yet */
} owrx_info;

owrx *owrx_create(const kiwi_callbacks *cb);
void owrx_destroy(owrx *o);

/* base_path is the receiver page path ("/" normally); "ws/" is appended. */
void owrx_start(owrx *o, const char *host, int port, const char *base_path, int tls);
void owrx_stop(owrx *o);

void owrx_tune(owrx *o, double freq_khz, const char *mode, int lo, int hi);

kiwi_state owrx_status(owrx *o, char *msg, size_t msglen);
float owrx_smeter_db(owrx *o);
void owrx_get_info(owrx *o, owrx_info *out);

/* Waterfall zoom (done in the app; the server always sends the whole band).
 * zoom 0 = whole band, each step halves the span around center_hz. */
void owrx_set_view(owrx *o, int zoom, double center_hz);
/* where the waterfall window for this zoom/centre will be (kHz); 0 = not known yet */
int owrx_view_predict(owrx *o, int zoom, double center_hz, double *start_khz, double *span_khz);
int owrx_max_zoom(owrx *o);

int owrx_profile_count(owrx *o);
void owrx_profile_name(owrx *o, int i, char *out, size_t n);
int owrx_profile_current(owrx *o); /* index or -1 */
/* Switches band for everyone on this receiver. Servers may ban clients that
 * switch many times within a few seconds, so callers should debounce. */
int owrx_select_profile(owrx *o, int i);

/* Server-side squelch threshold in dB (same scale as owrx_smeter_db); -150 = off. */
void owrx_set_squelch(owrx *o, double db);

#endif
