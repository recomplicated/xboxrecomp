/* Where a frame's time goes (nv2a_perf.h). */
#include "nv2a_perf.h"
#include "nv2a_late.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include "platform/host_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#else
#include <pthread.h>
#include <time.h>
#endif

volatile int nv2a_perf_phase_is = NV2A_PERF_TITLE;
volatile int nv2a_perf_part_is = NV2A_PERF_COMMANDS;
volatile int nv2a_perf_timing;

#if defined(_WIN32)
static SRWLOCK s_lock = SRWLOCK_INIT;
static void lock(void) { AcquireSRWLockExclusive(&s_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&s_lock); }
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&s_lock); }
static void unlock(void) { pthread_mutex_unlock(&s_lock); }
#endif

/* Written by the thread that carries out the commands, locked against the
 * ones that read: the frames and how many there are. */
#define KEPT NV2A_PERF_KEPT
static Nv2aPerfFrame s_rec[KEPT];
static uint32_t s_count;                /* frames closed; the last is count - 1 */
static uint32_t s_first;                /* the first since timing started */
static uint64_t s_frame_ns, s_phase_ns; /* when each began */
static uint64_t s_spent[NV2A_PERF_PHASES];
static float s_gpu, s_gpu_window;       /* known already of the open frame; locked */
static float s_vulkan, s_behind;        /* the same */
static struct { uint64_t from, to; } s_busy[NV2A_PERF_BUSY];    /* the GPU, locked: */
static uint32_t s_busy_at;              /* no two at the same time, the oldest here */
static uint32_t s_shown[KEPT];          /* frames, by number, locked as above, */
static float s_shown_ms[KEPT];          /* that were shown, so long after one */
static uint64_t s_shown_ns;             /* the last was; its thread's */
static float s_sent_ms[KEPT];           /* between pictures handed over, locked */
static uint32_t s_sent;                 /* how many of those */
static uint64_t s_sent_ns;              /* the last was; its thread's */
static volatile int s_want;             /* nv2a_perf_set() */
static double s_log_ms;                 /* a line every so many; 0: none */
static double s_logged_ms;              /* since the last */

/* The sampling thread's, and what they were when the open frame began. */
static volatile uint32_t s_seen[NV2A_PERF_PARTS];
static uint32_t s_seen_was[NV2A_PERF_PARTS];

void nv2a_perf_sample(void)
{
    int part = nv2a_perf_part_is;

    if (nv2a_perf_phase_is == NV2A_PERF_WORK)
        s_seen[part] = s_seen[part] + 1;
}

#define SAMPLE_NS 500000
#if defined(NV2A_PERF_NO_SAMPLER)       /* its test takes the samples */
static void start_sampler(void) {}
#elif defined(_WIN32)
static DWORD WINAPI sampler(LPVOID unused)
{
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);

    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);     /* it hardly runs */
    for (;;) {
        LARGE_INTEGER due;

        due.QuadPart = -SAMPLE_NS / 100;
        if (!nv2a_perf_timing)
            Sleep(50);
        else if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
            WaitForSingleObject(timer, INFINITE);
        else
            Sleep(1);
        nv2a_perf_sample();
        nv2a_late_sample();
    }
}

static void start_sampler(void)
{
    HANDLE th = CreateThread(NULL, 0, sampler, NULL, 0, NULL);

    if (th)
        CloseHandle(th);
}
#else
static void *sampler(void *unused)
{
    (void)unused;
    for (;;) {
        struct timespec ts = { 0, nv2a_perf_timing ? SAMPLE_NS : 50000000 };

        nanosleep(&ts, NULL);
        nv2a_perf_sample();
        nv2a_late_sample();
    }
    return NULL;
}

static void start_sampler(void)
{
    pthread_t th;

    if (pthread_create(&th, NULL, sampler, NULL) == 0)
        pthread_detach(th);
}
#endif

void nv2a_perf_set(int on) { s_want = on != 0; }

void nv2a_perf_phase_ends(void)
{
    uint64_t now = xbox_HostNowNs();

    s_spent[nv2a_perf_phase_is] += now - s_phase_ns;
    s_phase_ns = now;
}

static void frame_begins(uint64_t now)
{
    int k;

    s_frame_ns = now;
    memset(s_spent, 0, sizeof s_spent);
    for (k = 0; k < NV2A_PERF_PARTS; k++)
        s_seen_was[k] = s_seen[k];
}

