/*
 * nv2a_perf.h - where a frame's time goes, seen from the thread that carries
 * out the title's commands. A frame ends at each flip.
 *
 * Phases are timed, and add up to the frame: they change a few times a frame.
 * Parts split NV2A_PERF_WORK; they change thousands of times a frame, so the
 * code says which one it is in (a store) and another thread looks every half
 * millisecond. One frame's parts are rough, a second's are not.
 *
 * Off, nothing is timed and no thread runs. RECOMP_PERF_LOG=<s> keeps it on
 * and writes a [PERF] line every s seconds.
 */
#ifndef NV2A_PERF_H
#define NV2A_PERF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NV2A_PERF_TITLE = 0,        /* nothing to do: the title sent no more */
    NV2A_PERF_HOLD,             /* FLIP_STALL waits for the title */
    NV2A_PERF_WORK,
    NV2A_PERF_PIPELINES,        /* work to be done once and not in a frame: */
    NV2A_PERF_NEW_TEXTURES,     /* making a pipeline, making a texture */
    NV2A_PERF_GPU,              /* waiting for it, but for a copy back */
    NV2A_PERF_BACK,             /* copying pictures to guest memory, and waiting for
                                 * the GPU to have drawn them */
    NV2A_PERF_TRAP,             /* a software method waits for the title's interrupt */
    NV2A_PERF_CHECKS,           /* looking whether the title wrote to guest memory */
    NV2A_PERF_UPLOADS,          /* what it wrote put on the card again */
    NV2A_PERF_SUBMIT,           /* handing the GPU its work */
    NV2A_PERF_VULKAN,           /* waiting for the thread that makes the Vulkan calls */
    NV2A_PERF_PHASES
} Nv2aPerfPhase;

typedef enum {
    NV2A_PERF_COMMANDS = 0,     /* reading them, and keeping their state */
    NV2A_PERF_DRAWS,
    NV2A_PERF_VERTICES,
    NV2A_PERF_TEXTURES,
    NV2A_PERF_PARTS
} Nv2aPerfPart;

/* Private to the functions below. */
extern volatile int nv2a_perf_phase_is, nv2a_perf_part_is, nv2a_perf_timing;
void nv2a_perf_phase_ends(void);

/* Both from the thread that carries out the commands only, and both return
 * what it was, to be put back. */
static inline int nv2a_perf_phase(int phase)
{
    int was = nv2a_perf_phase_is;

    if (was != phase) {
        if (nv2a_perf_timing)
            nv2a_perf_phase_ends();
        nv2a_perf_phase_is = phase;
    }
    return was;
}

/* For a part of the work told apart from the rest of it; no change in another phase,
 * whose cost it is. */
static inline int nv2a_perf_phase_of_work(int phase)
{
    return nv2a_perf_phase(nv2a_perf_phase_is == NV2A_PERF_WORK ? phase : nv2a_perf_phase_is);
}

static inline int nv2a_perf_part(int part)
{
    int was = nv2a_perf_part_is;

    nv2a_perf_part_is = part;
    return was;
}

/* At each flip, on that thread. */
void nv2a_perf_frame(void);

/* The frame being timed, to tag GPU work with; 0: none. On that thread. */
uint32_t nv2a_perf_frame_open(void);

/* When the last frame was closed, in ns. On that thread. */
uint64_t nv2a_perf_flip_ns(void);

/* GPU time of a frame, once known; it adds up. Any thread. */
void nv2a_perf_gpu(uint32_t frame, double ms);

/* The same, of what puts its picture in the window. */
void nv2a_perf_gpu_window(uint32_t frame, double ms);

/* Where another thread makes the Vulkan calls (nv2a_vk_record.h): its work for a frame,
 * which adds up, and how long after the flip it came to the frame's picture. Any thread. */
void nv2a_perf_vulkan(uint32_t frame, double ms, double behind);

/* How long the GPU was busy with `n` submissions, in its clock's ticks, and with none
 * of the latest ones told of before: `t` is when each began and ended. Two at the same
 * time, of one queue or of two, count once. The clock may start again from 0 when the
 * GPU was switched off for being idle (Adreno). Any thread. */
