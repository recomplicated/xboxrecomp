/* Which step made a frame late (nv2a_late.h). */
#include "nv2a_late.h"
#include "nv2a_perf.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#endif

#define KEPT     NV2A_LATE_KEPT
#define BEHIND   4u             /* frames, until the card and the window have told */
#define LOOKS    40000u         /* 20 s of them */
#define USUAL    120u           /* frames that say what is usual, */
#define USUAL_IN 10u            /* at least so many */
#define PACE     60u            /* and what the pace is */
#define CLOSE_MS 0.5            /* ready this close to the vblank is not in time:
                                 * the title has yet to queue the flip */

#if defined(_WIN32)
static SRWLOCK s_lock = SRWLOCK_INIT;
static void lock(void) { AcquireSRWLockExclusive(&s_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&s_lock); }
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&s_lock); }
static void unlock(void) { pthread_mutex_unlock(&s_lock); }
#endif

/* A look at both threads. */
typedef struct {
    uint64_t at;
    uint32_t tid, where;
    uint16_t ordinal;
    uint8_t  phase, part, doing, off;
} Look;

/* What a frame's judging needs beside what is kept of it. */
typedef struct { uint64_t from, ready; } Span;

/* The render thread's, locked against the ones that read. */
static Nv2aLateFrame s_rec[KEPT];
static Span s_span[KEPT];
static uint32_t s_made, s_judged;       /* frames, from the start */
static uint32_t s_first;                /* the first since the timing began */
static uint64_t s_at;                   /* the last one's end; 0: none */
static uint64_t s_anchor;               /* the vblank of the last flip completed */
static uint32_t s_frame;                /* nv2a_perf.h's, of the last */
static int s_left = -1;                 /* flips not completed at its end */
static volatile int s_left_now = -1;

/* The sampling thread's, locked too. */
static Look s_look[LOOKS];
static uint32_t s_looks;

/* The presenting thread's, by the frame's number. */
static struct { uint32_t frame, compiling; float ms, acquire; } s_window[KEPT];

/* Stores from other threads: aligned words of 64 bits, each whole. */
static volatile uint64_t s_due, s_raised, s_isr, s_done, s_done_due, s_done_raised, s_done_isr;

void (*volatile nv2a_late_ask)(Nv2aLateGame *out);

static void judged_one(const Nv2aLateFrame *f);

/* ---- what tells it ------------------------------------------------------- */

void nv2a_late_outstanding(int flips) { s_left_now = flips; }

void nv2a_late_vblank(uint64_t due_ns, uint64_t now_ns)
{
    s_due = due_ns;
    s_raised = now_ns;
}

void nv2a_late_isr(void)
{
    if (nv2a_perf_timing)
        s_isr = xbox_HostNowNs();
}

void nv2a_late_completed(void)
{
    if (!nv2a_perf_timing)
        return;
    s_done_due = s_due;
    s_done_raised = s_raised;
    s_done_isr = s_isr;
    s_done = xbox_HostNowNs();
}

void nv2a_late_window(uint32_t frame, double ms, double acquire, uint32_t compiling)
{
    if (!frame || !nv2a_perf_timing)
        return;
    lock();
    s_window[frame % KEPT].frame = frame;
    s_window[frame % KEPT].ms = (float)ms;
    s_window[frame % KEPT].acquire = (float)acquire;
    s_window[frame % KEPT].compiling = compiling;
    unlock();
}

void nv2a_late_sampled(const Nv2aLateGame *game, int off)
{
    Look *l;

    lock();
    l = &s_look[s_looks++ % LOOKS];
    l->at = xbox_HostNowNs();
    l->phase = (uint8_t)nv2a_perf_phase_is;
    l->part = (uint8_t)nv2a_perf_part_is;
    l->doing = (uint8_t)game->doing;
    l->tid = game->tid;
    l->ordinal = (uint16_t)game->ordinal;
    l->where = game->where;
    l->off = (uint8_t)off;
    unlock();
}

#if defined(_WIN32)
/* Whether a thread got processor time since the look before, by its cycles.
 * Wine makes them up from coarse times: not asked there. */
typedef struct { DWORD tid; HANDLE h; ULONG64 cycles; uint64_t at; } Clocked;
static volatile DWORD s_render_tid;

static Clocked *clocked(DWORD tid)
{
    static Clocked kept[32];
    static unsigned next;
    unsigned i;

    for (i = 0; i < 32; i++)
        if (kept[i].tid == tid)
            return &kept[i];
    i = next++ % 32;
    if (kept[i].h)
        CloseHandle(kept[i].h);
    kept[i].tid = tid;
    kept[i].h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    kept[i].at = 0;
    return &kept[i];
}

