/*
 * nv2a_wait_stats.h - what the GPU thread waits for, and for how long
 * (RECOMP_GPU_WAIT_LOG=<seconds>).
 *
 * The thread has three loops that wait by looking again: for a submission
 * (idle), for the title to complete a flip, and for the title's handler to
 * answer a software-method trap. This counts each one's time and how long
 * its waits last, whether a submission was announced by D3D's PFB flush just
 * before it, and how often each thing the thread looks at on every turn had
 * anything for it. Counted in memory by the GPU thread alone and written
 * every <seconds>, from the idle loop. Off, each hook is one test.
 *
 * Included by the file that holds the GPU thread only.
 */
#ifndef NV2A_WAIT_STATS_H
#define NV2A_WAIT_STATS_H

#include "platform/host_log.h"
#include "platform/host_time.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WS_WALK = 0, WS_IDLE, WS_FLIP, WS_TRAP, WS_PLACES };

#define WS_BUCKETS 5            /* under 50 us, 200 us, 1 ms, 4 ms, and over */
#define WS_QUICK_NS  50000u     /* a wait this short is over before a sleeper wakes */
#define WS_FLUSH_NS 200000u     /* a flush announces a submission this soon after */

typedef struct {
    uint32_t n[WS_BUCKETS];
    uint64_t ns[WS_BUCKETS];
} WsHist;

static struct {
    int      on;                /* -1 until asked */
    int      where;
    uint64_t period_ns, period_start;
    uint64_t turns[WS_PLACES];
    uint64_t time[WS_PLACES];           /* WS_WALK's is what the others leave */
    WsHist   wait[WS_PLACES];
    /* The idle loop's wait in progress. */
    int      idle_open;
    uint64_t idle_start, idle_counted;  /* the second moves at each report */
    uint64_t flush_ns;                  /* a flush answered while idle; 0: none */
    int      idle_flushed;              /* one was, in this wait */
    /* Submissions that ended an idle wait. */
    uint32_t put_quick, put_flush, put_late_flush, put_no_flush;
    uint64_t gap_sum, gap_max;
    uint32_t flush_alone;               /* no submission within WS_FLUSH_NS */
    /* What each look found. */
    uint32_t flush[WS_PLACES];
    uint32_t ack[8], idle_bit[4], guard;
    uint32_t poll_busy;
    uint64_t poll_ns;
    /* The thread's sleeps. */
    uint32_t naps, naps_woken;
    uint64_t nap_ns, late_sum, late_max;
} ws = { .on = -1 };

/* PFB flushes answered at the title's poll while the GPU thread sleeps:
 * counted by the title's threads. */
static volatile LONG ws_hook_flushes;

static inline int ws_on(void)
{
    if (ws.on < 0) {
        const char *e = getenv("RECOMP_GPU_WAIT_LOG");
        double s = e ? atof(e) : 0;

        ws.on = s > 0;
        ws.period_ns = (uint64_t)(s * 1e9);
        ws.period_start = xbox_HostNowNs();
        if (ws.on)
            xbox_HostLog("  [GPUWAIT] counting the GPU thread's waits, a report"
                         " every %.0f s (RECOMP_GPU_WAIT_LOG)\n", s);
    }
    return ws.on;
}

static void ws_hist(WsHist *h, uint64_t ns)
{
    int b = ns < 50000u ? 0 : ns < 200000u ? 1 : ns < 1000000u ? 2 : ns < 4000000u ? 3 : 4;

    h->n[b]++;
    h->ns[b] += ns;
}

static void ws_hist_line(const char *name, const WsHist *h)
{
    xbox_HostLog("  [GPUWAIT] %s waits: <50us %u (%.1f ms), <200us %u (%.1f ms),"
                 " <1ms %u (%.1f ms), <4ms %u (%.1f ms), longer %u (%.1f ms)\n", name,
                 h->n[0], h->ns[0] / 1e6, h->n[1], h->ns[1] / 1e6, h->n[2], h->ns[2] / 1e6,
                 h->n[3], h->ns[3] / 1e6, h->n[4], h->ns[4] / 1e6);
}

