/*
 * Every ordering of a few swaps (docs/technical/flip-completion.md, test 1).
 *
 * The GPU's side is the toolkit's release rule as it is today
 * (nv2a_flip_hold.c), driven the way nv2a_pb_exec.c drives it. The title's
 * side is a stand-in for XDK D3D: a handler that queues the flip its swap
 * method names, and a vblank routine that completes the flip due at that
 * vblank and writes PGRAPH_INCREMENT. Nothing has a thread or a clock:
 * each thing that can happen is one step, and the search takes the steps
 * in every order, breadth first, so the first sequence that breaks a rule
 * is a shortest one. It is printed step by step.
 *
 * The steps:
 *   gpu      the GPU takes its next command (swap method, increment, stall)
 *   handler  the title's graphics interrupt services the trapped swap
 *   count    the toolkit counts a vblank and raises the title's interrupt
 *   vblank   the title's vblank routine runs
 *   poll     the stalled GPU looks again
 *   wait     100 ms pass with the GPU stalled
 *
 * The rules:
 *   early     the GPU passed a stall before the title completed that flip
 *   overflow  the title's handler was given a swap with its queue full
 *
 * The stand-in was checked against one title's D3D (2026-12-12), read in
 * its recompiled code:
 * - the handler queues the flip for last + interval on the title's own
 *   vblank count, or for the next vblank when that one has passed;
 * - the queue is a ring of QUEUE slots, written at (queued & 1) with no
 *   check for room: a third flip overwrites the oldest one pending, whose
 *   slot then waits for a vblank that has passed, for ever;
 * - the vblank routine adds one to the count and completes the head flip
 *   when the count equals its vblank (equal, not reached), then writes
 *   PGRAPH_INCREMENT;
 * - the title's swap call first waits for the fence of the swap two
 *   before it, so the title is never more than two swaps ahead of the
 *   GPU. That bounds the title, not the GPU: every sequence here is one
 *   the title can submit.
 * Not modelled: IMMEDIATE (the handler completes that flip itself), a
 * trap the title does not service, a lost vblank interrupt, the title's
 * adjustment of its vblank count to the field in interlaced modes, the
 * segment scan (which does not stop at a held flip).
 *
 * Plain run: the outcome must be what today's rule is known to give
 * (expected[] below), so a change in either direction shows. --strict:
 * any broken rule fails, which is what the reworked rule has to pass.
 */
#include "nv2a_flip_hold.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS      1000000ull
#define QUEUE   2               /* flips the title's queue holds */
#define MAXQ    4

enum { GPU_RUN, GPU_TRAP, GPU_STALL };
enum { EV_GPU, EV_HANDLER, EV_COUNT, EV_VBLANK, EV_POLL, EV_WAIT, EV_N };
enum { R_EARLY = 1, R_OVERFLOW = 2 };

typedef struct {
    int swaps;          /* swaps the title has submitted */
    int interval;       /* what each asks for */
    int waits;          /* 100 ms waits allowed in one sequence */
    int vblanks;        /* vblanks allowed in one sequence */
    int per_segment;    /* each swap its own segment (its own walk) */
    int warm;           /* start after a first swap the title has completed */
} Config;

typedef struct {
    XboxFlipHold h;
    uint64_t now;
    /* the GPU */
    int gpu, pc;                /* pc: 3 commands a swap */
    uint32_t walk_vbl;
    int passed;                 /* stalls it has gone past */
    /* the toolkit's clock */
    uint32_t count;
    int irq;                    /* the title's vblank interrupt is pending */
    /* the title */
    uint32_t t_count, t_last;
    uint32_t q[MAXQ];
    int qn;
    int completed;              /* flips completed = PGRAPH_INCREMENT writes */
    /* budgets used */
    int waited, vbl;
    int broken;                 /* rules broken on the way here */
} State;

static uint32_t swap_param(unsigned interval)
{
    return ((0x005E8000u | interval) << 5) | 1u;
}

static void feed(State *s)
{
    xbox_FlipHoldIncrements(&s->h, (uint32_t)s->completed, 1);
}