/* 1: under a tenth of the time since its last look, which must be the one
 * before this. */
static int got_none(DWORD tid, uint64_t now, uint64_t before)
{
    static double fastest;              /* cycles a ns, the most seen */
    Clocked *c;
    ULONG64 cycles;
    double rate;
    int none = 0;

    if (!tid || !(c = clocked(tid))->h || !QueryThreadCycleTime(c->h, &cycles))
        return 0;
    if (c->at && c->at == before && now > before) {
        rate = (double)(cycles - c->cycles) / (double)(now - before);
        if (rate > fastest)
            fastest = rate;
        none = rate < fastest * 0.1;
    }
    c->cycles = cycles;
    c->at = now;
    return none;
}

static int can_clock(void)
{
    static int can = -1;

    if (can < 0) {
        HMODULE nt = GetModuleHandleA("ntdll.dll");

        can = !(nt && GetProcAddress(nt, "wine_get_version"));
    }
    return can;
}
#endif

void nv2a_late_sample(void)
{
    static int phase_was = -1;
    void (*ask)(Nv2aLateGame *) = nv2a_late_ask;
    Nv2aLateGame g = { 0, 0, 0, 0, 0 };
    int off = 0;

    if (!nv2a_perf_timing)
        return;
    g.ask_where = nv2a_late_recording();
    if (ask)
        ask(&g);
#if defined(_WIN32)
    if (can_clock()) {
        static uint64_t before;
        static uint32_t ran;            /* the title's thread at the last look */
        uint64_t now = xbox_HostNowNs();
        int phase = nv2a_perf_phase_is;

        if (got_none(g.doing == NV2A_LATE_RUNS ? g.tid : 0, now, before) && ran == g.tid)
            off |= 1;
        if (got_none(s_render_tid, now, before) && phase == NV2A_PERF_WORK && phase_was == phase)
            off |= 2;
        ran = g.doing == NV2A_LATE_RUNS ? g.tid : 0;
        phase_was = phase;
        before = now;
    }
#endif
    (void)phase_was;
    nv2a_late_sampled(&g, off);
}

/* ---- judging ------------------------------------------------------------- */

static int by_size(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;

    return (x > y) - (x < y);
}

/* What most frames take: a quarter are no longer than that, so a title that
 * misses every other vblank is still held to one. Whole vblanks, if near them. */
static float pace(void)
{
    const double vblank = nv2a_perf_vblank_ms();
    float t[PACE];
    uint32_t n = s_made - s_first, i;

    if (n > PACE)
        n = PACE;
    if (n < USUAL_IN)
        return 0.0f;
    for (i = 0; i < n; i++)
        t[i] = s_rec[(s_made - 1 - i) % KEPT].ms;
    qsort(t, n, sizeof t[0], by_size);
    if (t[n / 4] > vblank * 0.75)
        return (float)(vblank * (double)(uint32_t)(t[n / 4] / vblank + 0.5));
    return t[n / 4];
}

/* The middle one of a figure over the frames before this one that were not late. */
static float usual(uint32_t before, size_t at)
{
    float t[USUAL];
    uint32_t n = 0, k;

    for (k = before; k > s_first && before - k < KEPT / 2 && n < USUAL; k--) {
        const Nv2aLateFrame *f = &s_rec[(k - 1) % KEPT];
        float v = *(const float *)((const char *)f + at);

        if (!f->cause && v >= 0.0f)
            t[n++] = v;
    }
    if (n < USUAL_IN)
        return NV2A_LATE_UNKNOWN;
    qsort(t, n, sizeof t[0], by_size);
    return t[n / 2];
}

static size_t step_at(int s) { return offsetof(Nv2aLateFrame, step) + (size_t)s * sizeof(float); }

static int cause_of(int step)
{
    switch (step) {
    case NV2A_LATE_GAME_DISK:   return NV2A_LATE_BY_DISK;
    case NV2A_LATE_GAME_OFF:
    case NV2A_LATE_RENDER_OFF:  return NV2A_LATE_BY_STOPPED;
    case NV2A_LATE_RENDER:      return NV2A_LATE_BY_RENDER;
    case NV2A_LATE_SHADERS:
    case NV2A_LATE_TEXTURES:
    case NV2A_LATE_BACK:        return NV2A_LATE_BY_LOADING;
    case NV2A_LATE_CARD:        return NV2A_LATE_BY_CARD;
    case NV2A_LATE_VULKAN:      return NV2A_LATE_BY_VULKAN;
    case NV2A_LATE_FLIP:        return NV2A_LATE_BY_FLIP;
    default:                    return NV2A_LATE_BY_GAME;
    }
}

/* The step furthest over its usual, and the next if it is near. When none is
 * over by much the frame was late as usual: then the longest one. */
