/* Seconds from a clock that never jumps (CLOCK_MONOTONIC). Use it for timeouts
 * and intervals: time(NULL) jumps when the device clock is set (the app sets the
 * RG35XX's clock from the internet at start, often by years), which would make
 * every running timeout expire at once. */
#ifndef MONO_H
#define MONO_H

#include <time.h>

static inline time_t mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

#endif
