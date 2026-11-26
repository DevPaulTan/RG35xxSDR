/* Album covers (song recognition details): JPEG / PNG file -> size x size ARGB,
 * centre-cropped and area-averaged. stb_image (public domain). */
#include "cover.h"

#include <stdlib.h>

#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

int cover_load(const char *path, int size, uint32_t *out)
{
    int w, h, ch;
    unsigned char *rgb = stbi_load(path, &w, &h, &ch, 3);
    if (!rgb) return -1;
    int side = w < h ? w : h, ox = (w - side) / 2, oy = (h - side) / 2;
    for (int y = 0; y < size; y++) {
        int y0 = oy + y * side / size, y1 = oy + (y + 1) * side / size;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < size; x++) {
            int x0 = ox + x * side / size, x1 = ox + (x + 1) * side / size;
            if (x1 <= x0) x1 = x0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++)
                for (int xx = x0; xx < x1; xx++) {
                    const unsigned char *p = rgb + ((size_t)yy * w + xx) * 3;
                    r += p[0]; g += p[1]; b += p[2]; n++;
                }
            out[y * size + x] = 0xFF000000u | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    }
    stbi_image_free(rgb);
    return 0;
}