static void blame(Nv2aLateFrame *f, uint32_t k)
{
    float is[NV2A_LATE_STEPS], over[NV2A_LATE_STEPS];
    int s, most = 0, next = NV2A_LATE_STEPS;

    for (s = 0; s < NV2A_LATE_SPARE; s++) {
        is[s] = usual(k, step_at(s));
        if (is[s] < 0.0f)
            return;                     /* too early to say */
        over[s] = f->step[s] - is[s];
        if (over[s] > over[most])
            most = s;
    }
    if (over[most] < 1.0f) {
        for (s = 0; s < NV2A_LATE_SPARE; s++)
            if (f->step[s] > f->step[most])
                most = s;
    } else {
        for (s = 0; s < NV2A_LATE_SPARE; s++)
            if (s != most && over[s] >= over[most] * 0.4f && over[s] >= 1.0f
                && (next == NV2A_LATE_STEPS || over[s] > over[next]))
                next = s;
    }
    f->by = (uint8_t)most;
    f->usual = is[most];
    f->also = (uint8_t)next;
    f->also_usual = next < NV2A_LATE_STEPS ? is[next] : 0.0f;
    f->cause = (uint8_t)cause_of(most);
    f->over = f->ms - f->target;
}

/* Which of a few things was seen most. */
typedef struct { struct { uint32_t a, b, n; } of[12]; } Tally;

static void tally(Tally *t, uint32_t a, uint32_t b)
{
    int k;

    for (k = 0; k < 12; k++)
        if (!t->of[k].n || (t->of[k].a == a && t->of[k].b == b)) {
            t->of[k].a = a;
            t->of[k].b = b;
            t->of[k].n++;
            return;
        }
}

/* The one seen most, and it is not found again. */
static int tally_most(Tally *t, uint32_t *a, uint32_t *b, uint32_t *n)
{
    int k, best = 0;

    for (k = 1; k < 12; k++)
        if (t->of[k].n > t->of[best].n)
            best = k;
    *a = t->of[best].a;
    if (b)
        *b = t->of[best].b;
    if (n)
        *n = t->of[best].n;
    t->of[best].a = 0;
    t->of[best].n = 0;
    return *a != 0;
}

/* How the title's time and the render thread's work split, by the looks from
 * `from` to `ready`, and a late flip's by those of its last part: a thread of
 * the title's that Windows does not run keeps its interrupt from running too.
 * And the title's thread, in the time that matters. */
static void split(Nv2aLateFrame *f, uint64_t from, uint64_t ready)
{
    uint32_t game[4] = { 0, 0, 0, 0 }, all = 0, work = 0, off = 0, held = 0, held_off = 0, i;
    const float title = f->step[NV2A_LATE_GAME_RUN], render = f->step[NV2A_LATE_RENDER];
    const float flip = f->step[NV2A_LATE_FLIP];
    const uint64_t flips = f->at - (uint64_t)(flip * 1e6f);
    Tally who, where;

    memset(&who, 0, sizeof who);
    memset(&where, 0, sizeof where);
    for (i = s_looks; i && s_looks - i < LOOKS; i--) {
        const Look *l = &s_look[(i - 1) % LOOKS];
        int mine = l->phase == NV2A_PERF_TITLE;

        if (l->at < from)
            break;
        if (l->at > f->at)
            continue;
        if (flip >= 1.0f) {
            mine = l->at > flips;
            held += mine;
            held_off += mine && (l->off & 1);
        }
        if (mine) {
            tally(&who, l->tid, l->ordinal);
            if (l->where)
                tally(&where, l->where, 0);
        }
        if (l->at > ready)
            continue;
        if (l->phase == NV2A_PERF_WORK) {
            work++;
            off += (l->off & 2) != 0;
        }
        if (l->phase != NV2A_PERF_TITLE)
            continue;
        all++;
        game[l->doing == NV2A_LATE_RUNS && (l->off & 1) ? 3
             : l->doing == NV2A_LATE_WAITS ? 1 : l->doing == NV2A_LATE_ON_DISK ? 2 : 0]++;
    }
    tally_most(&who, &f->tid, &f->ordinal, NULL);
    if (!f->ordinal)                    /* else the loops are another thread's */
        tally_most(&where, &f->where, NULL, NULL);
    if (all) {
        f->step[NV2A_LATE_GAME_RUN] = title * (float)game[0] / (float)all;
        f->step[NV2A_LATE_GAME_WAIT] = title * (float)game[1] / (float)all;
        f->step[NV2A_LATE_GAME_DISK] = title * (float)game[2] / (float)all;
        f->step[NV2A_LATE_GAME_OFF] = title * (float)game[3] / (float)all;
    }
    if (work) {
        f->step[NV2A_LATE_RENDER] = render * (float)(work - off) / (float)work;
        f->step[NV2A_LATE_RENDER_OFF] = render * (float)off / (float)work;
    }
    if (held_off) {
        const float lost = flip * (float)held_off / (float)held;

        f->step[NV2A_LATE_FLIP] -= lost;
        f->step[NV2A_LATE_GAME_OFF] += lost;
    }
}

