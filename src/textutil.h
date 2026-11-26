/* Text helpers for the ASCII-only screen font. */
#ifndef TEXTUTIL_H
#define TEXTUTIL_H

/* Rewrites UTF-8 text in place as plain ASCII: accented Latin letters become
 * their base letter (n for ñ, e for é, ...); other non-ASCII characters
 * become '?'. The result is never longer than the input. */
static inline void ascii_fold(char *s)
{
    /* base letters for U+00C0..U+00FF and U+0100..U+017F */
    static const char l1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    static const char la[] = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLl"
                             "NnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    unsigned char *r = (unsigned char *)s, *w = r;
    while (*r) {
        unsigned c = *r;
        if (c < 0x80) { *w++ = *r++; continue; }
        unsigned cp = 0;
        int len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (len == 2 && (r[1] & 0xC0) == 0x80) cp = ((c & 0x1F) << 6) | (r[1] & 0x3F);
        for (int i = 0; i < len && *r; i++) r++;
        if (cp >= 0xC0 && cp <= 0xFF) *w++ = (unsigned char)l1[cp - 0xC0];
        else if (cp >= 0x100 && cp <= 0x17F) *w++ = (unsigned char)la[cp - 0x100];
        else *w++ = '?';
    }
    *w = 0;
}

#endif
