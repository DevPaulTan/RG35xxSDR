#ifndef COVER_H
#define COVER_H

#include <stdint.h>

/* Loads a JPEG / PNG as a size x size square (centre crop). 0 = ok. */
int cover_load(const char *path, int size, uint32_t *out);

#endif
