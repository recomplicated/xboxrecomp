/* With no effects chain loaded, mcpx_apu_dsp_frame mixes down every bin the
 * guest routed to, not the first two: a title's positional voices on send
 * bins 6-10 are heard.
 *
 * Run with: ctest --test-dir <build> */
#include "apu_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

/* Send bins a title's positional voices use. 6 and 8 are even (left), 7 and
 * 9 odd (right), so a mixdown that keeps the guest's stereo pairing puts
 * signal on both channels. */
#define EFFECT_BIN_LO 6
#define EFFECT_BIN_HI 10

int main(void)
{
    /* Zeroed is deliberately enough: ram_ptr NULL makes dsp_ack_frame return
     * before it touches guest memory, and monitor.point 0 is MON_AC97, which
     * is not MON_VP, so the mixdown runs. */
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, b, nonzero_left = 0, nonzero_right = 0;

    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    /* Signal ONLY above bin 1. Bins 0 and 1 stay silent, so anything that
     * arrives can only have come from the wider mixdown. */
    for (b = EFFECT_BIN_LO; b <= EFFECT_BIN_HI; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            mixbins[b][i] = 0.5f;

    mcpx_apu_dsp_frame(d, mixbins);

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        if (d->monitor.frame_buf[i][0]) nonzero_left = 1;
        if (d->monitor.frame_buf[i][1]) nonzero_right = 1;
    }

    if (!nonzero_left || !nonzero_right) {
        fprintf(stderr,
                "FAIL: signal in bins %d..%d did not reach the frame "
                "buffer (left=%d right=%d). Every voice a title sends there "
                "is being discarded.\n",
                EFFECT_BIN_LO, EFFECT_BIN_HI, nonzero_left, nonzero_right);
        free(d);
        return 1;
    }
    puts("PASS: bins above 1 reach the output on both channels.");

    free(d);
    return 0;
}