/* Frame k, with what is known of it by now. */
static void judge(uint32_t k)
{
    Nv2aLateFrame *f = &s_rec[k % KEPT];
    const Nv2aLateFrame *was = k > s_first ? &s_rec[(k - 1) % KEPT] : NULL;
    Nv2aPerfFrame p;
    float is;

    split(f, s_span[k % KEPT].from, s_span[k % KEPT].ready);
    if (s_window[f->frame % KEPT].frame == f->frame) {
        f->window = s_window[f->frame % KEPT].ms;
        f->acquire = s_window[f->frame % KEPT].acquire;
        f->compiling = s_window[f->frame % KEPT].compiling;
    }
    if (nv2a_perf_frame_at(f->frame, &p)) {
        f->gpu = p.gpu;
        f->behind = p.behind;
    }
    if (f->target <= 0.0f)
        return;
    if (f->ms >= f->target * 1.5f) {
        blame(f, k);
        return;
    }
    /* Completed in time. The card may still have been late with its picture, the
     * Vulkan thread with giving it the work, or the window with showing it. */
    is = usual(k, offsetof(Nv2aLateFrame, gpu));
    if (is >= 0.0f && f->gpu >= f->target * 1.25f && f->gpu >= is * 1.5f) {
        f->cause = NV2A_LATE_BY_CARD;
        f->by = NV2A_LATE_CARD;
        f->usual = is;
        f->over = f->gpu - f->target;
        return;
    }
    is = usual(k, offsetof(Nv2aLateFrame, behind));
    if (is >= 0.0f && f->behind >= is + f->target * 0.5f) {
        f->cause = NV2A_LATE_BY_VULKAN;
        f->by = NV2A_LATE_VULKAN;
        f->usual = is;
        f->over = f->behind - is;
        return;
    }
    is = usual(k, offsetof(Nv2aLateFrame, window));
    if (is >= 0.0f && f->window >= is + f->target * 0.5f && !(was && was->cause)) {
        f->cause = NV2A_LATE_BY_WINDOW;
        f->usual = is;
        f->over = f->window - is;
    }
}

static float ms_of(uint64_t from, uint64_t to)
{
    return to > from ? (float)((double)(to - from) / 1e6) : 0.0f;
}

