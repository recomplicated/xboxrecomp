/* Which step made a frame late (nv2a_late.h): frames made up on a clock set by
 * hand, each with one step too long, and who is blamed. */
#include "nv2a_late.h"
#include "nv2a_perf.h"
#include <stdio.h>
#include <string.h>

static int s_bad;
#define CHECK(c) do { if (!(c)) { s_bad++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

extern int nv2a_late_write_due(void);

#define VBLANK (1000.0 / 60)
static uint64_t s_now = 5000000000ull;
static uint64_t s_edge = 5000000000ull;         /* the last vblank */

uint64_t xbox_HostNowNs(void) { return s_now; }

static uint64_t ns(double ms) { return (uint64_t)(ms * 1e6 + 0.5); }
static int near_to(double a, double b) { return a - b < 0.02 && b - a < 0.02; }

/* A frame: what each step takes. */
typedef struct {
    double game, wait, disk, off, irq, work, stuck, shader, texture, back, card, vulkan;
    double tick, isr, asleep, title, wake;      /* late, at its vblank; asleep: the
                                                 * title's thread, before its routine */
    double gpu, window, behind;
    int interval, left;                         /* vblanks; flips still to complete */
} Made;

static const Made kUsual = { .game = 3, .irq = 0.2, .work = 6, .back = 0.3, .gpu = 5, .window = 1,
                             .interval = 1 };

static void looks(double ms, int doing, uint32_t tid, uint32_t call, int off)
{
    Nv2aLateGame g;
    double t;

    g.doing = doing;
    g.tid = tid;
    g.ordinal = call;
    g.ask_where = 0;
    g.where = doing == NV2A_LATE_RUNS ? 0x1234 : 0;
    for (t = 0.0; t + 0.5 <= ms + 1e-9; t += 0.5) {
        s_now += ns(0.5);
        nv2a_late_sampled(&g, off);
    }
    s_now += ns(ms - t);
}

static void in_phase(int phase, double ms, int doing, uint32_t tid, uint32_t call, int off)
{
    int was = nv2a_perf_phase(phase);

    looks(ms, doing, tid, call, off);
    nv2a_perf_phase(was);
}

static void frame(const Made *m)
{
    uint32_t id = nv2a_perf_frame_open();
    int was, i;

    in_phase(NV2A_PERF_TITLE, m->game, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_TITLE, m->wait, NV2A_LATE_WAITS, 12, 159, 0);
    in_phase(NV2A_PERF_TITLE, m->disk, NV2A_LATE_ON_DISK, 13, 219, 0);
    in_phase(NV2A_PERF_TITLE, m->off, NV2A_LATE_RUNS, 11, 0, 1);
    in_phase(NV2A_PERF_TRAP, m->irq, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_WORK, m->work, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_WORK, m->stuck, NV2A_LATE_RUNS, 11, 0, 2);
    in_phase(NV2A_PERF_PIPELINES, m->shader, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_NEW_TEXTURES, m->texture, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_BACK, m->back, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_GPU, m->card, NV2A_LATE_RUNS, 11, 0, 0);
    in_phase(NV2A_PERF_VULKAN, m->vulkan, NV2A_LATE_RUNS, 11, 0, 0);
    nv2a_perf_frame();
    was = nv2a_perf_phase(NV2A_PERF_HOLD);
    for (i = 0; i < m->interval || s_edge <= s_now; i++)
        s_edge += ns(VBLANK);
    s_now = s_edge + ns(m->tick);
    nv2a_late_vblank(s_edge, s_now);
    looks(m->isr, NV2A_LATE_RUNS, 11, 0, 0);
    looks(m->asleep, NV2A_LATE_RUNS, 11, 0, 1);
    nv2a_late_isr();
    s_now += ns(m->title);
    nv2a_late_completed();
    s_now += ns(m->wake);
    nv2a_perf_phase(was);
    nv2a_late_outstanding(m->left);
    nv2a_perf_gpu(id, m->gpu);
    nv2a_perf_vulkan(id, 2.0, m->behind);
    nv2a_late_window(id, m->window, 0.5, 0);
    nv2a_late_beat();
}

