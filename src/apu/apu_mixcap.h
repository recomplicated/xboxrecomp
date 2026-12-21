/* Mixbin capture (RECOMP_APU_MIXBIN_CAPTURE=<file>, off by default): every
 * frame's 32 mixbins as the VP leaves them, before the effects use them,
 * written to a file by a background thread. tools/apu/mixcap_render.py turns
 * chosen bins, or a mixdown of them, into a WAV.
 * RECOMP_APU_MIXBIN_CAPTURE_SECS=N stops after N seconds of audio.
 * RECOMP_APU_MIXBIN_CAPTURE_POINT=after takes them after the effects instead:
 * bins 0-5 are then the speakers.
 *
 * File: a 32-byte header ("XRMIXCAP", u32 version 1, bins 32, samples per
 * frame 32, rate 48000, two zero words), then per frame a u32 frame number
 * and 32 x 32 float32 (bin-major). A frame number that skips means frames
 * were dropped because the writer fell behind; the log says how many.
 *
 * A capture from before the effects also writes <file>.fx, what the title
 * sent its effects, to run them again offline: records of u32 frame number
 * (applied before that frame), kind, X address, count, then count words. */
#ifndef APU_MIXCAP_H
#define APU_MIXCAP_H

#include <stdint.h>

/* frame thread, twice per 32-sample frame: before the effects (after = 0) and
 * after them (1) */
void apu_mixcap_frame(const float mixbins[32][32], int after);

/* Frame thread: the effects unloaded (GP reset), code loaded at P:$171, or
 * state words written at X:at. */
enum { MIXCAP_FX_RESET, MIXCAP_FX_CODE, MIXCAP_FX_STATE };
void apu_mixcap_fx(uint32_t kind, uint32_t at, const uint32_t *words, uint32_t n);

#endif