void nv2a_late_beat(void)
{
    const uint32_t open = nv2a_perf_frame_open();
    const uint64_t now = open ? xbox_HostNowNs() : 0;
    const int left = s_left_now;
    uint64_t ready, done;
    Nv2aPerfFrame p;
    Nv2aLateFrame *f, copy;
    double target, expected;
    float hold, late;
    int judges = 0;

    if (!open) {
        s_at = 0;
        return;
    }
#if defined(_WIN32)
    if (!s_render_tid)
        s_render_tid = GetCurrentThreadId();
#endif
    if (!s_at || open != s_frame + 2 || !nv2a_perf_frame_at(open - 1, &p)) {
        lock();                         /* the timing began again */
        s_first = s_judged = s_made;
        unlock();
        s_anchor = s_done_due;
        s_at = now;
        s_frame = open - 1;
        s_left = left;
        return;
    }
    ready = nv2a_perf_flip_ns();
    done = s_done;
    hold = ms_of(ready, now);
    lock();
    f = &s_rec[s_made % KEPT];
    memset(f, 0, sizeof *f);
    f->at = now;
    f->frame = open - 1;
    f->ms = ms_of(s_at, now);
    f->target = pace();
    f->spare = NV2A_LATE_UNKNOWN;
    f->also = NV2A_LATE_STEPS;
    f->gpu = f->window = f->acquire = -1.0f;
    f->step[NV2A_LATE_GAME_RUN] = p.phase[NV2A_PERF_TITLE];
    f->step[NV2A_LATE_GAME_IRQ] = p.phase[NV2A_PERF_TRAP];
    f->step[NV2A_LATE_RENDER] = p.phase[NV2A_PERF_WORK] + p.phase[NV2A_PERF_CHECKS]
                              + p.phase[NV2A_PERF_UPLOADS] + p.phase[NV2A_PERF_SUBMIT];
    f->step[NV2A_LATE_SHADERS] = p.phase[NV2A_PERF_PIPELINES];
    f->step[NV2A_LATE_TEXTURES] = p.phase[NV2A_PERF_NEW_TEXTURES];
    f->step[NV2A_LATE_BACK] = p.phase[NV2A_PERF_BACK];
    f->step[NV2A_LATE_CARD] = p.phase[NV2A_PERF_GPU];
    f->step[NV2A_LATE_VULKAN] = p.phase[NV2A_PERF_VULKAN];
    f->step[NV2A_LATE_SPARE] = hold;
    target = f->target * 1e6;
    if (s_anchor && s_left >= 0 && target > 0.0) {
        f->spare = (float)(((double)(int64_t)(s_anchor - ready) + (s_left + 1) * target) / 1e6);
        if (f->spare <= NV2A_LATE_UNKNOWN)
            f->spare = NV2A_LATE_UNKNOWN + 1.0f;
        expected = (double)(int64_t)(s_anchor - ready) + target;        /* since ready */
        late = hold - (float)((expected > 0.0 ? expected : 0.0) / 1e6);
        if (f->spare >= CLOSE_MS && late > 0.0f && done >= ready && done <= now) {
            f->step[NV2A_LATE_FLIP] = late;
            f->step[NV2A_LATE_SPARE] = hold - late;
            f->tick = ms_of(s_done_due, s_done_raised);
            f->isr = ms_of(s_done_raised, s_done_isr);
            f->title = ms_of(s_done_isr > s_done_raised ? s_done_isr : s_done_raised, done);
            f->wake = ms_of(done, now);
        }
    }
    s_span[s_made % KEPT].from = s_at;
    s_span[s_made % KEPT].ready = ready;
    s_made++;
    if (s_made - s_judged > BEHIND) {
        judge(s_judged);
        copy = s_rec[s_judged % KEPT];
        s_judged++;
        judges = 1;
    }
    unlock();
    s_at = now;
    s_frame = open - 1;
    s_left = left;
    if (done)
        s_anchor = s_done_due;
    if (judges)
        judged_one(&copy);
}

uint32_t nv2a_late_frames(Nv2aLateFrame *out, uint32_t room)
{
    uint32_t n, i;

    lock();
    n = s_judged - s_first;
    if (n > KEPT - BEHIND - 1)
        n = KEPT - BEHIND - 1;
    if (n > room)
        n = room;
    for (i = 0; i < n; i++)
        out[i] = s_rec[(s_judged - n + i) % KEPT];
    unlock();
    return n;
}

/* ---- in words ------------------------------------------------------------ */

const char *nv2a_late_step_name(int step)
{
    static const char *const names[NV2A_LATE_STEPS] = {
        "game running", "game waiting", "disk", "game not running", "game's interrupt",
        "render thread", "render thread not running", "shader compile", "texture load",
        "GPU readback", "waiting for the GPU", "waiting for the Vulkan thread", "flip", "spare" };

    return step >= 0 && step < NV2A_LATE_STEPS ? names[step] : "?";
}

const char *nv2a_late_cause_name(int cause)
{
    static const char *const names[NV2A_LATE_CAUSES] = {
        "on time", "game", "disk", "render", "loading", "GPU", "flip", "window", "stopped",
        "Vulkan" };

    return cause >= 0 && cause < NV2A_LATE_CAUSES ? names[cause] : "?";
}

static void said_game(const Nv2aLateFrame *f, const char *before, char *to, size_t n)
{
    size_t k = (size_t)snprintf(to, n, "%sthread %u", before, f->tid);

    if (f->ordinal && k < n)
        k += (size_t)snprintf(to + k, n - k, " in kernel call %u", f->ordinal);
    if (f->where && k < n)
        snprintf(to + k, n - k, " near 0x%08X", f->where);
}

void nv2a_late_say(const Nv2aLateFrame *f, char *first, size_t n, char *second, size_t m)
{
    const char *what = nv2a_late_step_name(f->by);
    float is = f->step[f->by < NV2A_LATE_STEPS ? f->by : 0];

    if (f->cause == NV2A_LATE_BY_WINDOW)
        what = "window", is = f->window;
    else if (f->cause == NV2A_LATE_BY_CARD && f->ms < f->target * 1.5f)
        what = "GPU", is = f->gpu;
    else if (f->cause == NV2A_LATE_BY_VULKAN && f->ms < f->target * 1.5f)
        what = "Vulkan thread behind", is = f->behind;
    second[0] = 0;
    if (!f->cause) {
        snprintf(first, n, "on time");
        return;
    }
    snprintf(first, n, "+%.1f ms: %s %.1f (usually %.1f)", f->over, what, is, f->usual);
    if (f->also < NV2A_LATE_STEPS)
        snprintf(second, m, "also %s %.1f (usually %.1f)", nv2a_late_step_name(f->also),
                 f->step[f->also], f->also_usual);
    else if (f->cause == NV2A_LATE_BY_FLIP && f->isr >= is * 0.5f && f->tid)
        said_game(f, "the game held its interrupt up: ", second, m);
    else if (f->cause == NV2A_LATE_BY_FLIP)
        snprintf(second, m, "vblank %.1f, routine %.1f, flip %.1f, wake %.1f", f->tick, f->isr,
                 f->title, f->wake);
    else if (f->cause == NV2A_LATE_BY_WINDOW)
        snprintf(second, m, "of that waiting for the window %.1f", f->acquire);
    else if (f->tid && f->by <= NV2A_LATE_GAME_OFF)
        said_game(f, "", second, m);
}

