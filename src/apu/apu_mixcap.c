/* Mixbin capture. See apu_mixcap.h. */
#include "apu_mixcap.h"
#include "platform/host_log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static SRWLOCK s_io = SRWLOCK_INIT;
#define IO_LOCK()   AcquireSRWLockExclusive(&s_io)
#define IO_UNLOCK() ReleaseSRWLockExclusive(&s_io)
#define LOAD(p)     InterlockedCompareExchange((volatile LONG *)(p), 0, 0)
#define STORE(p, v) InterlockedExchange((volatile LONG *)(p), (LONG)(v))
static void nap(void) { Sleep(5); }
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t s_io = PTHREAD_MUTEX_INITIALIZER;
#define IO_LOCK()   pthread_mutex_lock(&s_io)
#define IO_UNLOCK() pthread_mutex_unlock(&s_io)
#define LOAD(p)     __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
static void nap(void)
{
    struct timespec ts = { 0, 5000000 };
    nanosleep(&ts, NULL);
}
#endif

#define BINS   32
#define FRAME  32
#define RING   4096                     /* frames, 2.7 s of audio, 16 MB */

typedef struct {
    uint32_t seq;
    float    bins[BINS][FRAME];
} cap_frame;

static int s_state = -1;                /* -1 unread, 0 off, 1 capturing, 2 done */
static FILE *s_fp;
static FILE *s_fx;                      /* the effects commands, <file>.fx */
static cap_frame *s_ring;
static volatile uint32_t s_wr, s_rd;    /* frames produced / written */
static int s_after;                     /* capture after the effects */
static uint32_t s_seq, s_cap, s_dropped;

/* Writes what the ring holds. Writer thread, or atexit once it stops. */
static void drain(void)
{
    uint32_t rd, wr;

    IO_LOCK();
    rd = (uint32_t)LOAD(&s_rd);
    wr = (uint32_t)LOAD(&s_wr);
    while (s_fp && rd != wr) {
        uint32_t at = rd % RING;
        uint32_t n = wr - rd;
        if (n > RING - at)
            n = RING - at;
        fwrite(&s_ring[at], sizeof(cap_frame), n, s_fp);
        rd += n;
        STORE(&s_rd, rd);
    }
    IO_UNLOCK();
}

static void close_file(void)
{
    drain();
    IO_LOCK();
    if (s_fp) {
        fclose(s_fp);
        s_fp = NULL;
        if (s_fx)
            fclose(s_fx);
        s_fx = NULL;
        xbox_HostLog("[APU] mixbin capture closed: %u frames, %u dropped\n",
                     s_seq, s_dropped);
    }
    IO_UNLOCK();
}

#if defined(_WIN32)
static DWORD WINAPI writer(LPVOID arg)
#else
static void *writer(void *arg)
#endif
{
    (void)arg;
    while (s_fp) {
        drain();
        nap();
    }
    return 0;
}

static void open_capture(void)
{
    const char *path = getenv("RECOMP_APU_MIXBIN_CAPTURE");
    const char *secs = getenv("RECOMP_APU_MIXBIN_CAPTURE_SECS");
    const char *point = getenv("RECOMP_APU_MIXBIN_CAPTURE_POINT");
    uint32_t hdr[8] = { 0 };

    s_state = 0;
    s_after = point && strcmp(point, "after") == 0;
    if (!path || !*path)
        return;
    s_ring = (cap_frame *)malloc(sizeof(cap_frame) * RING);
    s_fp = s_ring ? fopen(path, "wb") : NULL;
    if (!s_fp) {
        xbox_HostLog("[APU] mixbin capture: cannot open %s\n", path);
        return;
    }
    memcpy(hdr, "XRMIXCAP", 8);
    hdr[2] = 1;
    hdr[3] = BINS;
    hdr[4] = FRAME;
    hdr[5] = 48000;
    fwrite(hdr, sizeof(hdr), 1, s_fp);
    if (!s_after) {
        char fx[1024];
        snprintf(fx, sizeof fx, "%s.fx", path);
        s_fx = fopen(fx, "wb");
        if (!s_fx)
            xbox_HostLog("[APU] mixbin capture: cannot open %s\n", fx);
    }
    s_cap = secs ? (uint32_t)(atof(secs) * 48000.0 / FRAME) : 0;
    atexit(close_file);
#if defined(_WIN32)
    {
        HANDLE t = CreateThread(NULL, 0, writer, NULL, 0, NULL);
        if (t) {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        }
    }
#else
    {
        pthread_t t;
        if (pthread_create(&t, NULL, writer, NULL) == 0)
            pthread_detach(t);
    }
#endif
    xbox_HostLog("[APU] mixbin capture to %s, %s the effects (%.1f MB/s)\n", path,
                 s_after ? "after" : "before",
                 sizeof(cap_frame) * 48000.0 / FRAME / 1e6);
    s_state = 1;
}

void apu_mixcap_fx(uint32_t kind, uint32_t at, const uint32_t *words, uint32_t n)
{
    uint32_t hdr[4];

    if (s_state < 0)
        open_capture();
    if (s_state != 1 || !s_fx)
        return;
    hdr[0] = s_seq;
    hdr[1] = kind;
    hdr[2] = at;
    hdr[3] = n;
    fwrite(hdr, sizeof(hdr), 1, s_fx);
    fwrite(words, 4, n, s_fx);
    fflush(s_fx);                       /* a run is often ended by a kill */
}

void apu_mixcap_frame(const float mixbins[32][32], int after)
{
    uint32_t wr;

    if (s_state < 0)
        open_capture();
    if (s_state != 1 || after != s_after)
        return;
    if (s_cap && s_seq >= s_cap) {
        s_state = 2;
        close_file();
        return;
    }
    wr = (uint32_t)LOAD(&s_wr);
    if (wr - (uint32_t)LOAD(&s_rd) >= RING) {
        s_dropped++;                    /* never stall the frame thread */
    } else {
        cap_frame *f = &s_ring[wr % RING];
        f->seq = s_seq;
        memcpy(f->bins, mixbins, sizeof(f->bins));
        STORE(&s_wr, wr + 1);
    }
    s_seq++;
}