/* Only differences of times matter, and no statistics: one form a state. */
static void normalise(State *s)
{
    XboxFlipHold *h = &s->h;

    if (h->held) {
        s->now -= h->held_since_ns;
        if (s->now > 200 * MS)
            s->now = 200 * MS;
    } else {
        s->now = 0;
    }
    h->held_since_ns = 0;
    h->holds = h->timeouts = h->clock_stops = h->nonop = h->forced = 0;
    h->early = 0;
    h->iv[0] = h->iv[1] = h->iv[2] = h->iv[3] = 0;
    h->held_ns = 0;
}

static void pass_stall(State *s, FILE *say)
{
    s->passed++;
    s->gpu = GPU_RUN;
    if (s->completed < s->passed) {
        s->broken |= R_EARLY;
        if (say)
            fprintf(say, "        EARLY: flip %d is not completed (the title"
                    " has completed %d)\n", s->passed, s->completed);
    }
}

/* One step. 0: it cannot happen in this state. */
static int step(State *s, int ev, const Config *c, FILE *say)
{
    int k = s->pc / 3 + 1;      /* the swap the GPU is in */

    switch (ev) {
    case EV_GPU:
        if (s->gpu != GPU_RUN || s->pc >= 3 * c->swaps)
            return 0;
        switch (s->pc % 3) {
        case 0:
            if (s->pc == 0 || c->per_segment)
                s->walk_vbl = s->count;
            s->gpu = GPU_TRAP;
            if (say)
                fprintf(say, "  gpu      swap %d's method traps to the title\n", k);
            return 1;                       /* taken once the handler is done */
        case 1:
            if (say)
                fprintf(say, "  gpu      swap %d's FLIP_INCREMENT_WRITE\n", k);
            break;
        default:
            feed(s);
            if (xbox_FlipHoldStall(&s->h, s->walk_vbl, s->now, 1)) {
                s->gpu = GPU_STALL;
                if (say)
                    fprintf(say, "  gpu      swap %d's FLIP_STALL: held (%s)\n", k,
                            s->h.by_inc ? "for the title's increment"
                                        : "for the vblank count");
            } else {
                if (say)
                    fprintf(say, "  gpu      swap %d's FLIP_STALL: passes at once\n", k);
                pass_stall(s, say);
            }
            break;
        }
        s->pc++;
        return 1;

    case EV_HANDLER:
        if (s->gpu != GPU_TRAP)
            return 0;
        if (s->qn >= QUEUE) {
            s->broken |= R_OVERFLOW;
            if (say)
                fprintf(say, "  handler  swap %d: OVERFLOW, the title's queue"
                        " already holds %d flips\n", k, s->qn);
        } else {
            uint32_t at = s->t_last + (uint32_t)c->interval;

            if ((int32_t)(at - (s->t_count + 1u)) < 0)
                at = s->t_count + 1u;
            s->q[s->qn++] = at;
            s->t_last = at;
            if (say)
                fprintf(say, "  handler  swap %d queued for the title's vblank %u"
                        " (%d queued)\n", k, at, s->qn);
        }
        xbox_FlipHoldSwap(&s->h, swap_param((unsigned)c->interval));
        s->gpu = GPU_RUN;
        s->pc++;
        return 1;

    case EV_COUNT:
        if (s->irq || s->vbl >= c->vblanks)
            return 0;
        s->vbl++;
        s->count++;
        s->irq = 1;
        if (say)
            fprintf(say, "  count    the toolkit's vblank count is %u; the title's"
                    " interrupt is pending\n", s->count);
        return 1;

    case EV_VBLANK:
        if (!s->irq)
            return 0;
        s->irq = 0;
        s->t_count++;
        if (s->qn && s->q[0] == s->t_count) {
            memmove(s->q, s->q + 1, sizeof s->q - sizeof s->q[0]);
            s->q[MAXQ - 1] = 0;
            s->qn--;
            s->completed++;
            if (say)
                fprintf(say, "  vblank   the title's vblank %u: flip %d completed,"
                        " PGRAPH_INCREMENT written\n", s->t_count, s->completed);
        } else if (say) {
            fprintf(say, "  vblank   the title's vblank %u: no flip due\n",
                    s->t_count);
        }
        return 1;

    case EV_POLL:
        if (s->gpu != GPU_STALL)
            return 0;
        feed(s);
        if (xbox_FlipHoldPoll(&s->h, s->count, s->now, 1))
            return 0;                       /* still held: nothing changed */
        if (say)
            fprintf(say, "  poll     the stall of swap %d ends\n", s->passed + 1);
        pass_stall(s, say);
        return 1;

    case EV_WAIT:
        if (s->gpu != GPU_STALL || s->waited >= c->waits)
            return 0;
        s->waited++;
        s->now += 100 * MS;
        if (say)
            fprintf(say, "  wait     100 ms pass, the GPU still stalled\n");
        return 1;
    }
    return 0;
}

