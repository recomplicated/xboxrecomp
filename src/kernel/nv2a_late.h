/*
 * nv2a_late.h - which step made a frame late.
 *
 * A frame here goes from one flip's completion to the next: what
 * nv2a_perf.h times up to the flip, then the wait for the title's vblank
 * interrupt to complete it. One that just misses its vblank waits for the
 * whole next one, so that wait is never the cause; the cause is the step
 * that took longest over what it usually takes.
 *
 * It works while nv2a_perf.h times. RECOMP_LATE_LOG=1 (or a folder), or
 * nv2a_late_record(), keeps the timing on and writes a file for each stretch
 * with late frames: every frame's steps, and what the game and the render
 * thread were doing each half millisecond. All of it is kept in memory and
 * written later by a thread of its own.
 */
#ifndef NV2A_LATE_H
#define NV2A_LATE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The steps of a frame, in ms. They add up to it, but for the clock. The
 * title's are split by looks each half millisecond: rough within one. */
typedef enum {
    NV2A_LATE_GAME_RUN = 0,     /* the render thread out of work, the title's code runs */
    NV2A_LATE_GAME_WAIT,        /* the same, every thread of the title's waits */
    NV2A_LATE_GAME_DISK,        /* the same, one of them for a file */
    NV2A_LATE_GAME_OFF,         /* its thread should run and gets no processor */
    NV2A_LATE_GAME_IRQ,         /* the title's interrupt answers a software method */
    NV2A_LATE_RENDER,
    NV2A_LATE_RENDER_OFF,       /* the render thread should run and does not */
    NV2A_LATE_SHADERS,
    NV2A_LATE_TEXTURES,
    NV2A_LATE_BACK,
    NV2A_LATE_CARD,             /* waiting for the graphics card */
    NV2A_LATE_VULKAN,           /* waiting for the thread that makes the Vulkan calls */
    NV2A_LATE_FLIP,             /* ready in time, completed after its vblank */
    NV2A_LATE_SPARE,            /* the wait for the vblank */
    NV2A_LATE_STEPS
} Nv2aLateStep;

typedef enum {
    NV2A_LATE_NOT = 0,
    NV2A_LATE_BY_GAME,
    NV2A_LATE_BY_DISK,
    NV2A_LATE_BY_RENDER,
    NV2A_LATE_BY_LOADING,       /* shaders, textures, copying back */
    NV2A_LATE_BY_CARD,
    NV2A_LATE_BY_FLIP,
    NV2A_LATE_BY_WINDOW,
    NV2A_LATE_BY_STOPPED,       /* a thread that got no processor */
    NV2A_LATE_BY_VULKAN,        /* that thread, waited for or far behind */
    NV2A_LATE_CAUSES
} Nv2aLateCause;

#define NV2A_LATE_UNKNOWN (-1000.0f)

typedef struct {
    uint64_t at;                /* completed, in ns */
    uint32_t frame;             /* nv2a_perf.h's number */
    float ms, target;           /* it took; it had */
    float spare;                /* ready so long before its vblank, below 0
                                 * after it, or NV2A_LATE_UNKNOWN */
    float step[NV2A_LATE_STEPS];
    /* NV2A_LATE_FLIP's: our vblank late, then until the title's routine ran,
     * until it completed the flip, until the render thread went on. */
    float tick, isr, title, wake;
    float gpu;                  /* the card's time, below 0: not known */
    float behind;               /* the Vulkan thread was with its picture */
    float window, acquire;      /* from the picture handed over to presented,
                                 * and of that waiting for the window; below 0:
                                 * not known */
    uint32_t compiling;         /* shaders still to compile, behind the game */
    uint32_t tid, ordinal;      /* the title's thread seen most in the time that is
                                 * blamed, and its kernel call; 0: none */
    uint32_t where;             /* a loop of its code seen most, 0: not known */
    uint8_t cause, by;          /* Nv2aLateCause, Nv2aLateStep */
    uint8_t also;               /* another that took over long, or STEPS */
    float over;                 /* late by, where cause says so */
    float usual, also_usual;    /* what `by` and `also` usually take */
} Nv2aLateFrame;

/* The latest frames that are judged (four behind), the last one last.
 * Returns how many. Any thread. */
#define NV2A_LATE_KEPT 2048u
uint32_t nv2a_late_frames(Nv2aLateFrame *out, uint32_t room);

const char *nv2a_late_step_name(int step);
const char *nv2a_late_cause_name(int cause);

/* A late frame in words, in two lines; the second may be empty. */
void nv2a_late_say(const Nv2aLateFrame *f, char *first, size_t n, char *second, size_t m);

/* Recording on (1) or off; whether it is, and the folder. Any thread. */
void nv2a_late_record(int on);
int  nv2a_late_recording(void);
const char *nv2a_late_folder(void);
/* Files written since the start, and the last one's name ("" if none). */
unsigned nv2a_late_files(char *last, size_t n);

/* "I saw it now": saves what led up to it, late frames or not. Any thread.
 * 0: not recording. */
int nv2a_late_mark(void);

/* ---- what tells it ------------------------------------------------------- */

/* The render thread is past a flip's stall. After nv2a_perf_frame(). */
void nv2a_late_beat(void);

/* From the flip's stall, on that thread: flips not completed yet, -1 if it
 * cannot be told. */
void nv2a_late_outstanding(int flips);

/* The timer thread raised the vblank that was due then; the title's routine
 * begins; the title completed a flip. Stores only, any thread. */
void nv2a_late_vblank(uint64_t due_ns, uint64_t now_ns);
void nv2a_late_isr(void);
void nv2a_late_completed(void);

/* The presenting thread put this frame's picture in the window. */
void nv2a_late_window(uint32_t frame, double ms, double acquire, uint32_t compiling);

/* What the title is doing, asked by the sampling thread without a lock. */
enum { NV2A_LATE_NO_GAME = 0, NV2A_LATE_RUNS, NV2A_LATE_IN_CALL, NV2A_LATE_WAITS,
       NV2A_LATE_ON_DISK };
typedef struct {
    int      doing;
    uint32_t tid, ordinal;      /* the thread, and its kernel call if in one */
    int      ask_where;         /* in: find out where its code is, */
    uint32_t where;             /* told at the look after: the first loop's end
                                 * it came to since this one, 0: none */
} Nv2aLateGame;
extern void (*volatile nv2a_late_ask)(Nv2aLateGame *out);

/* The sampling thread's look. */
void nv2a_late_sample(void);
/* The same with the answers given, for tests; off: 1 the title's thread, 2
 * the render thread got no processor since the look before. */
void nv2a_late_sampled(const Nv2aLateGame *game, int off);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_LATE_H */