static void frames(const Made *m, int n)
{
    while (n--)
        frame(m);
}

/* One frame of these among usual ones, and what is said of it. */
static Nv2aLateFrame one(const Made *m)
{
    static Nv2aLateFrame f[NV2A_LATE_KEPT];
    Nv2aLateFrame it;
    uint32_t n, i, late = 0;

    frames(&kUsual, 40);
    frame(m);
    frames(&kUsual, 10);
    n = nv2a_late_frames(f, 30);
    memset(&it, 0, sizeof it);
    for (i = 0; i < n; i++)
        if (f[i].cause) {
            it = f[i];
            late++;
        }
    CHECK(late <= 1);
    return it;
}

#define MADE(...) (Made){ .game = 3, .irq = 0.2, .work = 6, .back = 0.3, .gpu = 5, .window = 1, \
                          .interval = 1, __VA_ARGS__ }
#pragma clang diagnostic ignored "-Winitializer-overrides"

static void test_blame(void)
{
    static const struct { Made m; int cause, by; double is; } t[] = {
        { MADE(.game = 14),     NV2A_LATE_BY_GAME, NV2A_LATE_GAME_RUN, 14 },
        { MADE(.wait = 12),     NV2A_LATE_BY_GAME, NV2A_LATE_GAME_WAIT, 12 },
        { MADE(.disk = 12),     NV2A_LATE_BY_DISK, NV2A_LATE_GAME_DISK, 12 },
        { MADE(.off = 12),      NV2A_LATE_BY_STOPPED, NV2A_LATE_GAME_OFF, 12 },
        { MADE(.irq = 12),      NV2A_LATE_BY_GAME, NV2A_LATE_GAME_IRQ, 12 },
        { MADE(.work = 18),     NV2A_LATE_BY_RENDER, NV2A_LATE_RENDER, 18 },
        { MADE(.stuck = 12),    NV2A_LATE_BY_STOPPED, NV2A_LATE_RENDER_OFF, 12 },
        { MADE(.shader = 12),   NV2A_LATE_BY_LOADING, NV2A_LATE_SHADERS, 12 },
        { MADE(.texture = 12),  NV2A_LATE_BY_LOADING, NV2A_LATE_TEXTURES, 12 },
        { MADE(.back = 12),     NV2A_LATE_BY_LOADING, NV2A_LATE_BACK, 12 },
        { MADE(.card = 12),     NV2A_LATE_BY_CARD, NV2A_LATE_CARD, 12 },
        { MADE(.vulkan = 12),   NV2A_LATE_BY_VULKAN, NV2A_LATE_VULKAN, 12 },
        /* Just missed: by 0.5 ms, and the whole next vblank is waited for. */
        { MADE(.game = 10.7),   NV2A_LATE_BY_GAME, NV2A_LATE_GAME_RUN, 10.7 },
    };
    unsigned i;

    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        Nv2aLateFrame f = one(&t[i].m);

        CHECK(f.cause == t[i].cause && f.by == t[i].by);
        CHECK(near_to(f.over, VBLANK) && near_to(f.ms, 2 * VBLANK));
        CHECK(near_to(f.step[f.by], t[i].is) && f.spare < 0.0f && f.also == NV2A_LATE_STEPS);
        CHECK(f.step[NV2A_LATE_FLIP] == 0.0f);
        if (f.cause != t[i].cause)
            printf("  case %u: %s, %s\n", i, nv2a_late_cause_name(f.cause),
                   nv2a_late_step_name(f.by));
    }
}

