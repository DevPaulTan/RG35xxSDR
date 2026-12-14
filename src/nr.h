/* Noise filter (noise reduction) for the audio you hear.
 *
 * Spectral noise reduction: the audio is cut into short overlapping frames,
 * each frame is turned into frequencies (FFT), the steady background noise is
 * learned per frequency, and frequencies that are mostly noise are turned down.
 * Voices, music and CW tones rise above the learned noise and are kept.
 * Works on any receiver and mode (voice, AM music, CW); adds about 40 ms of delay. */
#ifndef NR_H
#define NR_H

#include <stdint.h>

#define NR_LEVELS 6 /* 0 = off, 1 (light) .. 5 (strong) */

typedef struct nr nr;

nr *nr_new(void);
void nr_free(nr *z);
/* Filters n samples in place at the given sample rate with level 0..NR_LEVELS-1.
 * Level 0 passes the audio through untouched (and resets the filter). */
void nr_process(nr *z, int16_t *s, int n, double rate, int level);
/* Forget the learned noise (e.g. after tuning to another frequency). */
void nr_reset(nr *z);
/* Short description of a level for messages, e.g. "medium". */
const char *nr_level_name(int level);

#endif