static void log_line(void)
{
    Nv2aPerfStats s;

    nv2a_perf_stats(s_log_ms, &s);
    if (!s.frames)
        return;
    xbox_HostLog("[PERF] %.1f fps over %.1f s: %.2f ms [%.2f %.2f], jitter %.2f, %u over"
                 " 1.5 x %.2f; work %.2f: commands %.2f, draws %.2f, vertices %.2f, textures %.2f;"
                 " beside it: memory checks %.2f, uploads %.2f, submits %.2f;"
                 " once only: pipelines %.2f, new textures %.2f, worst %.2f, %u frames over 1 ms;"
                 " waits: title %.2f, flip stall %.2f, gpu %.2f, copying back %.2f, interrupt %.2f; gpu ",
                 1000.0 / s.avg, s.ms / 1000.0, s.avg, s.lo, s.hi, s.jitter, s.hitches, s.target,
                 s.phase[NV2A_PERF_WORK], s.part[NV2A_PERF_COMMANDS], s.part[NV2A_PERF_DRAWS],
                 s.part[NV2A_PERF_VERTICES], s.part[NV2A_PERF_TEXTURES],
                 s.phase[NV2A_PERF_CHECKS], s.phase[NV2A_PERF_UPLOADS], s.phase[NV2A_PERF_SUBMIT],
                 s.phase[NV2A_PERF_PIPELINES], s.phase[NV2A_PERF_NEW_TEXTURES], s.once_worst,
                 s.once_frames, s.phase[NV2A_PERF_TITLE], s.phase[NV2A_PERF_HOLD],
                 s.phase[NV2A_PERF_GPU], s.phase[NV2A_PERF_BACK],
                 s.phase[NV2A_PERF_TRAP]);
    if (s.gpu_frames)
        xbox_HostLog("%.2f, %.2f of it the window's", s.gpu, s.gpu_window);
    else
        xbox_HostLog("not known");
    if (s.shown.n)
        xbox_HostLog("; shown: %.2f ms [%.2f %.2f], jitter %.2f, %u over 1.5 x %.2f,"
                     " %u skipped", s.shown.avg, s.shown.lo, s.shown.hi, s.shown.jitter,
                     s.shown.hitches, s.shown.target, s.skipped);
    if (s.vulkan > 0.0)
        xbox_HostLog("; vulkan thread %.2f, behind %.2f, waited for %.2f", s.vulkan, s.behind,
                     s.phase[NV2A_PERF_VULKAN]);
    xbox_HostLog("\n");
}

void nv2a_perf_frame(void)
{
    static int asked, sampling;
    Nv2aPerfFrame *r;
    int k;

    if (!asked) {
        const char *e = getenv("RECOMP_PERF_LOG");

        asked = 1;
        s_log_ms = e ? atof(e) * 1000.0 : 0.0;
    }
    if (!s_want && !(s_log_ms > 0.0) && !nv2a_late_recording()) {
        nv2a_perf_timing = 0;
        return;
    }
    if (!nv2a_perf_timing) {            /* the first frame begins here */
        if (!sampling)
            start_sampler();
        sampling = 1;
        lock();
        s_first = s_count;
        s_gpu = -1.0f;
        s_gpu_window = s_vulkan = s_behind = 0.0f;
        s_shown[s_count % KEPT] = 0;    /* of the frame that was left open */
        s_sent = 0;
        unlock();
        s_logged_ms = 0.0;
        s_phase_ns = xbox_HostNowNs();
        frame_begins(s_phase_ns);
        nv2a_perf_timing = 1;
        return;
    }
    nv2a_perf_phase_ends();             /* and goes on in the next frame */
    lock();
    r = &s_rec[s_count % KEPT];
    r->ms = (float)((double)(s_phase_ns - s_frame_ns) / 1e6);
    for (k = 0; k < NV2A_PERF_PHASES; k++)
        r->phase[k] = (float)((double)s_spent[k] / 1e6);
    for (k = 0; k < NV2A_PERF_PARTS; k++)
        r->part[k] = s_seen[k] - s_seen_was[k];
    r->gpu = s_gpu;
    r->gpu_window = s_gpu_window;
    r->vulkan = s_vulkan;
    r->behind = s_behind;
    s_gpu = -1.0f;
    s_gpu_window = s_vulkan = s_behind = 0.0f;
    s_count++;
    unlock();
    frame_begins(s_phase_ns);
    s_logged_ms += r->ms;
    if (s_log_ms > 0.0 && s_logged_ms >= s_log_ms) {
        s_logged_ms = 0.0;
        log_line();
    }
}

uint64_t nv2a_perf_flip_ns(void) { return s_frame_ns; }

uint32_t nv2a_perf_frame_open(void) { return nv2a_perf_timing ? s_count + 1 : 0; }

/* Kept, or open, and not still to come. Locked. */
static int takes(uint32_t frame) { return frame > s_first && s_count + 1 - frame <= KEPT; }