#define NV2A_PERF_BUSY 256u
uint64_t nv2a_perf_gpu_ticks(const uint64_t *t, uint32_t n);

/* A picture is in the window: that of the frame that was open at its flip, 0
 * if none. For presenters that know; one thread. */
void nv2a_perf_shown(uint32_t frame);

/* A picture was handed to the window: the title's, or an old one again, which
 * takes a refresh from the title's next. For presenters that know; one thread. */
void nv2a_perf_sent(void);

/* On or off, from the next flip; the log keeps it on. Any thread. */
void nv2a_perf_set(int on);

/* The time between two vblanks, in ms: what the pace's target is a whole
 * number of. 1000/60 until told. Any thread. */
void nv2a_perf_vblank(double ms);
double nv2a_perf_vblank_ms(void);

/* Looks where the thread is. The sampling thread's. */
void nv2a_perf_sample(void);

typedef struct {
    float ms, phase[NV2A_PERF_PHASES];
    float gpu;                          /* below 0: not known yet */
    float gpu_window;                   /* the window's part of it */
    float vulkan, behind;               /* nv2a_perf_vulkan(); 0 without that thread */
    float shown;                        /* since the picture before it; below 0:
                                         * not shown, or not known */
    uint32_t part[NV2A_PERF_PARTS];     /* samples */
} Nv2aPerfFrame;

/* The latest frames, the last one last: at most `room` and NV2A_PERF_KEPT of
 * them. Returns how many. Any thread. */
#define NV2A_PERF_KEPT 2048u
uint32_t nv2a_perf_frames(Nv2aPerfFrame *out, uint32_t room);

/* One by its number (nv2a_perf_frame_open), 0 if it is not kept. Any thread. */
int nv2a_perf_frame_at(uint32_t frame, Nv2aPerfFrame *out);

/* Times between pictures. */
typedef struct {
    uint32_t n;                 /* 0: nothing below is set */
    double avg, lo, hi, jitter, target;         /* as below */
    uint32_t hitches;
} Nv2aPerfPace;

/* Times between all the pictures handed over, the last one last: at most `room`
 * and NV2A_PERF_KEPT of them. Returns how many. Any thread. */
uint32_t nv2a_perf_sent_times(float *out, uint32_t room);

/* The pace of the latest of these that took `ms` together. `target` is the
 * title's: pictures sent again are no part of it. Any thread. */
void nv2a_perf_sent_pace(const float *t, uint32_t n, double ms, double target,
                         Nv2aPerfPace *out);

typedef struct {
    uint32_t frames;            /* 0: none yet, and nothing below is set */
    double ms;                  /* they took */
    double avg, lo, hi;         /* ms a frame */
    double jitter;              /* how much a frame differs from the one before */
    double target;              /* what most take: whole vblanks if near them */
    uint32_t hitches;           /* took half as long again, or more */
    double phase[NV2A_PERF_PHASES];     /* ms a frame */
    double part[NV2A_PERF_PARTS];       /* the same: they add up to WORK */
    uint32_t samples;           /* that the parts rest on */
    double gpu, gpu_window;     /* ms a frame, and the window's part of it */
    uint32_t gpu_frames;        /* it is known for */
    double vulkan, behind;      /* ms a frame */
    double once_worst;          /* the most once-only work in a frame, ms */
    uint32_t once_frames;       /* with over 1 ms of it */
    Nv2aPerfPace shown;         /* in the window, where that is known */
    uint32_t skipped;           /* frames between those that were not shown */
} Nv2aPerfStats;

/* Over the latest of these that took `ms` together. Any thread. */
void nv2a_perf_sum(const Nv2aPerfFrame *f, uint32_t n, double ms, Nv2aPerfStats *out);

/* The same of the frames that are kept. One thread at a time. */
void nv2a_perf_stats(double ms, Nv2aPerfStats *out);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_PERF_H */
