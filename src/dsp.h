/* Radio DSP for a local RTL-SDR: 8-bit I/Q in, waterfall lines + demodulated audio out.
 *
 * Input rate must be 256 kHz * 2^k (256k, 512k, 1.024M, 2.048M). Pipeline:
 *   u8 -> float, DC removal -> [FFT waterfall]
 *   -> NCO shift (channel to 0 Hz) -> halfband /2 ... down to 256 kHz
 *   WFM:    FM discriminator at 256 kHz -> 15 kHz lowpass /8 -> 32 kHz -> de-emphasis
 *   others: lowpass /8 -> 32 kHz complex -> channel filter lo..hi -> AM / SSB / CW / NFM -> AGC
 * Audio comes out at RDSP_AUDIO_RATE (mono int16). rdsp_tune() and the waterfall calls
 * are safe from another thread than rdsp_process(). */
#ifndef DSP_H
#define DSP_H

#include <stdint.h>

#define RDSP_AUDIO_RATE 32000

typedef enum { RD_AM, RD_SAM, RD_LSB, RD_USB, RD_CW, RD_NFM, RD_WFM } rd_mode;

typedef struct rdsp rdsp;

rdsp *rdsp_create(int in_rate);              /* NULL if the rate is not 256k * 2^k */
void rdsp_destroy(rdsp *d);
int rdsp_in_rate(rdsp *d);

/* offset_hz: channel frequency relative to the tuner centre. lo/hi: passband edges in Hz
 * relative to the channel (as kiwi_tune: USB 300..2700, LSB -2700..-300, CW 250..750). */
void rdsp_tune(rdsp *d, double offset_hz, rd_mode mode, int lo, int hi);
void rdsp_set_deemph(rdsp *d, int usec);     /* WFM de-emphasis: 75 (Americas, PH) or 50 */

/* Processes n I/Q pairs (interleaved unsigned bytes). Writes up to max_out audio samples
 * to out and returns how many (about n * 32000 / in_rate). */
int rdsp_process(rdsp *d, const uint8_t *iq, int n, int16_t *out, int max_out);

/* FM stereo (WFM). want = 1: while a 19 kHz pilot is locked, rdsp_process writes
 * interleaved L,R frames (returns the number of int16 values, 2 per frame) and
 * rdsp_out_lr() says so for that call; otherwise mono as usual. */
void rdsp_set_stereo(rdsp *d, int want);
int rdsp_pilot(rdsp *d);   /* 1 = WFM and locked to a stereo pilot (the station is stereo) */
int rdsp_out_lr(rdsp *d);  /* the last rdsp_process call wrote L,R frames */

/* channel power in dBFS (0 = a full-scale carrier), smoothed */
float rdsp_level_db(rdsp *d);

/* Waterfall: nfft bins (power of two, 256..8192) covering -Fs/2..+Fs/2, lines per second. */
void rdsp_wf_config(rdsp *d, int nfft, double lines_per_sec);
/* Copies the newest line (dBFS per bin) into db; returns 1 if it is new since the last call. */
int rdsp_wf_get(rdsp *d, float *db, int nfft);

/* One averaged power spectrum (dBFS per bin, -Fs/2..+Fs/2) of raw u8 I/Q, for the swept
 * wide view: as many nfft blocks as fit in pairs are averaged. DC is removed first. */
void rdsp_spectrum(const uint8_t *iq, int pairs, int nfft, float *db);

#endif
