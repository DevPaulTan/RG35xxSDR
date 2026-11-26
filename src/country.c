#include "country.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int n; int16_t *pts; } ring; /* pts: lon,lat pairs, degrees*100 */
typedef struct {
    char name[25];
    int16_t minx, miny, maxx, maxy;
    int nrings;
    ring *rings;
} country;

static country *C;
static int NC;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static int rd16(FILE *f, int16_t *v)
{
    uint8_t b[2];
    if (fread(b, 1, 2, f) != 2) return -1;
    *v = (int16_t)(b[0] | (b[1] << 8));
    return 0;
}

static void load(void)
{
    FILE *f = fopen("countries.bin", "rb");
    if (!f) {
        fprintf(stderr, "country: countries.bin not found\n");
        return;
    }
    char magic[5];
    int16_t n16;
    if (fread(magic, 1, 5, f) != 5 || memcmp(magic, "CTRY1", 5) || rd16(f, &n16)) goto bad;
    int n = (uint16_t)n16;
    C = calloc((size_t)n, sizeof *C);
    for (int i = 0; i < n; i++) {
        country *c = &C[i];
        int nl = fgetc(f);
        if (nl < 0 || nl > 24 || fread(c->name, 1, (size_t)nl, f) != (size_t)nl) goto bad;
        c->name[nl] = 0;
        int16_t nr;
        if (rd16(f, &c->minx) || rd16(f, &c->miny) || rd16(f, &c->maxx) || rd16(f, &c->maxy) || rd16(f, &nr)) goto bad;
        c->nrings = (uint16_t)nr;
        c->rings = calloc((size_t)c->nrings, sizeof *c->rings);
        for (int r = 0; r < c->nrings; r++) {
            int16_t np;
            if (rd16(f, &np)) goto bad;
            ring *g = &c->rings[r];
            g->n = (uint16_t)np;
            g->pts = malloc((size_t)g->n * 4);
            for (int k = 0; k < g->n * 2; k++)
                if (rd16(f, &g->pts[k])) goto bad;
        }
        NC = i + 1;
    }
    fclose(f);
    fprintf(stderr, "country: %d countries loaded\n", NC);
    return;
bad:
    fprintf(stderr, "country: countries.bin is damaged (loaded %d)\n", NC);
    fclose(f);
}

static int inside(const country *c, int x, int y)
{
    int in = 0;
    for (int r = 0; r < c->nrings; r++) {
        const ring *g = &c->rings[r];
        for (int i = 0, j = g->n - 1; i < g->n; j = i++) {
            int xi = g->pts[2 * i], yi = g->pts[2 * i + 1];
            int xj = g->pts[2 * j], yj = g->pts[2 * j + 1];
            if ((yi > y) != (yj > y) && x < (double)(xj - xi) * (y - yi) / (double)(yj - yi) + xi) in = !in;
        }
    }
    return in;
}

int country_count(void)
{
    pthread_once(&once, load);
    return NC;
}

int country_rings(int c) { return c >= 0 && c < NC ? C[c].nrings : 0; }

const int16_t *country_ring(int c, int r, int *n)
{
    if (c < 0 || c >= NC || r < 0 || r >= C[c].nrings) { *n = 0; return NULL; }
    *n = C[c].rings[r].n;
    return C[c].rings[r].pts;
}

const char *country_at(double lat, double lon)
{
    pthread_once(&once, load);
    if (!NC) return "";
    int x = (int)(lon * 100 + (lon < 0 ? -0.5 : 0.5)), y = (int)(lat * 100 + (lat < 0 ? -0.5 : 0.5));
    for (int i = 0; i < NC; i++) {
        const country *c = &C[i];
        if (x < c->minx || x > c->maxx || y < c->miny || y > c->maxy) continue;
        if (inside(c, x, y)) return c->name;
    }
    /* Not on land at this resolution (coast, small island): take the nearest
     * border point within about 1 degree. */
    const int R = 100;
    long best = (long)R * R;
    const char *name = "";
    for (int i = 0; i < NC; i++) {
        const country *c = &C[i];
        if (x < c->minx - R || x > c->maxx + R || y < c->miny - R || y > c->maxy + R) continue;
        for (int r = 0; r < c->nrings; r++)
            for (int k = 0; k < c->rings[r].n; k++) {
                long dx = c->rings[r].pts[2 * k] - x, dy = c->rings[r].pts[2 * k + 1] - y;
                long d = dx * dx + dy * dy;
                if (d < best) { best = d; name = c->name; }
            }
    }
    return name;
}

/* ---- time zones (tzmap.bin) ---- */

static char **tz_names;
static int tz_n, tz_w, tz_h;
static uint16_t **tz_rows; /* per row: runs * (length, zone+1) */
static int *tz_nruns;
static pthread_once_t tz_once = PTHREAD_ONCE_INIT;

static void tz_load(void)
{
    FILE *f = fopen("tzmap.bin", "rb");
    if (!f) { fprintf(stderr, "tz: tzmap.bin not found\n"); return; }
    char magic[5];
    int16_t w, h, n;
    if (fread(magic, 1, 5, f) != 5 || memcmp(magic, "TZMP1", 5) || rd16(f, &w) || rd16(f, &h) || rd16(f, &n)) goto bad;
    tz_w = (uint16_t)w;
    tz_h = (uint16_t)h;
    int nz = (uint16_t)n;
    tz_names = calloc((size_t)nz, sizeof *tz_names);
    for (int i = 0; i < nz; i++) {
        int l = fgetc(f);
        if (l < 0) goto bad;
        tz_names[i] = calloc(1, (size_t)l + 1);
        if (fread(tz_names[i], 1, (size_t)l, f) != (size_t)l) goto bad;
    }
    tz_rows = calloc((size_t)tz_h, sizeof *tz_rows);
    tz_nruns = calloc((size_t)tz_h, sizeof *tz_nruns);
    for (int y = 0; y < tz_h; y++) {
        int16_t nr;
        if (rd16(f, &nr)) goto bad;
        tz_nruns[y] = (uint16_t)nr;
        tz_rows[y] = malloc((size_t)tz_nruns[y] * 4);
        for (int k = 0; k < tz_nruns[y] * 2; k++) {
            int16_t v;
            if (rd16(f, &v)) goto bad;
            tz_rows[y][k] = (uint16_t)v;
        }
    }
    tz_n = nz;
    fclose(f);
    fprintf(stderr, "tz: %d time zones loaded\n", tz_n);
    return;
bad:
    fprintf(stderr, "tz: tzmap.bin is damaged\n");
    tz_n = 0;
    fclose(f);
}

const char *tz_at(double lat, double lon)
{
    pthread_once(&tz_once, tz_load);
    if (!tz_n) return "";
    int x = (int)((lon + 180.0) * tz_w / 360.0), y = (int)((90.0 - lat) * tz_h / 180.0);
    if (x < 0) x = 0;
    if (x >= tz_w) x = tz_w - 1;
    if (y < 0) y = 0;
    if (y >= tz_h) y = tz_h - 1;
    int s = 0;
    for (int i = 0; i < tz_nruns[y]; i++) {
        s += tz_rows[y][2 * i];
        if (x < s) {
            int z = tz_rows[y][2 * i + 1];
            return z > 0 && z <= tz_n ? tz_names[z - 1] : "";
        }
    }
    return "";
}
