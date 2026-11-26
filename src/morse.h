/* Morse (CW) decoder: finds the strongest tone in the audio, keys on it and
 * turns the timing into text. Speed (WPM) and tone pitch adapt by themselves. */
#ifndef MORSE_H
#define MORSE_H

#include <stdint.h>

typedef struct morse morse;

typedef struct {
    float pitch_hz;   /* tone being followed (interpolated, ~10 Hz accuracy) */
    float wpm;        /* estimated speed */
    float snr_db;     /* tone vs. noise floor */
    int key;          /* 1 = tone on right now */
    int locked;       /* 1 = tone strong enough to decode */
} morse_status;

morse *morse_create(void);
void morse_reset(morse *m); /* clears text and timing */

/* Limits the tones the decoder looks at (Hz, within 300..1200). In CW mode the
 * signal is always near the 500 Hz pitch, so 300..750 keeps it off noise outside
 * the filter. Default: everything. */
void morse_set_range(morse *m, float lo_hz, float hi_hz);

/* Settings (kept across morse_reset). */
enum { MORSE_SENS_LOW, MORSE_SENS_NORMAL, MORSE_SENS_HIGH };
/* LOW prints only clear signals (little junk from noise), HIGH tries harder on
 * weak signals but prints more stray letters. */
void morse_set_sensitivity(morse *m, int level);
/* 0 = follow the sender's speed automatically, else a fixed speed in WPM. */
void morse_set_wpm(morse *m, int wpm);
/* 1 = learn the sender's letter / word spacing, 0 = by the book (5 dots). */
void morse_set_auto_spacing(morse *m, int on);
/* Clears the decoded text only (speed and tone stay learned). */
void morse_clear_text(morse *m);

/* Audio from the radio (any thread). */
void morse_feed(morse *m, const int16_t *s, int n, double rate);

void morse_get_status(morse *m, morse_status *st);

/* Copies the decoded text (oldest first, NUL-terminated); returns its length. */
int morse_get_text(morse *m, char *out, int n);

#endif