static void test_steps(void)
{
    static Nv2aLateFrame f[4];
    Nv2aLateFrame it = one(&kUsual);
    Made m;
    double sum = 0.0;
    int s;

    CHECK(!it.cause);
    CHECK(nv2a_late_frames(f, 4) == 4);
    for (s = 0; s < NV2A_LATE_STEPS; s++)
        sum += f[3].step[s];
    CHECK(near_to(sum, VBLANK) && near_to(f[3].ms, VBLANK) && near_to(f[3].target, VBLANK));
    CHECK(near_to(f[3].spare, VBLANK - 9.5) && near_to(f[3].step[NV2A_LATE_SPARE], VBLANK - 9.5));
    CHECK(near_to(f[3].gpu, 5) && near_to(f[3].window, 1) && f[3].tid == 11);

    /* In time, but the Vulkan thread came to its picture late. */
    m = MADE(.behind = 12);
    it = one(&m);
    CHECK(it.cause == NV2A_LATE_BY_VULKAN && near_to(it.over, 12) && near_to(it.behind, 12));

    /* Two at once: both are named. */
    m = MADE(.game = 10, .work = 11);
    it = one(&m);
    CHECK(it.by == NV2A_LATE_GAME_RUN && it.also == NV2A_LATE_RENDER);
    CHECK(near_to(it.usual, 3) && near_to(it.also_usual, 6));
}

static void test_flip(void)
{
    Made m = MADE(.tick = 9);
    Nv2aLateFrame f = one(&m);
    char a[160], b[160];

    CHECK(f.cause == NV2A_LATE_BY_FLIP && near_to(f.step[NV2A_LATE_FLIP], 9));
    CHECK(near_to(f.tick, 9) && near_to(f.spare, VBLANK - 9.5));
    m = MADE(.isr = 9);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_FLIP && near_to(f.isr, 9) && near_to(f.tick, 0));
    nv2a_late_say(&f, a, sizeof a, b, sizeof b);
    CHECK(!strcmp(b, "the game held its interrupt up: thread 11 near 0x00001234"));
    m = MADE(.asleep = 12);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_STOPPED && f.by == NV2A_LATE_GAME_OFF);
    CHECK(f.step[NV2A_LATE_GAME_OFF] > 11.0f && f.step[NV2A_LATE_FLIP] < 1.0f);
    m = MADE(.title = 9);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_FLIP && near_to(f.title, 9));
    m = MADE(.wake = 9);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_FLIP && near_to(f.wake, 9));
    /* The title let a vblank pass that it could have had. */
    m = MADE(.interval = 2);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_FLIP && near_to(f.step[NV2A_LATE_FLIP], VBLANK));
}

/* In time for the title, late on the screen. */
static void test_after(void)
{
    Made m = MADE(.gpu = 24);
    Nv2aLateFrame f = one(&m);

    CHECK(f.cause == NV2A_LATE_BY_CARD && near_to(f.over, 24 - VBLANK) && near_to(f.usual, 5));
    m = MADE(.window = 12);
    f = one(&m);
    CHECK(f.cause == NV2A_LATE_BY_WINDOW && near_to(f.over, 11) && near_to(f.usual, 1));
}

static void test_pace(void)
{
    static Nv2aLateFrame f[200];
    Made m = kUsual;
    uint32_t n, i, late = 0;

    /* 30 a second is no lateness. */
    m.interval = 2;
    frames(&m, 100);
    n = nv2a_late_frames(f, 40);
    for (i = 0; i < n; i++)
        late += f[i].cause != 0;
    CHECK(n == 40 && late == 0 && near_to(f[39].target, 2 * VBLANK));
    CHECK(near_to(f[39].spare, 2 * VBLANK - 9.5));

    /* Every other frame too long, for good: still held to one vblank, and the
     * usual is what those in time take. */
    frames(&kUsual, 100);
    m = MADE(.work = 14);
    for (i = 0; i < 60; i++)
        frame(i & 1 ? &m : &kUsual);
    n = nv2a_late_frames(f, 40);
    for (i = 0; i < n; i++)
        late += f[i].cause == NV2A_LATE_BY_RENDER && near_to(f[i].usual, 6);
    CHECK(late == 20 && near_to(f[39].target, VBLANK));

    /* Two flips under way: ready a frame earlier than the vblank asks for. */
    m = kUsual;
    m.left = 1;
    frames(&m, 100);
    nv2a_late_frames(f, 1);
    CHECK(near_to(f[0].spare, 2 * VBLANK - 9.5) && !f[0].cause);
    m.left = -1;
    frames(&m, 100);
    nv2a_late_frames(f, 1);
    CHECK(f[0].spare == NV2A_LATE_UNKNOWN && !f[0].cause);
}

