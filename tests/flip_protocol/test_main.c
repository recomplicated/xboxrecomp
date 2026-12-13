/*
 * Every ordering of a few swaps (docs/technical/flip-completion.md, test 1).
 *
 * The GPU's side is the flip indices (nv2a_flip_counters.h): the write
 * index moves at FLIP_INCREMENT_WRITE, the read index when the title
 * writes PGRAPH_INCREMENT, and FLIP_STALL waits while they are equal. The
 * title's side is a stand-in for XDK D3D: a handler that queues the flip
 * its swap method names, and a vblank routine that completes the flip due
 * at that vblank and writes PGRAPH_INCREMENT. Nothing has a thread or a
 * clock: each thing that can happen is one step, and the search takes the
 * steps in every order, breadth first, so the first sequence that breaks
 * a rule is a shortest one. It is printed step by step.
 *
 * The steps:
 *   gpu      the GPU takes its next command (swap method, increment, stall)
 *   handler  the title's graphics interrupt services the trapped swap
 *   count    a vblank: the title's interrupt is raised
 *   vblank   the title's vblank routine runs
 *   poll     the stalled GPU looks again
 *
 * The rules:
 *   ahead     the GPU passed a stall with modulo - 1 flips or more not
 *             completed: the console passes the first stall of three
 *             buffers at once and no other
 *   overflow  the title's handler was given a swap with its queue full
 *   stuck     from some state reached, the plain order of events (the GPU
 *             as far as it goes, then a vblank, again and again) no longer
 *             completes every flip
 *
 * The indices start as D3D sets them: read 0, write 1. The console's
 * outcomes for these runs are in the GPU lab title's swap.flow cases.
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
 * adjustment of its vblank count to the field in interlaced modes.
 */
#include "nv2a_flip_counters.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QUEUE   2               /* flips the title's queue holds */
#define MAXQ    4

enum { GPU_RUN, GPU_TRAP, GPU_STALL };
enum { EV_GPU, EV_HANDLER, EV_COUNT, EV_VBLANK, EV_POLL, EV_N };
enum { R_AHEAD = 1, R_OVERFLOW = 2, R_STUCK = 4 };

typedef struct {
    int swaps;          /* swaps the title has submitted */
    int interval;       /* what each asks for */
    int modulo;         /* the flip modulo: the title's buffers */
    int vblanks;        /* vblanks allowed in one sequence */
} Config;

typedef struct {
    /* the GPU */
    uint32_t surface;           /* PGRAPH_SURFACE: the flip indices */
    int gpu, pc;                /* pc: 3 commands a swap */
    int passed;                 /* stalls it has gone past */
    int irq;                    /* the title's vblank interrupt is pending */
    /* the title */
    uint32_t t_count, t_last;
    uint32_t q[MAXQ];
    int qn;
    int completed;              /* flips completed = PGRAPH_INCREMENT writes */
    /* budgets used */
    int vbl;
    int broken;                 /* rules broken on the way here */
} State;

