/* Offline SSTV decoder test: feeds a raw 16-bit audio file to the decoder in
 * small chunks (like the network does) and writes the picture as a PPM.
 * Usage: sstv_test in.raw out.ppm rate_reported [start_sec mode_index]
 * With start_sec, the picture is started by hand at that point (as "Start
 * receiving now" does), e.g. to test joining a picture already under way. */
#include <stdio.h>
#include <stdlib.h>
#include "../src/sstv.h"

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    double rate = atof(argv[3]);
    sstv *s = sstv_create();
    short buf[512];
    size_t n;
    int finished = 0;
    long fed = 0, start_at = argc >= 6 ? (long)(atof(argv[4]) * rate) : -1;
    while ((n = fread(buf, 2, 512, f)) > 0) {
        sstv_feed(s, buf, (int)n, rate);
        fed += (long)n;
        if (start_at >= 0 && fed >= start_at) {
            sstv_start_now(s, atoi(argv[5]));
            printf("started by hand at %.1f s as %s\n", fed / rate, sstv_mode_name(atoi(argv[5])));
            start_at = -1;
        }
        if (sstv_take_finished(s)) finished = 1;
    }
    fclose(f);
    sstv_status st;
    sstv_get_status(s, &st);
    printf("mode='%s' lines=%d/%d size=%dx%d finished=%d\n", st.mode, st.line, st.lines, st.w, st.h, finished);
    static uint32_t img[SSTV_MAX_W * SSTV_MAX_H];
    int w, h;
    sstv_copy_image(s, img, &w, &h);
    if (w <= 0) return 1;
    FILE *o = fopen(argv[2], "wb");
    fprintf(o, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = img[y * SSTV_MAX_W + x];
            unsigned char c[3] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p };
            fwrite(c, 1, 3, o);
        }
    fclose(o);
    sstv_destroy(s);
    return finished ? 0 : 1;
}