static void ws_report(uint64_t now)
{
    uint64_t span = now - ws.period_start, waited;
    uint32_t after = ws.put_flush;

    if (ws.idle_open) {                 /* the part of it in this report */
        ws.time[WS_IDLE] += now - ws.idle_counted;
        ws.idle_counted = now;
    }
    waited = ws.time[WS_IDLE] + ws.time[WS_FLIP] + ws.time[WS_TRAP];
    xbox_HostLog("  [GPUWAIT] %.1f s: work %.0f ms, idle %.0f ms, flip wait %.0f ms,"
                 " trap wait %.0f ms\n", span / 1e9,
                 span > waited ? (span - waited) / 1e6 : 0.0, ws.time[WS_IDLE] / 1e6,
                 ws.time[WS_FLIP] / 1e6, ws.time[WS_TRAP] / 1e6);
    ws_hist_line("idle", &ws.wait[WS_IDLE]);
    ws_hist_line("flip", &ws.wait[WS_FLIP]);
    ws_hist_line("trap", &ws.wait[WS_TRAP]);
    xbox_HostLog("  [GPUWAIT] submissions after a wait: quick %u, flush before %u"
                 " (gap avg %.1f us, max %.1f us), flush earlier %u, no flush %u;"
                 " flushes alone %u\n", ws.put_quick, after,
                 after ? ws.gap_sum / 1e3 / after : 0.0, ws.gap_max / 1e3,
                 ws.put_late_flush, ws.put_no_flush, ws.flush_alone);
    xbox_HostLog("  [GPUWAIT] flush answered: in the walk %u, idle %u, flip wait %u,"
                 " trap wait %u; turns: idle %llu, flip %llu, trap %llu\n",
                 ws.flush[WS_WALK], ws.flush[WS_IDLE], ws.flush[WS_FLIP], ws.flush[WS_TRAP],
                 (unsigned long long)ws.turns[WS_IDLE], (unsigned long long)ws.turns[WS_FLIP],
                 (unsigned long long)ws.turns[WS_TRAP]);
    xbox_HostLog("  [GPUWAIT] found set: ack table %u %u %u %u %u %u, empty bits"
                 " %u %u, guard %u, back end's poll busy %u (%.1f ms)\n",
                 ws.ack[0], ws.ack[1], ws.ack[2], ws.ack[3], ws.ack[4], ws.ack[5],
                 ws.idle_bit[0], ws.idle_bit[1], ws.guard, ws.poll_busy, ws.poll_ns / 1e6);
    xbox_HostLog("  [GPUWAIT] asleep %.0f ms in %u sleeps, %u ended by a wake"
                 " (running again avg %.1f us, max %.1f us after it); flush answered"
                 " at the title's poll %ld\n", ws.nap_ns / 1e6, ws.naps, ws.naps_woken,
                 ws.naps_woken ? ws.late_sum / 1e3 / ws.naps_woken : 0.0, ws.late_max / 1e3,
                 (long)InterlockedExchange(&ws_hook_flushes, 0));

    ws.naps = ws.naps_woken = 0;
    ws.nap_ns = ws.late_sum = ws.late_max = 0;
    memset(ws.turns, 0, sizeof ws.turns);
    memset(ws.time, 0, sizeof ws.time);
    memset(ws.wait, 0, sizeof ws.wait);
    memset(ws.flush, 0, sizeof ws.flush);
    memset(ws.ack, 0, sizeof ws.ack);
    memset(ws.idle_bit, 0, sizeof ws.idle_bit);
    ws.put_quick = ws.put_flush = ws.put_late_flush = ws.put_no_flush = 0;
    ws.gap_sum = ws.gap_max = 0;
    ws.flush_alone = ws.guard = ws.poll_busy = 0;
    ws.poll_ns = 0;
    ws.period_start = xbox_HostNowNs();     /* the report's own time is nobody's */
    if (ws.idle_open)
        ws.idle_counted = ws.period_start;
}

