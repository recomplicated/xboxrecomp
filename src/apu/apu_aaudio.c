/**
 * AAudio Output Backend (Android)
 *
 * The xa2_* contract of apu_xaudio2.h: the APU frame thread hands over one EP
 * period (256 stereo frames) at a time into a ring, and the device's callback
 * takes what it needs, with silence for what is missing. The ring's depth
 * paces the frame thread (xa2_queued_samples).
 *
 * A headless run (RECOMP_HEADLESS=1) opens no device: apu_core then paces by
 * the clock.
 */
#if defined(__ANDROID__)

#include <aaudio/AAudio.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "apu_xaudio2.h"
#include "apu_stats.h"
#include "platform/host_log.h"

#define RATE        48000
#define CHANNELS    2
#define RING        16384u      /* frames, a power of two */
#define BUF_DEFAULT 512         /* the pacing marks, as apu_xaudio2.c's */
#define NUM_DEFAULT 4

static AAudioStream *g_stream;
static float g_ring[RING * CHANNELS];
static uint64_t g_put, g_got;   /* frames ever: the frame thread's, the callback's */
static int g_buf = BUF_DEFAULT, g_num = NUM_DEFAULT;
static int g_active, g_primed, g_dry, g_lost;
static unsigned g_underruns;
static int64_t g_said_ms;
static float g_volume = 1.0f;

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v = e && *e ? atoi(e) : def;

    return v < lo ? lo : v > hi ? hi : v;
}

static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static aaudio_data_callback_result_t pull(AAudioStream *s, void *user, void *data, int32_t frames)
{
    float *out = (float *)data;
    uint64_t got = g_got, put = __atomic_load_n(&g_put, __ATOMIC_ACQUIRE);
    int32_t n = put - got < (uint64_t)frames ? (int32_t)(put - got) : frames, i;

    (void)s; (void)user;
    /* Nothing until the pacer's low mark is reached once (xa2_submit_samples). */
    if (!__atomic_load_n(&g_primed, __ATOMIC_ACQUIRE))
        n = 0;
    for (i = 0; i < n * CHANNELS; i++)
        out[i] = g_ring[(got * CHANNELS + (uint64_t)i) % (RING * CHANNELS)] * g_volume;
    memset(out + n * CHANNELS, 0, (size_t)(frames - n) * CHANNELS * sizeof *out);
    __atomic_store_n(&g_got, got + (uint64_t)n, __ATOMIC_RELEASE);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

/* The device went (headphones out): another is opened by the next submit, as
 * a stream cannot be closed in its own callback. */
static void gone(AAudioStream *s, void *user, aaudio_result_t why)
{
    (void)s; (void)user;
    xbox_HostLog("[AAudio] the device is gone: %s\n", AAudio_convertResultToText(why));
    __atomic_store_n(&g_lost, 1, __ATOMIC_RELEASE);
}

static int open_stream(void)
{
    AAudioStreamBuilder *b;
    aaudio_result_t r = AAudio_createStreamBuilder(&b);

    if (r != AAUDIO_OK)
        return 0;
    AAudioStreamBuilder_setSampleRate(b, RATE);
    AAudioStreamBuilder_setChannelCount(b, CHANNELS);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setDataCallback(b, pull, NULL);
    AAudioStreamBuilder_setErrorCallback(b, gone, NULL);
    r = AAudioStreamBuilder_openStream(b, &g_stream);
    AAudioStreamBuilder_delete(b);
    if (r == AAUDIO_OK)
        r = AAudioStream_requestStart(g_stream);
    if (r != AAUDIO_OK) {
        xbox_HostLog("[AAudio] no device: %s\n", AAudio_convertResultToText(r));
        if (g_stream)
            AAudioStream_close(g_stream);
        g_stream = NULL;
        return 0;
    }
    return 1;
}

int xa2_init(void)
{
    const char *e = getenv("RECOMP_HEADLESS");

    if (g_active)
        return 1;
    if (e && *e && *e != '0')
        return 0;
    g_buf = env_int("RECOMP_AUDIO_BUF_SAMPLES", BUF_DEFAULT, 128, 4096);
    g_num = env_int("RECOMP_AUDIO_BUF_COUNT", NUM_DEFAULT, 2, 8);
    e = getenv("RECOMP_AUDIO_MUTE");
    g_volume = e && *e && *e != '0' ? 0.0f : 1.0f;
    g_put = g_got = 0;
    g_primed = g_dry = g_lost = 0;
    if (!open_stream())
        return 0;
    g_active = 1;
    xbox_HostLog("[AAudio] audio initialized (%d Hz stereo float, burst %d, %d x %d samples "
                 "queued at most)\n", RATE, AAudioStream_getFramesPerBurst(g_stream), g_num, g_buf);
    return 1;
}

void xa2_shutdown(void)
{
    if (!g_active)
        return;
    g_active = 0;
    if (g_stream) {
        AAudioStream_requestStop(g_stream);
        AAudioStream_close(g_stream);
        g_stream = NULL;
    }
    xbox_HostLog("[AAudio] shut down (%u underruns)\n", g_underruns);
}

int xa2_is_active(void) { return g_active; }
int xa2_output_51(void) { return 0; }       /* stereo only */
int xa2_channels(void) { return CHANNELS; }
int xa2_get_buffer_size(void) { return g_buf; }
int xa2_get_buffer_count(void) { return g_num; }
unsigned xa2_underruns(void) { return g_underruns; }
void xa2_expect_drain(void) { g_dry = 1; }

int xa2_submit_samples(const float *in, int num_samples)
{
    uint64_t put = g_put, i;
    int low, high;

    if (!g_active || num_samples <= 0)
        return 0;
    if (__atomic_load_n(&g_lost, __ATOMIC_ACQUIRE)) {
        if (g_stream)
            AAudioStream_close(g_stream);
        g_stream = NULL;
        g_lost = !open_stream();
    }
    if (put + (uint64_t)num_samples - __atomic_load_n(&g_got, __ATOMIC_ACQUIRE) > RING)
        return 0;
    for (i = 0; i < (uint64_t)num_samples * CHANNELS; i++)
        g_ring[(put * CHANNELS + i) % (RING * CHANNELS)] = apu_out_sample(in[i]);
    __atomic_store_n(&g_put, put + (uint64_t)num_samples, __ATOMIC_RELEASE);
    xa2_pacing_marks(g_buf, g_num, 256, &low, &high);
    if (!g_primed && g_put - g_got >= (uint64_t)low)
        __atomic_store_n(&g_primed, 1, __ATOMIC_RELEASE);
    return 1;
}

/* Also the underrun detector: a ring empty after the sound has started. */
int xa2_queued_samples(void)
{
    uint64_t queued = g_put - __atomic_load_n(&g_got, __ATOMIC_ACQUIRE);

    if (!g_active)
        return 0;
    if (queued || !g_primed) {
        g_dry = 0;
    } else if (!g_dry) {
        int64_t now = now_ms();

        g_dry = 1;
        g_underruns++;
        apu_stats_event(APU_ST_UNDERRUN, 0, 0);
        if (now - g_said_ms >= 1000) {
            g_said_ms = now;
            xbox_HostLog("[AAudio] underrun x%u\n", g_underruns);
        }
    }
    return (int)queued;
}

uint64_t xa2_samples_played(void)
{
    return g_active ? __atomic_load_n(&g_got, __ATOMIC_ACQUIRE) : 0;
}

#else
typedef int apu_aaudio_not_android;     /* ISO C wants something here */
#endif
