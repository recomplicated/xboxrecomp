/*
 * RECOMP_GPU_BRINGUP: what a title does with the GPU, for whoever brings it up.
 * 1 reports every 10 s, 100 or more every so many milliseconds. The device
 * (nv2a_device.c), the walk (nv2a_pb_walk.c) and the executor (nv2a_pb_exec.c)
 * each add their lines; without the switch none of them is counted for.
 */
#ifndef NV2A_BRINGUP_H
#define NV2A_BRINGUP_H

#include <stdlib.h>

/* The report's interval; 0: off. */
static inline int nv2a_bringup_ms(void)
{
    static int ms = -1;

    if (ms < 0) {
        const char *e = getenv("RECOMP_GPU_BRINGUP");
        int n = e ? atoi(e) : 0;

        ms = n <= 0 ? 0 : n < 100 ? 10000 : n;
    }
    return ms;
}

#endif