static void pass_stall(State *s, const Config *c, FILE *say)
{
    s->passed++;
    s->gpu = GPU_RUN;
    if (s->passed - s->completed > c->modulo - 2) {
        s->broken |= R_AHEAD;
        if (say)
            fprintf(say, "        AHEAD: %d stalls passed, the title has"
                    " completed %d flips\n", s->passed, s->completed);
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
            s->gpu = GPU_TRAP;
            if (say)
                fprintf(say, "  gpu      swap %d's method traps to the title\n", k);
            return 1;                       /* taken once the handler is done */
        case 1:
            s->surface = nv2a_flip_increment_write(s->surface);
            if (say)
                fprintf(say, "  gpu      swap %d's FLIP_INCREMENT_WRITE\n", k);
            break;
        default:
            if (nv2a_flip_stalled(s->surface)) {
                s->gpu = GPU_STALL;
                if (say)
                    fprintf(say, "  gpu      swap %d's FLIP_STALL: waits\n", k);
            } else {
                if (say)
                    fprintf(say, "  gpu      swap %d's FLIP_STALL: passes at once\n", k);
                pass_stall(s, c, say);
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
        s->gpu = GPU_RUN;
        s->pc++;
        return 1;

    case EV_COUNT:
        if (s->irq || s->vbl >= c->vblanks)
            return 0;
        s->vbl++;
        s->irq = 1;
        if (say)
            fprintf(say, "  count    a vblank: the title's interrupt is pending\n");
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
            s->surface = nv2a_flip_increment_read(s->surface);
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
        if (nv2a_flip_stalled(s->surface))
            return 0;                       /* still stalled: nothing changed */
        if (say)
            fprintf(say, "  poll     the stall of swap %d ends\n", s->passed + 1);
        pass_stall(s, c, say);
        return 1;
    }
    return 0;
}

/* Where a sequence starts: the indices as D3D sets them. */
static void start(State *s, const Config *c)
{
    memset(s, 0, sizeof *s);
    s->surface = nv2a_flip_set(0, NV2A_FLIP_MODULO_SHIFT, (uint32_t)c->modulo);
    s->surface = nv2a_flip_set(s->surface, NV2A_FLIP_WRITE_SHIFT, 1);
}

/* From here, does the plain order of events complete every flip? */
static int finishes(const State *from, const Config *c)
{
    State s;
    int round;

    memcpy(&s, from, sizeof s);
    for (round = 0; round < 4 * c->swaps * (c->interval + 1) + 8; round++) {
        while (step(&s, EV_GPU, c, NULL) || step(&s, EV_HANDLER, c, NULL)
               || step(&s, EV_POLL, c, NULL))
            ;
        if (s.completed == c->swaps && s.passed == c->swaps)
            return 1;
        s.vbl = 0;                          /* not the search's budget */
        step(&s, EV_VBLANK, c, NULL);       /* one already pending */
        step(&s, EV_COUNT, c, NULL);
        step(&s, EV_VBLANK, c, NULL);
    }
    return 0;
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
    for (i = n - 1; i >= 0; i--)
        step(&s, evs[i], c, stdout);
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
    uint32_t first[5] = { 0, 0, 0, 0, 0 };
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
            if (!add(&s, i, ev))
                continue;
            if (s.qn > r.max_queue)
                r.max_queue = s.qn;
            if (s.passed - s.completed > r.max_lead)
                r.max_lead = s.passed - s.completed;
            if ((s.broken & ~was & R_AHEAD) && !first[R_AHEAD])
                first[R_AHEAD] = n_nodes - 1;
            if ((s.broken & ~was & R_OVERFLOW) && !first[R_OVERFLOW])
                first[R_OVERFLOW] = n_nodes - 1;
            r.broken |= s.broken;
        }
        if (!finishes(&nodes[i].s, c)) {
            r.broken |= R_STUCK;
            if (!first[R_STUCK])
                first[R_STUCK] = i;
        }
    }
    r.states = n_nodes;
    printf("  %u states; most flips queued in the title %d; the GPU at most"
           " %d flip(s) ahead of the title\n", r.states, r.max_queue, r.max_lead);
    if (first[R_AHEAD]) {
        printf("  AHEAD, a shortest sequence:\n");
        if (show)
            print_path(first[R_AHEAD], c);
    } else {
        printf("  ahead: never\n");
    }
    if (first[R_STUCK]) {
        printf("  STUCK, after:\n");
        if (show)
            print_path(first[R_STUCK], c);
    } else {
        printf("  stuck: never\n");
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
    /* Three buffers and two, as the console was measured. */
    static const struct {
        const char *name;
        Config c;
        int max_queue, max_lead;    /* what the console showed */
    } runs[] = {
        { "three buffers, interval 1", { 5, 1, 3, 12 }, 2, 1 },
        { "three buffers, interval 2", { 5, 2, 3, 16 }, 2, 1 },
        { "three buffers, interval 3", { 4, 3, 3, 20 }, 2, 1 },
        { "two buffers, interval 1",   { 5, 1, 2, 12 }, 1, 0 },
        { "two buffers, interval 2",   { 5, 2, 2, 16 }, 1, 0 },
    };
    int failures = 0;
    size_t i;

    (void)argc;
    (void)argv;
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
        ok = !r.broken && r.max_queue == runs[i].max_queue
             && r.max_lead == runs[i].max_lead;
        printf("  %s\n", ok ? "PASS" : "FAIL");
        if (!ok)
            failures++;
    }
    /* The forced flip interval: the swap's software method (the low five
     * bits 1) carries the frame buffer's address over IMMEDIATE (bit 8) and
     * the interval (bits 5-7). Forced, the interval is replaced and
     * IMMEDIATE dropped, in the value the title's handler will read; the
     * address and every other method are left. */
    {
        const uint32_t fb = 0x03C00000u << 5;
        int ok;

        printf("forced flip interval\n");
        ok = nv2a_swap_force_interval(fb | (2u << 5) | 1u, 0) == (fb | (2u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (2u << 5) | 1u, 1) == (fb | (1u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (1u << 5) | 1u, 2) == (fb | (2u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (1u << 5) | 1u, 3) == (fb | (3u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (8u << 5) | 1u, 1) == (fb | (1u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (9u << 5) | 1u, 2) == (fb | (2u << 5) | 1u)
             && nv2a_swap_force_interval(fb | (2u << 5) | 5u, 1) == (fb | (2u << 5) | 5u)
             && nv2a_swap_force_interval(0, 1) == 0
             && nv2a_swap_force_interval(fb | (2u << 5) | 1u, 4) == (fb | (2u << 5) | 1u);
        printf("  %s\n", ok ? "PASS" : "FAIL");
        if (!ok)
            failures++;
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
