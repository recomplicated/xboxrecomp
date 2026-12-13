/* Mixbin capture (RECOMP_APU_MIXBIN_CAPTURE=<file>, off by default): every
 * frame's 32 mixbins as the VP leaves them, before the effects use them,
 * written to a file by a background thread. tools/apu/mixcap_render.py turns
 * chosen bins, or a mixdown of them, into a WAV.
 * RECOMP_APU_MIXBIN_CAPTURE_SECS=N stops after N seconds of audio.
 *
 * File: a 32-byte header ("XRMIXCAP", u32 version 1, bins 32, samples per
 * frame 32, rate 48000, two zero words), then per frame a u32 frame number
 * and 32 x 32 float32 (bin-major). A frame number that skips means frames
 * were dropped because the writer fell behind; the log says how many. */
#ifndef APU_MIXCAP_H
#define APU_MIXCAP_H

/* frame thread, once per 32-sample frame, before the effects and the mixdown */
void apu_mixcap_frame(const float mixbins[32][32]);

#endif
