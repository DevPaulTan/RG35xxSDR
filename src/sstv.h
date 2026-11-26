/* SSTV (slow-scan TV) picture decoder working on demodulated USB audio.
 * Detects the VIS header and decodes Martin, Scottie, Robot and PD modes. */
#ifndef SSTV_H
#define SSTV_H

#include <stdint.h>

#define SSTV_MAX_W 800
#define SSTV_MAX_H 616

typedef struct sstv sstv;

typedef struct {
    int receiving;      /* 1 while a picture is coming in */
    char mode[16];      /* e.g. "MARTIN M1", "" before the first picture */
    int line, lines;    /* progress of the current / last picture */
    int w, h;           /* size of the current / last picture */
    float tone_hz;      /* recent audio tone (tuning aid), 0 when unknown */
    int image_gen;      /* increments when a new picture starts */
} sstv_status;

sstv *sstv_create(void);
void sstv_destroy(sstv *s);
void sstv_reset(sstv *s);               /* forget everything, wait for the next VIS */

/* Feeds mono audio (any thread). rate in Hz, about 12000 works best. */
void sstv_feed(sstv *s, const int16_t *x, int n, double rate);

void sstv_get_status(sstv *s, sstv_status *st);
/* Copies the picture (0x00RRGGBB) into dst, which must hold SSTV_MAX_W*SSTV_MAX_H. */
void sstv_copy_image(sstv *s, uint32_t *dst, int *w, int *h);
/* Returns 1 once each time a picture has been fully received. */
int sstv_take_finished(sstv *s);

/* Supported modes, for choosing one by hand. */
int sstv_mode_count(void);
const char *sstv_mode_name(int i);
/* Index of the mode last received (from its VIS header or started by hand), -1 if none. */
int sstv_last_mode(sstv *s);
/* Starts receiving a picture right now in mode i, without waiting for a VIS
 * header (for pictures already under way): the line timing is found from the
 * sync pulses. Lines arriving from now on fill the picture from the top. */
void sstv_start_now(sstv *s, int i);
/* Throws the picture away and waits for the next VIS header. */
void sstv_clear(sstv *s);

#endif