/* ---- recording ----------------------------------------------------------- */

#define BEFORE_NS 5000000000ull         /* a file goes from so long before a late frame */
#define AFTER_NS  2000000000ull         /* to so long after the last one, */
#define LONGEST_NS 12000000000ull       /* at most so long in all */
#define MARK_NS   10000000000ull        /* and from so long before a mark */
#define FILES     60                    /* kept; marked ones are not counted */

static int s_on = -1;                   /* -1: the environment not asked yet */
static char s_folder[1024];
static struct {                         /* under the lock */
    int open, marked;
    uint64_t from, until, first;        /* first: the late frame, or the mark */
    uint64_t written;                   /* the end of the last file */
    unsigned files;
    char last[64];
    int writer;                         /* its thread runs */
} s_file;

static void folder_default(void)
{
    snprintf(s_folder, sizeof s_folder, "late-frames");
#if defined(_WIN32)
    {
        char exe[900], *end;
        DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);

        if (n && n < sizeof exe && (end = strrchr(exe, '\\')) != NULL) {
            end[1] = 0;
            snprintf(s_folder, sizeof s_folder, "%slate-frames", exe);
        }
    }
#endif
}

static void ask_once(void)
{
    const char *e;

    if (s_on >= 0)
        return;
    e = getenv("RECOMP_LATE_LOG");
    folder_default();
    if (e && *e && strcmp(e, "0") && strcmp(e, "1") && strlen(e) < sizeof s_folder)
        snprintf(s_folder, sizeof s_folder, "%s", e);
    s_on = e && *e && strcmp(e, "0");
}

int nv2a_late_recording(void)
{
    if (s_on < 0) {
        lock();
        ask_once();
        unlock();
    }
    return s_on;
}

const char *nv2a_late_folder(void)
{
    nv2a_late_recording();
    return s_folder;
}

unsigned nv2a_late_files(char *last, size_t n)
{
    unsigned files;

    lock();
    files = s_file.files;
    if (last && n)
        snprintf(last, n, "%s", s_file.last);
    unlock();
    return files;
}

/* The oldest files over the number kept. Their names sort by time. */
static void make_room(void)
{
#if defined(_WIN32)
    for (;;) {
        WIN32_FIND_DATAA d;
        char path[1200], oldest[MAX_PATH] = "";
        unsigned n = 0;
        HANDLE h;

        snprintf(path, sizeof path, "%s\\late-*.txt", s_folder);
        h = FindFirstFileA(path, &d);
        if (h == INVALID_HANDLE_VALUE)
            return;
        do {
            if (strstr(d.cFileName, "-mark"))
                continue;
            n++;
            if (!oldest[0] || strcmp(d.cFileName, oldest) < 0)
                snprintf(oldest, sizeof oldest, "%s", d.cFileName);
        } while (FindNextFileA(h, &d));
        FindClose(h);
        if (n < FILES)
            return;
        snprintf(path, sizeof path, "%s\\%s", s_folder, oldest);
        if (!DeleteFileA(path))
            return;
    }
#endif
}

static const char *phase_name(int phase, int part)
{
    static const char *const names[NV2A_PERF_PHASES] = {
        "no work", "waits for the flip", "", "shader compile", "texture load",
        "waits for the GPU", "GPU readback", "waits for the game's interrupt",
        "memory checks", "uploads", "submits", "waits for the Vulkan thread" };
    static const char *const parts[NV2A_PERF_PARTS] = { "commands", "draws", "vertices",
                                                        "textures" };

    if (phase == NV2A_PERF_WORK)
        return part >= 0 && part < NV2A_PERF_PARTS ? parts[part] : "?";
    return phase >= 0 && phase < NV2A_PERF_PHASES ? names[phase] : "?";
}

static double since(uint64_t at, uint64_t from) { return (double)(int64_t)(at - from) / 1e6; }

