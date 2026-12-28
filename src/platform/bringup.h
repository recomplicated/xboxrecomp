/*
 * RECOMP_BRINGUP: what a title does with the kernel, memory, the GPU and
 * sound, for whoever brings it up. 1 reports every 10 s, 100 or more every so
 * many milliseconds. Every routine log line is behind it: a line printed
 * without it says that something went wrong, or once how the run is set up.
 */
#ifndef XBOX_BRINGUP_H
#define XBOX_BRINGUP_H

#include <stdlib.h>

/* The report's interval; 0: off. */
static inline int xbox_BringupMs(void)
{
    static int ms = -1;

    if (ms < 0) {
        const char *e = getenv("RECOMP_BRINGUP");
        int n = e ? atoi(e) : 0;

        ms = n <= 0 ? 0 : n < 100 ? 10000 : n;
    }
    return ms;
}

#endif
