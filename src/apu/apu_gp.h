/*
 * The GP effects runtime (apu_gp.c): what the APU's other files call.
 */
#ifndef APU_GP_H
#define APU_GP_H

#include <stdint.h>
#include "apu_state.h"
#include "apu_gp_chain.h"

/* The GP as DirectSound's program leaves it at boot: memory clear, no chain.
 * Called for a new APU instance and when GPRST puts the GP in reset. */
void apu_gp_reset(void);

/* The doorbell is set: read the command block from GP scratch and load the
 * effects code (bit 0) and state (bit 1), as DirectSound's program does. */
void apu_gp_command(MCPXAPUState *d);

/* One frame: put the mixbins in GP memory and call the chain. Returns 1 if
 * it ran; mixbins 0-5 then hold its outputs and the rest are zero. Returns
 * 0, with mixbins untouched, when no chain is loaded or the chain failed. */
int apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);

/* GP Y memory as the CPU sees it, at GP + $6000 (byte offset into it). */
uint32_t apu_gp_y_read(uint32_t off);
void apu_gp_y_write(uint32_t off, uint32_t val);

/* For tests: the GP's state, and the chain loaded now (NULL if none). */
const dsp_t *apu_gp_state(void);
const apu_gp_chain *apu_gp_current(void);

#endif