static void write_looks(FILE *to, const Look *l, uint32_t n, uint64_t zero)
{
    static const char *const doing[] = { "-", "runs", "runs, in a kernel call", "waits",
                                         "waits for a file" };
    uint32_t i, j;

    fprintf(to, "\nWhat both were doing, looked at each half millisecond; one line for as long"
                " as it stays the same.\n"
                "\"no processor\": the thread should run and Windows did not run it. \"near\":"
                " the loops its code went round, and at how many looks.\n\n"
                "      at ms    for ms  render thread                     game\n");
    for (i = 0; i < n; i = j) {
        char game[256], render[64];
        uint32_t va, times;
        uint64_t end;
        Tally where;
        int k, w;

        memset(&where, 0, sizeof where);
        for (j = i + 1; j < n; j++)
            if (l[j].phase != l[i].phase || l[j].part != l[i].part || l[j].doing != l[i].doing
                || l[j].tid != l[i].tid || l[j].ordinal != l[i].ordinal || l[j].off != l[i].off)
                break;
        end = j < n ? l[j].at : l[j - 1].at;
        snprintf(render, sizeof render, "%s%s", phase_name(l[i].phase, l[i].part),
                 l[i].off & 2 ? ", no processor" : "");
        k = snprintf(game, sizeof game, "%s", l[i].doing < 5 ? doing[l[i].doing] : "?");
        if (l[i].tid)
            k += snprintf(game + k, sizeof game - (size_t)k, ", thread %u", l[i].tid);
        if (l[i].ordinal)
            k += snprintf(game + k, sizeof game - (size_t)k, ", kernel call %u", l[i].ordinal);
        if (l[i].off & 1)
            k += snprintf(game + k, sizeof game - (size_t)k, ", no processor");
        for (w = (int)i; w < (int)j; w++)
            if (l[w].where)
                tally(&where, l[w].where, 0);
        for (w = 0; w < 4 && tally_most(&where, &va, NULL, &times); w++)
            k += snprintf(game + k, sizeof game - (size_t)k, "%s0x%08X %u", w ? ", " : ", near ",
                          va, times);
        fprintf(to, "%11.1f %9.1f  %-32s  %s\n", since(l[i].at, zero), since(end, l[i].at),
                render, game);
    }
}

static void write_frames(FILE *to, const Nv2aLateFrame *f, uint32_t n, uint64_t zero)
{
    uint32_t i;
    int s;

    fprintf(to, "\nEach frame, in ms. \"spare\" is how long before its vblank it was ready"
                " (below 0: after it).\n\n      at ms    took  target   spare");
    for (s = 0; s < NV2A_LATE_SPARE; s++) {
        static const char *const heads[NV2A_LATE_STEPS] = {
            "game", "waits", "disk", "g.off", "irq", "render", "r.off", "shader", "textur",
            "back", "forGPU", "forVk", "flip", "" };

        fprintf(to, " %6s", heads[s]);
    }
    fprintf(to, " %6s %6s  %s\n", "GPU", "window", "late");
    for (i = 0; i < n; i++) {
        char a[160], b[160];

        fprintf(to, "%11.1f %7.2f %7.2f ", since(f[i].at, zero), f[i].ms, f[i].target);
        if (f[i].spare == NV2A_LATE_UNKNOWN)
            fprintf(to, "%7s", "-");
        else
            fprintf(to, "%7.2f", f[i].spare);
        for (s = 0; s < NV2A_LATE_SPARE; s++)
            fprintf(to, " %6.2f", f[i].step[s]);
        fprintf(to, " %6.2f %6.2f", f[i].gpu, f[i].window);
        if (f[i].cause) {
            nv2a_late_say(&f[i], a, sizeof a, b, sizeof b);
            fprintf(to, "  %s: %s%s%s", nv2a_late_cause_name(f[i].cause), a, b[0] ? "; " : "", b);
        }
        fprintf(to, "\n");
    }
}

