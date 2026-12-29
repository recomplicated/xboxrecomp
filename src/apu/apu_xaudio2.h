/**
 * XAudio2 Audio Output Backend
 */
#ifndef APU_XAUDIO2_H
#define APU_XAUDIO2_H

#include <stdint.h>

/* The device backend behind these functions: XAudio2 on Windows
 * (apu_xaudio2.c), AAudio on Android (apu_aaudio.c), SDL2 on other POSIX
 * hosts (apu_sdl2.c). Same contract. */
#if defined(_WIN32)
#define XA2_BACKEND_NAME "XAudio2"
#elif defined(__ANDROID__)
#define XA2_BACKEND_NAME "AAudio"
#else
#define XA2_BACKEND_NAME "SDL2"
#endif

/* Initialize the device backend. Returns 1 on success, 0 on failure. */
int xa2_init(void);

/* Shut down XAudio2 and release all resources. */
void xa2_shutdown(void);

/* Returns 1 if XAudio2 is active. */
int xa2_is_active(void);

/* Whether the player chose 5.1 (settings.ini's [sound] output, or
 * RECOMP_AUDIO_OUTPUT: stereo, the default, or 5.1). One choice for what the
 * title is told (XC_AUDIO, kernel_xbox.c) and what the device gets. Always 0
 * where the backend is stereo only (SDL2). */
int xa2_output_51(void);

/* Channels per sample the device was opened with: 6 for 5.1 (FL FR C LFE
 * BL BR, the EP's order), or 2 for stereo. Fixed from xa2_init to
 * xa2_shutdown. */
int xa2_channels(void);

/* Submit interleaved float samples (1.0 = full scale, may exceed it),
 * xa2_channels() values each. Returns 1 if accepted. */
int xa2_submit_samples(const float *samples, int num_samples);

/* An output sample as the device gets it: a NaN (a broken effects
 * program) silent, anything else limited to +-8 (+18 dBFS), so a bad value
 * cannot blow up the host's mix. Above 1.0 is kept for the host. */
static inline float apu_out_sample(float v)
{
    if (v != v) return 0.0f;
    if (v > 8.0f) return 8.0f;
    if (v < -8.0f) return -8.0f;
    return v;
}

/* The same sample in 16 bits, clipped at full scale, for the outputs that
 * take 16-bit PCM (the WAV dump, the meters, waveOut, SDL2). */
static inline int16_t apu_out_pcm16(float v)
{
    if (v != v) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)(v * 32767.0f);
}

/* Get the preferred buffer size in samples. */
int xa2_get_buffer_size(void);

/* Number of device buffers the voice may hold. */
int xa2_get_buffer_count(void);

/* Samples handed over and not yet played (queued buffers plus the partly
 * filled one). Also counts underruns: see xa2_underruns. */
int xa2_queued_samples(void);

/* The queue is about to drain on purpose (the frame thread is pausing):
 * the dry spell that follows is not an underrun. */
void xa2_expect_drain(void);

/* Pacing marks in samples for count buffers of buf_samples, fed one period
 * (period samples) at a time. A period is submitted only while queued <
 * high, so high is capped where that period could fill a buffer the voice
 * has no slot for: queued + period must stay below (count + 1) buffers
 * (count on the voice, one staging). Exact in samples, so buffer sizes that
 * are not multiples of the period work too. low is half of high. */
static inline void xa2_pacing_marks(int buf_samples, int count, int period,
                                    int *low, int *high)
{
    int h = buf_samples * count;
    int cap = buf_samples * (count + 1) - period;
    if (h > cap) h = cap;
    if (h < 1) h = 1;
    *high = h;
    *low = h / 2;
}

/* Times the voice ran dry after audio started ([XA2] underrun x%u). */
unsigned xa2_underruns(void);

/* Samples the device has consumed since init: XAudio2's SamplesPlayed, or
 * on SDL2 everything queued minus what is still queued. Read against the
 * wall clock this is the host-side starvation measure: while the device
 * plays, it advances 48000 a second; whatever it falls behind is silence
 * the device inserted (an underrun the WAV tap, which records submissions,
 * cannot see). */
uint64_t xa2_samples_played(void);

#endif /* APU_XAUDIO2_H */