/* The flush bit was found set and cleared. */
static inline void ws_flush(void)
{
    if (!ws_on())
        return;
    ws.flush[ws.where]++;
    if (ws.where == WS_IDLE) {
        ws.flush_ns = xbox_HostNowNs();
        ws.idle_flushed = 1;
    }
}

/* A turn of the idle loop begins. Returns the time, 0 when off. */
static inline uint64_t ws_idle_turn(void)
{
    uint64_t now;

    if (!ws_on())
        return 0;
    now = xbox_HostNowNs();
    ws.where = WS_IDLE;
    ws.turns[WS_IDLE]++;
    if (!ws.idle_open) {
        ws.idle_open = 1;
        ws.idle_start = ws.idle_counted = now;
        ws.flush_ns = 0;
        ws.idle_flushed = 0;
    }
    if (ws.flush_ns && now - ws.flush_ns > WS_FLUSH_NS) {
        ws.flush_alone++;
        ws.flush_ns = 0;
    }
    if (now - ws.period_start >= ws.period_ns)
        ws_report(now);
    return now;
}

/* The idle loop found a submission: its wait ends, the walk begins. */
static inline void ws_submission(void)
{
    uint64_t now, waited;

    if (!ws_on() || !ws.idle_open)
        return;
    now = xbox_HostNowNs();
    waited = now - ws.idle_start;
    ws.time[WS_IDLE] += now - ws.idle_counted;
    ws_hist(&ws.wait[WS_IDLE], waited);
    if (waited < WS_QUICK_NS) {
        ws.put_quick++;
    } else if (ws.flush_ns) {
        uint64_t gap = now - ws.flush_ns;

        ws.put_flush++;
        ws.gap_sum += gap;
        if (gap > ws.gap_max)
            ws.gap_max = gap;
    } else if (ws.idle_flushed) {
        ws.put_late_flush++;
    } else {
        ws.put_no_flush++;
    }
    ws.idle_open = 0;
    ws.where = WS_WALK;
}

/* A wait inside the walk: the place it begins in, and the place and start
 * time it ends with. */
static inline int ws_wait_begin(int place)
{
    int was = ws.where;

    if (ws_on())
        ws.where = place;
    return was;
}

static inline void ws_wait_turn(void)
{
    if (ws_on())
        ws.turns[ws.where]++;
}

static inline void ws_wait_end(int was, uint64_t start)
{
    uint64_t ns;

    if (!ws_on())
        return;
    ns = xbox_HostNowNs() - start;
    ws.time[ws.where] += ns;
    ws_hist(&ws.wait[ws.where], ns);
    ws.where = was;
}

/* The back end's poll took from `start` (ws_idle_turn's time, or one read
 * since) to now. */
static inline void ws_poll(uint64_t start)
{
    uint64_t ns;

    if (!start)
        return;
    ns = xbox_HostNowNs() - start;
    if (ns >= 5000u) {
        ws.poll_busy++;
        ws.poll_ns += ns;
    }
}

/* A sleep of the thread from `start`: ended by a wake made at `woken_ns`
 * (0: not known), or by its time. */
static inline void ws_nap(uint64_t start, int woken, uint64_t woken_ns)
{
    uint64_t now = xbox_HostNowNs();

    ws.naps++;
    ws.nap_ns += now - start;
    if (woken && woken_ns && now > woken_ns) {
        ws.naps_woken++;
        ws.late_sum += now - woken_ns;
        if (now - woken_ns > ws.late_max)
            ws.late_max = now - woken_ns;
    }
}

#endif /* NV2A_WAIT_STATS_H */
