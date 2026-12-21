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

/* One frame: put the mixbins in GP memory and call the chain. Returns 1 when
 * a chain is loaded: mixbins 0-5 then hold its outputs and the rest are
 * zero, or, with the A/B switch off, the mixbins are as they came in, which
 * is what DirectSound's empty chain leaves. Returns 0, with mixbins
 * untouched, when no chain is loaded or it failed. */
int apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);

/* GP Y memory as the CPU sees it, at GP + $6000 (byte offset into it). */
uint32_t apu_gp_y_read(uint32_t off);
void apu_gp_y_write(uint32_t off, uint32_t val);

/* The A/B switch (the menu's Audio and DSP tabs): 1 the effects are heard, 0 they
 * are bypassed (the chain still runs, so the switch is instant and its
 * delay lines stay current). Any thread. */
int xbox_AudioEffects(void);
void xbox_AudioEffectsSet(int on);

/* The menu's DSP tab: what the effects are and do. Any thread; a value
 * may be a frame old or mix two frames. */
typedef struct XboxAudioFx {
    uint32_t at, words;         /* its state: X address and length */
    uint32_t delay_bytes;       /* its delay lines' scratch (state word 1) */
    uint32_t flags;             /* state word 4 */
    int ins, outs;
    int in[8], out[8];          /* mixbins it reads and writes */
    int changed;                /* state words unlike the first upload's */
    int updates;                /* state uploads that reached it */
} XboxAudioFx;

/* The loaded chain's name, or NULL (none loaded, or none matched). */
const char *xbox_AudioFxChain(void);
/* Effects described for the loaded chain (0 if the generator gave none). */
int xbox_AudioFxCount(void);
int xbox_AudioFxGet(int k, XboxAudioFx *fx);
/* Up to max of effect k's state words now, and which differ from the first
 * upload (changed[i] nonzero; may be NULL). Returns the count copied. */
int xbox_AudioFxState(int k, uint32_t *words, uint8_t *changed, int max);
/* State uploads since the code load, and milliseconds since the last one
 * (-1 if none). */
int xbox_AudioFxUpdates(int64_t *ms_ago);
/* Each mixbin's level over the last half second, in dB below full scale:
 * what the voices sent to it, and what it holds after the effects. Bins 0-5
 * are the speakers: 5.1 hears them as they are, stereo folded. */
void xbox_AudioFxLevels(float in_db[32], float out_db[32]);
/* Channels the device gets (6 or 2), and the stereo output's left and right
 * level over the last half second (apu_dsp.c). */
int xbox_AudioOutput(float stereo_db[2]);

/* For tests: the GP's state, and the chain loaded now (NULL if none). */
const dsp_t *apu_gp_state(void);
const apu_gp_chain *apu_gp_current(void);

#endif