static void test_words(void)
{
    Made m = MADE(.disk = 12);
    Nv2aLateFrame f = one(&m);
    char a[160], b[160];

    nv2a_late_say(&f, a, sizeof a, b, sizeof b);
    CHECK(!strcmp(a, "+16.7 ms: disk 12.0 (usually 0.0)"));
    CHECK(!strcmp(b, "thread 13 in kernel call 219"));
    m = MADE(.tick = 9);
    f = one(&m);
    nv2a_late_say(&f, a, sizeof a, b, sizeof b);
    CHECK(!strcmp(b, "vblank 9.0, routine 0.0, flip 0.0, wake 0.0"));
    f.cause = 0;
    nv2a_late_say(&f, a, sizeof a, b, sizeof b);
    CHECK(!strcmp(a, "on time") && !b[0]);
}

/* With the timing off, or on again, nothing is judged against what was before. */
static void test_restart(void)
{
    static Nv2aLateFrame f[8];

    nv2a_perf_set(0);
    frames(&kUsual, 3);
    CHECK(!nv2a_late_recording() && !nv2a_late_mark());
    nv2a_perf_set(1);
    frames(&kUsual, 3);
    CHECK(nv2a_late_frames(f, 8) == 0);
    frames(&kUsual, 6);
    CHECK(nv2a_late_frames(f, 8) == 4 && !f[3].cause);
}

static int has(const char *name, const char *what)
{
    static char all[4000000];
    char path[1200];
    size_t n;
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", nv2a_late_folder(), name);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    n = fread(all, 1, sizeof all - 1, f);
    fclose(f);
    all[n] = 0;
    return strstr(all, what) != NULL;
}

/* RECOMP_LATE_LOG: a file for a late frame once two seconds have passed, one
 * for a mark, none otherwise. */
static int test_files(void)
{
    Made m = MADE(.disk = 12);
    char last[64];

    CHECK(nv2a_late_recording());
    frames(&kUsual, 200);
    CHECK(!nv2a_late_write_due() && nv2a_late_files(last, sizeof last) == 0 && !last[0]);
    frame(&m);
    frames(&kUsual, 60);
    CHECK(!nv2a_late_write_due());
    frames(&kUsual, 100);
    CHECK(nv2a_late_write_due() && nv2a_late_files(last, sizeof last) == 1);
    CHECK(strstr(last, "-disk.txt") && has(last, "Late: disk 1\n"));
    CHECK(has(last, "disk: +16.7 ms: disk 12.0 (usually 0.0); thread 13 in kernel call 219"));
    CHECK(has(last, "waits for a file, thread 13, kernel call 219"));
    CHECK(!nv2a_late_write_due());
    CHECK(nv2a_late_mark());
    frames(&kUsual, 160);
    CHECK(nv2a_late_write_due() && nv2a_late_files(last, sizeof last) == 2);
    CHECK(strstr(last, "-mark.txt") && has(last, "times from the mark"));
    nv2a_late_record(0);
    CHECK(!nv2a_late_mark());
    return s_bad != 0;
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1)
        return test_files();
    nv2a_perf_set(1);
    frames(&kUsual, 40);
    test_blame();
    test_steps();
    test_flip();
    test_after();
    test_pace();
    test_words();
    test_restart();
    if (!s_bad)
        printf("ok\n");
    return s_bad != 0;
}