static void gpu_adds(uint32_t frame, double ms, int window)
{
    lock();
    if (takes(frame)) {
        int open = frame == s_count + 1;
        Nv2aPerfFrame *r = &s_rec[(frame - 1) % KEPT];
        float *to = open ? &s_gpu : &r->gpu;

        *to = (*to < 0.0f ? 0.0f : *to) + (float)ms;
        if (window)
            *(open ? &s_gpu_window : &r->gpu_window) += (float)ms;
    }
    unlock();
}

void nv2a_perf_gpu(uint32_t frame, double ms) { gpu_adds(frame, ms, 0); }

void nv2a_perf_gpu_window(uint32_t frame, double ms) { gpu_adds(frame, ms, 1); }

void nv2a_perf_vulkan(uint32_t frame, double ms, double behind)
{
    lock();
    if (takes(frame)) {
        int open = frame == s_count + 1;
        Nv2aPerfFrame *r = &s_rec[(frame - 1) % KEPT];

        *(open ? &s_vulkan : &r->vulkan) += (float)ms;
        *(open ? &s_behind : &r->behind) += (float)behind;
    }
    unlock();
}

/* What of this is in none of s_busy from the i-th on, which then has it too. The old
 * ones go, so what the clock said before it started again is soon forgotten. */
static uint64_t busy_adds(uint64_t from, uint64_t to, uint32_t i)
{
    if (from >= to)
        return 0;
    for (; i < NV2A_PERF_BUSY; i++) {
        const uint64_t a = s_busy[i].from, b = s_busy[i].to;

        if (a < to && b > from)
            return busy_adds(from, a, i + 1) + busy_adds(b, to, i + 1);
    }
    s_busy[s_busy_at].from = from;
    s_busy[s_busy_at].to = to;
    s_busy_at = (s_busy_at + 1) % NV2A_PERF_BUSY;
    return to - from;
}

uint64_t nv2a_perf_gpu_ticks(const uint64_t *t, uint32_t n)
{
    uint64_t ticks = 0;
    uint32_t i;

    lock();
    for (i = 0; i < n; i++)
        ticks += busy_adds(t[2 * i], t[2 * i + 1], 0);
    unlock();
    return ticks;
}

void nv2a_perf_shown(uint32_t frame)
{
    uint64_t now;

    if (!frame) {
        s_shown_ns = 0;
        return;
    }
    now = xbox_HostNowNs();
    if (s_shown_ns) {
        lock();
        s_shown[(frame - 1) % KEPT] = frame;
        s_shown_ms[(frame - 1) % KEPT] = (float)((double)(now - s_shown_ns) / 1e6);
        unlock();
    }
    s_shown_ns = now;
}

void nv2a_perf_sent(void)
{
    uint64_t now;

    if (!nv2a_perf_timing) {
        s_sent_ns = 0;
        return;
    }
    now = xbox_HostNowNs();
    if (s_sent_ns) {
        lock();
        s_sent_ms[s_sent++ % KEPT] = (float)((double)(now - s_sent_ns) / 1e6);
        unlock();
    }
    s_sent_ns = now;
}

uint32_t nv2a_perf_sent_times(float *out, uint32_t room)
{
    uint32_t n, i;

    lock();
    n = s_sent < KEPT ? s_sent : KEPT;
    if (n > room)
        n = room;
    for (i = 0; i < n; i++)
        out[i] = s_sent_ms[(s_sent - n + i) % KEPT];
    unlock();
    return n;
}