/* Where a sequence starts: nothing yet, or (warm) one swap gone through in
 * the plain order, its flip completed, so the title's increments release
 * the stalls from here on. What that first swap broke is not counted. */
static void start(State *s, const Config *c)
{
    static const int first[] = { EV_GPU, EV_HANDLER, EV_GPU, EV_GPU };
    size_t i;

    memset(s, 0, sizeof *s);
    if (!c->warm)
        return;
    for (i = 0; i < sizeof first / sizeof first[0]; i++)
        step(s, first[i], c, NULL);
    while (s->completed < 1) {
        step(s, EV_COUNT, c, NULL);
        step(s, EV_VBLANK, c, NULL);
        step(s, EV_POLL, c, NULL);
    }
    s->broken = 0;
    s->vbl = 0;
    normalise(s);
}

/* The search: every state reached is kept once, with how it was reached. */
typedef struct {
    State s;
    uint32_t parent;
    uint8_t ev;
} Node;

static Node *nodes;
static uint32_t n_nodes, cap_nodes;
static uint32_t *table;
static uint32_t table_size;

static uint32_t hash_state(const State *s)
{
    const unsigned char *p = (const unsigned char *)s;
    uint32_t h = 2166136261u;
    size_t i;

    for (i = 0; i < sizeof *s; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

/* 1: new, added. */
static int add(const State *s, uint32_t parent, int ev)
{
    uint32_t i = hash_state(s) & (table_size - 1);

    while (table[i]) {
        if (!memcmp(&nodes[table[i] - 1].s, s, sizeof *s))
            return 0;
        i = (i + 1) & (table_size - 1);
    }
    if (n_nodes == cap_nodes) {
        fprintf(stderr, "flip_protocol: more than %u states\n", cap_nodes);
        exit(2);
    }
    memcpy(&nodes[n_nodes].s, s, sizeof *s);
    nodes[n_nodes].parent = parent;
    nodes[n_nodes].ev = (uint8_t)ev;
    table[i] = ++n_nodes;
    return 1;
}

static void print_path(uint32_t node, const Config *c)
{
    int evs[256], n = 0, i;
    State s;

    while (node && n < 256) {
        evs[n++] = nodes[node].ev;
        node = nodes[node].parent;
    }
    start(&s, c);
    if (c->warm)
        printf("  (after a first swap, completed at the title's vblank %u)\n",
               s.t_count);
    for (i = n - 1; i >= 0; i--) {
        step(&s, evs[i], c, stdout);
        normalise(&s);
    }
}

typedef struct {
    int broken;                 /* rules some sequence breaks */
    int max_queue;              /* most flips queued in the title */
    int max_lead;               /* most stalls passed beyond completed flips */
    uint32_t states;
} Result;

static Result explore(const Config *c, int show)
{
    Result r = { 0, 0, 0, 0 };
    uint32_t first[3] = { 0, 0, 0 };
    uint32_t i;
    State root;

    n_nodes = 0;
    memset(table, 0, table_size * sizeof *table);
    start(&root, c);
    add(&root, 0, 0);
    for (i = 0; i < n_nodes; i++) {
        int ev;

        /* The title lost a flip: what follows is no longer the protocol. */
        if (nodes[i].s.broken & R_OVERFLOW)
            continue;
        for (ev = 0; ev < EV_N; ev++) {
            State s;
            int was;

            memcpy(&s, &nodes[i].s, sizeof s);
            was = s.broken;
            if (!step(&s, ev, c, NULL))
                continue;
            normalise(&s);
            if (!add(&s, i, ev))
                continue;
            if (s.qn > r.max_queue)
                r.max_queue = s.qn;
            if (s.passed - s.completed > r.max_lead)
                r.max_lead = s.passed - s.completed;
            if ((s.broken & ~was & R_EARLY) && !first[R_EARLY])
                first[R_EARLY] = n_nodes - 1;
            if ((s.broken & ~was & R_OVERFLOW) && !first[R_OVERFLOW])
                first[R_OVERFLOW] = n_nodes - 1;
            r.broken |= s.broken;
        }
    }
    r.states = n_nodes;
    printf("  %u states; most flips queued in the title %d; the GPU at most"
           " %d flip(s) ahead of the title\n", r.states, r.max_queue, r.max_lead);
    if (first[R_EARLY]) {
        printf("  EARLY, a shortest sequence:\n");
        if (show)
            print_path(first[R_EARLY], c);
    } else {
        printf("  early: never\n");
    }
    if (first[R_OVERFLOW]) {
        printf("  OVERFLOW, a shortest sequence:\n");
        if (show)
            print_path(first[R_OVERFLOW], c);
    } else {
        printf("  overflow: never\n");
    }
    return r;
}

int main(int argc, char **argv)
{
    /* What today's rule gives, found by this test (2026-12-12):
     * - The first stall passes at once and its flip's increment is kept
     *   for the second, so every stall is released by the flip before its
     *   own: the GPU runs one flip ahead for good, and the title's queue
     *   is full (QUEUE flips) whenever a stall is held.
     * - From there one 100 ms wait lets a stall go with QUEUE flips
     *   queued, and the next swap overflows.
     * - Before the first increment the vblank count releases the stalls,
     *   and three swaps can reach the title with none completed. */
    static const struct {
        const char *name;
        Config c;
        int expected;
    } runs[] = {
        { "from the first swap, interval 1, one segment",
          { 4, 1, 0, 6, 0, 0 }, R_EARLY | R_OVERFLOW },
        { "from the first swap, interval 1, a segment a swap",
          { 4, 1, 0, 6, 1, 0 }, R_EARLY | R_OVERFLOW },
        { "from the first swap, interval 2, a segment a swap",
          { 4, 2, 0, 8, 1, 0 }, R_EARLY | R_OVERFLOW },
        { "after the first flip, interval 1, no 100 ms wait",
          { 5, 1, 0, 6, 1, 1 }, R_EARLY },
        { "after the first flip, interval 2, no 100 ms wait",
          { 5, 2, 0, 8, 1, 1 }, R_EARLY },
        { "after the first flip, interval 1, one 100 ms wait",
          { 5, 1, 1, 6, 1, 1 }, R_EARLY | R_OVERFLOW },
        { "after the first flip, interval 2, one 100 ms wait",
          { 5, 2, 1, 8, 1, 1 }, R_EARLY | R_OVERFLOW },
    };
    int strict = argc > 1 && !strcmp(argv[1], "--strict");
    int failures = 0;
    size_t i;

    cap_nodes = 1u << 18;
    table_size = 1u << 19;
    nodes = malloc((size_t)cap_nodes * sizeof *nodes);
    table = malloc((size_t)table_size * sizeof *table);
    if (!nodes || !table)
        return 2;

    for (i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        Result r;
        int ok;

        printf("flip protocol: %s (%d swaps, up to %d vblanks)\n", runs[i].name,
               runs[i].c.swaps, runs[i].c.vblanks);
        r = explore(&runs[i].c, 1);
        ok = strict ? !r.broken : r.broken == runs[i].expected;
        printf("  %s\n", ok ? (strict ? "PASS" : "PASS (as today's rule is"
                                                 " known to behave)")
                            : "FAIL");
        if (!ok)
            failures++;
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
