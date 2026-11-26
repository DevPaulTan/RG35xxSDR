/* Song recognition test on the PC: feeds a 16-bit PCM WAV (any rate, mono or
 * stereo) through songid.c exactly like the radio audio and prints the answer.
 *   build/pc/songid_test song.wav [start_seconds]
 */
#include "../src/songid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s file.wav [start_s]\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    unsigned char h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { fprintf(stderr, "not a WAV\n"); return 1; }
    int ch = 1, rate = 16000, bits = 16;
    long datalen = 0;
    for (;;) {
        unsigned char c[8];
        if (fread(c, 1, 8, f) != 8) { fprintf(stderr, "no data chunk\n"); return 1; }
        long len = c[4] | c[5] << 8 | c[6] << 16 | (long)c[7] << 24;
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char fm[64];
            long r = len < 64 ? len : 64;
            if (fread(fm, 1, (size_t)r, f) != (size_t)r) return 1;
            if (len > r) fseek(f, len - r, SEEK_CUR);
            ch = fm[2] | fm[3] << 8;
            rate = fm[4] | fm[5] << 8 | fm[6] << 16 | fm[7] << 24;
            bits = fm[14] | fm[15] << 8;
        } else if (!memcmp(c, "data", 4)) { datalen = len; break; }
        else fseek(f, len + (len & 1), SEEK_CUR);
    }
    if (bits != 16) { fprintf(stderr, "need 16-bit PCM\n"); return 1; }
    double start = argc > 2 ? atof(argv[2]) : 0;
    fseek(f, (long)(start * rate) * ch * 2, SEEK_CUR);
    (void)datalen;
    printf("%s: %d Hz, %d ch, from %.1f s\n", argv[1], rate, ch, start);
    songid_start();
    int16_t in[4096 * 2], mono[4096];
    while (songid_state(NULL) == SID_LISTEN) {
        size_t got = fread(in, (size_t)(2 * ch), 4096, f);
        if (!got) { fprintf(stderr, "file too short\n"); return 1; }
        for (size_t i = 0; i < got; i++) mono[i] = ch == 2 ? (int16_t)((in[2 * i] + in[2 * i + 1]) / 2) : in[i];
        songid_feed(mono, (int)got, rate);
    }
    fclose(f);
    songid_result r;
    while (!songid_take(&r)) usleep(100000);
    if (r.found) printf("FOUND: %s - %s  [%s] %s\n", r.title, r.artist, r.album, r.year);
    else printf("NOT FOUND: %s\n", r.err[0] ? r.err : "no match");
    return r.found ? 0 : 3;
}
