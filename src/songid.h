/* Song recognition (Select + Y page): records the radio audio for a few seconds,
 * makes a Shazam-compatible audio fingerprint on the device and asks Shazam's
 * servers (the unofficial endpoint the Shazam app uses) what the song is. */
#ifndef SONGID_H
#define SONGID_H

#include <stddef.h>
#include <stdint.h>

enum { SID_IDLE, SID_LISTEN, SID_SEARCH, SID_DONE };

typedef struct {
    int found;          /* 1 = a song, 0 = no match / error */
    char err[128];      /* error (empty for a plain "no match") */
    char title[160], artist[160], album[160], year[16];
    char key[48];       /* details in songs/<key>.txt, cover in songs/<key>.jpg */
} songid_result;

#define SONGID_DIR "songs"

/* Details for a song found before details were saved (or saved without them):
 * looks it up in Apple's iTunes search (cover, album, genre, release date) in
 * the background and writes songs/<key>.txt + .jpg. key receives the new key.
 * Returns 0 if started. */
int songid_details_fetch(const char *title, const char *artist, char *key, size_t keylen);
/* 0 idle, 1 working, 2 done (files written), 3 failed */
int songid_details_state(void);

/* Direct Apple Music / Spotify links for a saved song (songs/<key>.links), looked
 * up in the background. isrc / apple may be "" (then found by title + artist).
 * Returns 0 if started. State: 0 idle, 1 working, 2 done. */
int songid_links_fetch(const char *key, const char *title, const char *artist, const char *isrc, const char *apple);
int songid_links_state(void);

#define SONGID_SECONDS 12

/* Starts listening (ignored while busy). */
void songid_start(void);
/* Stops a listen / search in progress (the answer is thrown away). */
void songid_cancel(void);
/* Radio audio, any rate, mono. Cheap when not listening. */
void songid_feed(const int16_t *s, int n, double rate);
/* SID_*; progress 0..1 while listening. */
int songid_state(double *progress);
/* After SID_DONE: copies the result and goes back to SID_IDLE. Returns 1 if there was one. */
int songid_take(songid_result *r);

/* Fingerprint only (for tests): 16 kHz mono samples -> base64 data URI (malloc'd). */
char *songid_signature_uri(const int16_t *s, int n);

#endif