static void write_file(uint64_t from, uint64_t until, uint64_t zero, int marked)
{
    Nv2aLateFrame *f = malloc(KEPT * sizeof *f);
    Look *l = malloc(LOOKS * sizeof *l);
    uint32_t n = 0, m = 0, i, count, late[NV2A_LATE_CAUSES] = { 0 };
    char name[64], path[1200], stamp[32];
    time_t now = time(NULL);
    int c, most = 0;
    FILE *to;

    if (!f || !l)
        goto out;
    count = nv2a_late_frames(f, KEPT);
    for (i = 0; i < count; i++)
        if (f[i].at >= from && f[i].at <= until) {
            f[n] = f[i];
            late[f[n++].cause]++;
        }
    lock();
    for (i = s_looks > LOOKS ? s_looks - LOOKS : 0; i != s_looks; i++)
        if (s_look[i % LOOKS].at >= from && s_look[i % LOOKS].at <= until)
            l[m++] = s_look[i % LOOKS];
    unlock();
    for (c = 1; c < NV2A_LATE_CAUSES; c++)
        if (late[c] > late[most] || !most)
            most = c;
#if defined(_WIN32)
    CreateDirectoryA(s_folder, NULL);
#else
    mkdir(s_folder, 0777);
#endif
    if (!marked)
        make_room();
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
    snprintf(name, sizeof name, "late-%s-%s.txt", stamp,
             marked ? "mark" : nv2a_late_cause_name(most));
    snprintf(path, sizeof path, "%s/%s", s_folder, name);
    to = fopen(path, "wb");
    if (!to) {
        fprintf(stderr, "[LATE] %s cannot be written\n", path);
        goto out;
    }
    fprintf(to, "%u frames in %.1f s, times from %s. A vblank is %.3f ms.\nLate:", n,
            since(until, from) / 1000.0, marked ? "the mark" : "the first late one",
            nv2a_perf_vblank_ms());
    for (c = 1; c < NV2A_LATE_CAUSES; c++)
        if (late[c])
            fprintf(to, " %s %u", nv2a_late_cause_name(c), late[c]);
    fprintf(to, "%s\n", late[0] == n ? " none" : "");
    for (i = 0; i < n; i++)
        if (f[i].compiling > 0) {
            fprintf(to, "Shaders were compiled behind the game (%u to go).\n", f[i].compiling);
            break;
        }
    write_frames(to, f, n, zero);
    write_looks(to, l, m, zero);
    fclose(to);
    lock();
    s_file.files++;
    snprintf(s_file.last, sizeof s_file.last, "%s", name);
    unlock();
    fprintf(stderr, "[LATE] %s\n", name);
out:
    free(f);
    free(l);
}

/* Writes what is due, 1 if something was. */
static int write_due(void)
{
    uint64_t from, until, zero, now = xbox_HostNowNs();
    int marked;

    lock();
    if (!s_file.open || now < s_file.until + 200000000ull) {
        unlock();
        return 0;
    }
    from = s_file.from;
    until = s_file.until;
    zero = s_file.first;
    marked = s_file.marked;
    s_file.open = s_file.marked = 0;
    s_file.written = until;
    unlock();
    write_file(from, until, zero, marked);
    return 1;
}

#if defined(NV2A_LATE_NO_WRITER)        /* its test writes */
int nv2a_late_write_due(void) { return write_due(); }
static void start_writer(void) {}
#elif defined(_WIN32)
static DWORD WINAPI writer(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Sleep(200);
        write_due();
    }
}

static void start_writer(void)
{
    HANDLE th = CreateThread(NULL, 0, writer, NULL, 0, NULL);

    if (th)
        CloseHandle(th);
}
#else
static void *writer(void *unused)
{
    (void)unused;
    for (;;) {
        xbox_HostSleepNs(200000000u);
        write_due();
    }
    return NULL;
}

static void start_writer(void)
{
    pthread_t th;

    if (pthread_create(&th, NULL, writer, NULL) == 0)
        pthread_detach(th);
}
#endif

/* Under the lock: a file from `from`, about `at`, or the open one longer. */
static void want(uint64_t from, uint64_t at, uint64_t until, int marked)
{
    if (!s_file.open) {
        s_file.open = 1;
        s_file.from = marked || from > s_file.written ? from : s_file.written;
        s_file.first = at;
        s_file.until = until;
    }
    if (marked && !s_file.marked) {
        s_file.marked = 1;
        s_file.first = at;
        if (from < s_file.from)
            s_file.from = from;
        s_file.until = until;
    } else if (until > s_file.until && !s_file.marked) {
        s_file.until = until - s_file.from > LONGEST_NS ? s_file.from + LONGEST_NS : until;
    }
}

static void writer_once(void)
{
    if (!s_file.writer)
        start_writer();
    s_file.writer = 1;
}

static void judged_one(const Nv2aLateFrame *f)
{
    if (!f->cause || !nv2a_late_recording())
        return;
    lock();
    writer_once();
    want(f->at - BEFORE_NS, f->at, f->at + AFTER_NS, 0);
    unlock();
}

int nv2a_late_mark(void)
{
    uint64_t now;

    if (!nv2a_late_recording())
        return 0;
    now = xbox_HostNowNs();
    lock();
    writer_once();
    want(now - MARK_NS, now, now + AFTER_NS, 1);
    unlock();
    return 1;
}

void nv2a_late_record(int on)
{
    nv2a_late_recording();
    lock();
    s_on = on != 0;
    unlock();
}
