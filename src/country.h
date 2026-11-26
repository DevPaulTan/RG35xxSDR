/* Offline country lookup from GPS position (Natural Earth borders in countries.bin). */
#ifndef COUNTRY_H
#define COUNTRY_H

/* Returns the country name for a position, "" if unknown. Loads countries.bin
 * from the current directory on first use; thread-safe. */
const char *country_at(double lat, double lon);

#include <stdint.h>
/* The border outlines themselves (for the world map): countries, their rings,
 * and a ring's points as lon,lat pairs in degrees * 100. */
int country_count(void);
int country_rings(int c);
const int16_t *country_ring(int c, int r, int *n);

/* Time zone ("Europe/Rome") at a position, from tzmap.bin (made by
 * tools/make_tzmap.py from timezone-boundary-builder). "" if unknown. */
const char *tz_at(double lat, double lon);

#endif
