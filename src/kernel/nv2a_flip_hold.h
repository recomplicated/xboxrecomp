/*
 * nv2a_flip_hold.h - when a flip may complete, on the guest's vblank count.
 *
 * On the console a flip completes at a vblank. The XDK's Swap pushes a
 * NO_OPERATION whose parameter is software method 1 (the swap: framebuffer
 * address, presentation interval, IMMEDIATE), then FLIP_INCREMENT_WRITE and
 * FLIP_STALL. PGRAPH traps the NOP to D3D's interrupt handler, which queues
 * the flip for a vblank; the vblank DPC flips and writes PGRAPH_INCREMENT,
 * and only then does the GPU get past FLIP_STALL. The title feels that as
 * a KickOff or a fence that waits.
 *
 * With software-method traps on, the title's own D3D does that and the
 * GPU waits on the flip indices (nv2a_flip_counters.h); this hold is not
 * used. Without them none of that runs, and a
 * FLIP_STALL used to end at once: a title that does not pace itself on the
 * CPU flipped as fast as the executor could draw (hundreds per second in a
 * simple menu) while its vblank ran at 60. The walker now holds after a
 * FLIP_STALL until the guest's vblank count allows the flip (nv2a_pb_exec.c
 * arms it, the ack loop in xbox_memory_layout.c holds the next walk, the
 * DMA_GET advance and the PFB flush ack).
 *
 * The rule here is pure: counts and times come in as arguments, so
 * tests/flip_hold drives it without a kernel.
 *
 *   target  = last_flip + interval
 *   release when (int32)(count - target) >= 0
 *
 * Not D3D's max(last + interval, now + 1): a title that already takes its
 * interval per frame (one that waits for two vblanks itself) is never held,
 * and a late frame on a slow backend is not pushed to the next vblank.
 * The hold is opt-in: RECOMP_FLIP_PACING=1 turns it on, =edge with D3D's
 * rule for A/B runs; unset, flips complete at once as before.
 * RECOMP_FLIP_INTERVAL forces the interval (interval_forced) over what the
 * title's swaps ask for: 1 runs a title asking for TWO at up to 60 fps, 2
 * one asking for ONE at up to 30. Its vblanks are otherwise as on the
 * console, so a title whose game logic counts frames runs fast or slow.
 */
#ifndef NV2A_FLIP_HOLD_H
#define NV2A_FLIP_HOLD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* No hold lasts longer than this, whatever the count says. */
#define XBOX_FLIP_HOLD_MAX_NS    100000000ull
/* A vblank count that has not moved for this long is not a clock. */
#define XBOX_FLIP_CLOCK_STALE_NS 100000000ull

typedef struct {
    int      edge;          /* RECOMP_FLIP_PACING=edge: D3D's rule */
    /* RECOMP_FLIP_INTERVAL: every flip is held for this many vblanks, IMMEDIATE
     * ones too, whatever its swap asks for (0: as asked). Written from any
     * thread, read at each stall. */
    volatile unsigned interval_forced;
    /* The latest swap NOP since the previous FLIP_STALL. */
    int      have_swap;
    unsigned swap_interval;
    int      swap_immediate;
    /* The vblank the previous flip was released on, and the interval it
     * asked for (0: IMMEDIATE). */
    int      have_last;
    uint32_t last_flip;
    unsigned last_interval;
    /* A pending hold. */
    int      held;
    uint32_t target;
    uint32_t stall_count;
    uint64_t held_since_ns;
    /* Statistics, for the [GPU] report; the caller resets them. */
    uint32_t holds, timeouts, clock_stops, nonop, iv[4], forced;
    uint64_t held_ns;
} XboxFlipHold;

/* A NO_OPERATION parameter. Returns 1 when it is the swap (software method
 * 1) and was recorded, 0 for anything else, which changes nothing. */
int xbox_FlipHoldSwap(XboxFlipHold *h, uint32_t param);

/* A FLIP_STALL, with the vblank count sampled when the walk that reached it
 * began (a stall reached late in a walk is not taken for a new frame).
 * clock_ok: the count is moving (vblanks on, advanced recently). Returns 1
 * when the flip is now held, 0 when it completes at once. */
int xbox_FlipHoldStall(XboxFlipHold *h, uint32_t count, uint64_t now_ns,
                       int clock_ok);

/* Once per pass of the walker's loop. Returns 1 while the flip is still
 * held, 0 once it is released (or none was pending). */
int xbox_FlipHoldPoll(XboxFlipHold *h, uint32_t count, uint64_t now_ns,
                      int clock_ok);

/* Drop a pending hold without waiting (a walk that lost its place). */
void xbox_FlipHoldCancel(XboxFlipHold *h, uint64_t now_ns);

/* The vblank the title's next flip is due on, for a backend that presents
 * on the title's thread and would otherwise show each frame whenever the
 * title gets to its Swap: the pending hold's target, or the last flip, plus
 * the interval the latest swap asked for. A present that waits for it lands
 * on the vblank, and the stall that follows finds its target reached, so
 * the two never hold the same frame twice. Returns 0 when there is nothing
 * to wait for: no flip yet, IMMEDIATE, or the edge rule (which holds a
 * frame stalled on its target one more vblank). */
int xbox_FlipHoldDue(const XboxFlipHold *h, uint32_t *due);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_FLIP_HOLD_H */