static int by_size(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

static double s_vblank_ms = 1000.0 / 60.0;

void nv2a_perf_vblank(double ms)
{
    if (ms <= 0.0)
        return;
    lock();
    s_vblank_ms = ms;
    unlock();
}

double nv2a_perf_vblank_ms(void)
{
    double ms;

    lock();
    ms = s_vblank_ms;
    unlock();
    return ms;
}

uint32_t nv2a_perf_frames(Nv2aPerfFrame *out, uint32_t room)
{
    uint32_t n, i;

    lock();
    n = s_count - s_first;
    if (n > KEPT)
        n = KEPT;
    if (n > room)
        n = room;
    for (i = 0; i < n; i++) {
        uint32_t k = (s_count - n + i) % KEPT;

        out[i] = s_rec[k];
        out[i].shown = s_shown[k] == s_count - n + i + 1 ? s_shown_ms[k] : -1.0f;
    }
    unlock();
    return n;
}

int nv2a_perf_frame_at(uint32_t frame, Nv2aPerfFrame *out)
{
    uint32_t k = (frame - 1) % KEPT;
    int kept;

    lock();
    kept = frame > s_first && frame <= s_count && s_count - frame < KEPT;
    if (kept) {
        *out = s_rec[k];
        out->shown = s_shown[k] == frame ? s_shown_ms[k] : -1.0f;
    }
    unlock();
    return kept;
}

void nv2a_perf_stats(double ms, Nv2aPerfStats *out)
{
    static Nv2aPerfFrame f[KEPT];

    nv2a_perf_sum(f, nv2a_perf_frames(f, KEPT), ms, out);
}

/* Of `n` times, the latest first, at least one; left in order of size. */
static void pace(float *t, uint32_t n, Nv2aPerfPace *out)
{
    const double vblank = nv2a_perf_vblank_ms();
    double sum = 0.0, step = 0.0;
    uint32_t i;

    out->n = n;
    out->lo = out->hi = t[0];
    for (i = 0; i < n; i++) {
        sum += t[i];
        if (t[i] < out->lo)
            out->lo = t[i];
        if (t[i] > out->hi)
            out->hi = t[i];
        if (i)
            step += t[i] > t[i - 1] ? t[i] - t[i - 1] : t[i - 1] - t[i];
    }
    out->avg = sum / n;
    out->jitter = n > 1 ? step / (n - 1) : 0.0;
    qsort(t, n, sizeof t[0], by_size);
    out->target = t[n / 2];
    if (out->target > vblank * 0.75)
        out->target = vblank * (double)(uint32_t)(out->target / vblank + 0.5);
    out->hitches = 0;
    for (i = 0; i < n; i++)
        out->hitches += t[i] >= out->target * 1.5;
}

void nv2a_perf_sent_pace(const float *t, uint32_t have, double ms, double target,
                         Nv2aPerfPace *out)
{
    float took[KEPT];
    uint32_t n = 0, i;
    double sum = 0.0;

    memset(out, 0, sizeof *out);
    if (have > KEPT)
        have = KEPT;
    while (n < have && sum < ms) {
        took[n] = t[have - 1 - n];
        sum += took[n++];
    }
    if (!n)
        return;
    pace(took, n, out);
    out->target = target;
    out->hitches = 0;
    for (i = 0; i < n; i++)
        out->hitches += took[i] >= target * 1.5;
}

void nv2a_perf_sum(const Nv2aPerfFrame *f, uint32_t have, double ms, Nv2aPerfStats *out)
{
    float took[KEPT], shown[KEPT];
    uint32_t n = 0, seen = 0, unseen = 0;
    uint32_t part[NV2A_PERF_PARTS] = {0};
    Nv2aPerfPace all;
    double gpu = 0.0, window = 0.0;
    int k;

    memset(out, 0, sizeof *out);
    if (have > KEPT)
        have = KEPT;
    while (n < have && out->ms < ms) {
        const Nv2aPerfFrame *r = &f[have - 1 - n];
        double once = r->phase[NV2A_PERF_PIPELINES] + r->phase[NV2A_PERF_NEW_TEXTURES];

        took[n++] = r->ms;
        if (r->shown >= 0.0f) {
            out->skipped += unseen;
            unseen = 0;
            shown[seen++] = r->shown;
        } else if (seen) {              /* not those still to be */
            unseen++;
        }
        out->ms += r->ms;
        out->vulkan += r->vulkan;
        out->behind += r->behind;
        for (k = 0; k < NV2A_PERF_PHASES; k++)
            out->phase[k] += r->phase[k];
        for (k = 0; k < NV2A_PERF_PARTS; k++) {
            part[k] += r->part[k];
            out->samples += r->part[k];
        }
        if (r->gpu >= 0.0f) {
            gpu += r->gpu;
            window += r->gpu_window;
            out->gpu_frames++;
        }
        if (once > out->once_worst)
            out->once_worst = once;
        out->once_frames += once > 1.0;
    }
    if (!n || out->ms <= 0.0) {
        memset(out, 0, sizeof *out);
        return;
    }
    out->frames = n;
    pace(took, n, &all);
    out->avg = all.avg;
    out->lo = all.lo;
    out->hi = all.hi;
    out->jitter = all.jitter;
    out->target = all.target;
    out->hitches = all.hitches;
    if (seen)
        pace(shown, seen, &out->shown);
    out->vulkan /= n;
    out->behind /= n;
    for (k = 0; k < NV2A_PERF_PHASES; k++)
        out->phase[k] /= n;
    for (k = 0; k < NV2A_PERF_PARTS && out->samples; k++)
        out->part[k] = out->phase[NV2A_PERF_WORK] * part[k] / out->samples;
    if (out->gpu_frames) {
        out->gpu = gpu / out->gpu_frames;
        out->gpu_window = window / out->gpu_frames;
    }
}
