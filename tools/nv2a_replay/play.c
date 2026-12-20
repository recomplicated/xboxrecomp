/*
 * One pass over the capture: each word to the executor as the walker gave
 * it, saved memory and registers put back where they were, flips and draws
 * counted, and --skip's draws left out.
 */
#include <stdlib.h>
#include <string.h>

#include "nv2a_capture.h"
#include "replay.h"

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n);
extern int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param);

uint32_t g_draw;
uint32_t g_batches, g_vertices;

/* ---- walk and transform: the executor stops at batches ------------------ */

static int s_transform;
static uint32_t s_max;
static Nv2aVshOutput *s_out;

static void take_batch(const Nv2aRawBatch *b)
{
    g_batches++;
    g_vertices += b->index_count;
    if (s_transform) {
        if (b->index_count > s_max) {
            s_max = b->index_count;
            s_out = (Nv2aVshOutput *)realloc(s_out, s_max * sizeof *s_out);
            if (!s_out)
                exit(2);
        }
        nv2a_batch_transform(0, b->index_count, s_out);
    }
}

static void take_clear(const Nv2aTarget *t, const Nv2aRenderState *rs,
                       const Nv2aRawClear *c)
{
    (void)t; (void)rs; (void)c;
}

static void take_blit(const Nv2aBlit *b) { (void)b; }

static Nv2aBackend s_taker;

void play_take_batches(int transform)
{
    s_transform = transform;
    s_taker = *nv2a_backend_software();
    s_taker.draw = take_batch;
    s_taker.clear = take_clear;
    s_taker.blit = take_blit;
    nv2a_backend_register(&s_taker);
}

/* ---- --skip ------------------------------------------------------------- */

#define SKIPS 64
static struct { uint32_t frame, first, last; } s_skip[SKIPS];   /* frame ~0u: every */
static uint32_t s_skips;

/* "frame:first[-last]" lists, comma-separated; frame may be '*'. */
int play_skip(const char *s)
{
    char *end;

    while (*s && s_skips < SKIPS) {
        uint32_t frame = ~0u, first, last;

        if (*s == '*')
            end = (char *)s + 1;
        else
            frame = (uint32_t)strtoul(s, &end, 10);
        if (end == s || *end != ':')
            return 0;
        s = end + 1;
        first = last = (uint32_t)strtoul(s, &end, 10);
        if (end == s)
            return 0;
        if (*end == '-') {
            s = end + 1;
            last = (uint32_t)strtoul(s, &end, 10);
            if (end == s || last < first)
                return 0;
        }
        s_skip[s_skips].frame = frame;
        s_skip[s_skips].first = first;
        s_skip[s_skips++].last = last;
        if (*end == ',')
            end++;
        else if (*end)
            return 0;
        s = end;
    }
    return !*s;
}

static int skipped(uint32_t frame, uint32_t draw)
{
    uint32_t i;

    for (i = 0; i < s_skips; i++)
        if ((s_skip[i].frame == ~0u || s_skip[i].frame == frame)
            && draw >= s_skip[i].first && draw <= s_skip[i].last)
            return 1;
    return 0;
}

/* ---- the pushbuffer as the walk read it ---------------------------------- */

/* Its words go back where they were and the game's walk (nv2a_pb_scan.c) takes
 * them up to each PUT the title gave, so packets, jumps and walks are the
 * title's own. Memory saved during a walk goes back before it: a range saved
 * again with other bytes since the last PUT is a change the commands before it
 * must not see, so the walk goes up to the word under way first. */
int g_play_words;
uint32_t g_walk_splits;

#define WALK_MEM 512
static struct { uint32_t va, bytes; } s_walk_mem[WALK_MEM];
static uint32_t s_walk_mems, s_walk_end, s_walk_last;
static int s_walk_open;                 /* words put back that no walk took */

static void walk_to(uint32_t put)
{
    nv2a_pb_scan(put);
    s_walk_open = 0;
    s_walk_mems = 0;
}

static void walk_words(uint32_t pa, const uint32_t *p, uint32_t n)
{
    memcpy(g_mem + (0x80000000u | pa), p, 4 * (size_t)n);
    s_walk_last = pa + 4 * (n - 1);
    s_walk_end = pa + 4 * n;
    s_walk_open = 1;
}

static void walk_memory(uint32_t va, const uint8_t *p, uint32_t bytes)
{
    uint32_t i;

    if (s_walk_open && memcmp(g_mem + va, p, bytes) != 0)
        for (i = 0; i < s_walk_mems; i++)
            if (va < s_walk_mem[i].va + s_walk_mem[i].bytes
                && s_walk_mem[i].va < va + bytes) {
                walk_to(s_walk_last);
                g_walk_splits++;
                break;
            }
    if (s_walk_open && s_walk_mems < WALK_MEM) {
        s_walk_mem[s_walk_mems].va = va;
        s_walk_mem[s_walk_mems++].bytes = bytes;
    }
}

/* The records a walked pass plays, found once: not the frames' WORDs, which
 * would otherwise be most of what a pass reads, and RINGs that go on where the
 * last left off as one (the walk gives most words one at a time). */
typedef struct {
    size_t at;                          /* the record; 0 past the last */
    uint32_t pa, n;                     /* a RING: its words, from s_ring[first] */
    size_t first;
} Planned;
static Planned *s_plan;
static size_t s_plans;
static uint32_t *s_ring;

static const Planned *plan_at(size_t k)
{
    static const Planned end;

    if (!s_plan) {
        size_t at, next, room = 1024, words = 0, used = 0;
        uint32_t type;
        int in_state = 1;

        for (at = CAPTURE_FIRST; (type = capture_record(at, &next)) != 0; at = next)
            if (type == NV2A_CAPTURE_RING)
                words += capture_u32(at + 8);
        s_ring = (uint32_t *)malloc((words + 1) * 4);
        s_plan = (Planned *)malloc(room * sizeof *s_plan);
        for (at = CAPTURE_FIRST; s_plan && s_ring && (type = capture_record(at, &next)) != 0;
             at = next) {
            Planned *last = s_plans ? &s_plan[s_plans - 1] : NULL;

            if (type == NV2A_CAPTURE_STATE_BEGIN)
                in_state = 1;
            else if (type == NV2A_CAPTURE_STATE_END)
                in_state = 0;
            if (type == NV2A_CAPTURE_WORD && !in_state)
                continue;
            if (type == NV2A_CAPTURE_RING) {
                uint32_t pa = capture_u32(at + 4), n = capture_u32(at + 8);

                memcpy(s_ring + used, capture_at(at + 12), 4 * (size_t)n);
                if (last && last->n && last->pa + 4 * last->n == pa) {
                    last->n += n;
                    used += n;
                    continue;
                }
            }
            if (s_plans == room)
                s_plan = (Planned *)realloc(s_plan, (room *= 2) * sizeof *s_plan);
            if (!s_plan)
                break;
            s_plan[s_plans].at = at;
            s_plan[s_plans].n = 0;
            if (type == NV2A_CAPTURE_RING) {
                s_plan[s_plans].pa = capture_u32(at + 4);
                s_plan[s_plans].n = capture_u32(at + 8);
                s_plan[s_plans].first = used;
                used += s_plan[s_plans].n;
            }
            s_plans++;
        }
        if (!s_plan || !s_ring)
            exit(2);
    }
    return k < s_plans ? &s_plan[k] : &end;
}

/* ---- a pass ------------------------------------------------------------- */

double play(const PlayHooks *hooks, uint32_t *words)
{
    size_t at, next;
    uint32_t type, flips = g_flips;
    double spent = 0.0, from = now_ms();
    int setting_up = 0, skipping = 0, in_state = 1;
    int walked = capture_walked() && !g_play_words;
    uint32_t first_flip = g_flips, frame = 0, draws = 0;
    size_t k = 0;                       /* walked: the plan's record */

    if (walked) {                       /* the walk executes only when asked */
#if defined(_WIN32)
        _putenv("RECOMP_PB_EXEC=1");
#else
        setenv("RECOMP_PB_EXEC", "1", 1);
#endif
    }
    *words = 0;
    g_draw = ~0u;
    hooks->frame_start(0);
    for (at = walked ? plan_at(0)->at : CAPTURE_FIRST;
         at && (type = capture_record(at, &next)) != 0;
         at = walked ? plan_at(++k)->at : next) {
        if (g_flips != flips) {                 /* the frame just shown */
            spent += now_ms() - from;
            hooks->frame_shown(frame);
            from = now_ms();
            frame = g_flips - first_flip;
            draws = 0;
            g_draw = ~0u;
            hooks->frame_start(frame);
        }
        flips = g_flips;
        if (type == NV2A_CAPTURE_WORD && capture_u32(at + 4) == 0
            && capture_u32(at + 8) == 0x17FC) {
            if (capture_u32(at + 12)) {         /* a draw begins: numbered from 0 */
                g_draw = draws++;
                skipping = skipped(frame, g_draw);
            } else if (skipping) {
                skipping = 0;
                continue;
            }
        }
        if (skipping)                           /* --skip: up to its END */
            continue;
        if (walked && type == NV2A_CAPTURE_WORD && !in_state) {
            continue;                           /* the walk executes it */
        } else if (type == NV2A_CAPTURE_WALK_STATE && walked) {
            Nv2aPbWalkState st;

            memcpy(&st, capture_at(at + 4), sizeof st);
            nv2a_pb_walk_set_state(&st);
        } else if (type == NV2A_CAPTURE_RING && walked) {
            const Planned *r = plan_at(k);

            walk_words(r->pa, s_ring + r->first, r->n);
            *words += setting_up ? 0 : r->n;
        } else if (type == NV2A_CAPTURE_PUT && walked) {
            walk_to(capture_u32(at + 4));
        } else if (type == NV2A_CAPTURE_WORD) {
            uint32_t subch = capture_u32(at + 4), method = capture_u32(at + 8);
            uint32_t param = capture_u32(at + 12), p[128], n;
            size_t after;

            if (subch == 0 && (method == 0x1800 || method == 0x1808 || method == 0x1818)
                && (n = capture_run(at, method, p, 128, &after)) > 1
                && nv2a_pb_exec_run(method, p, n)) {
                next = after;
                *words += setting_up ? 0 : n;
                continue;
            }
            if (!(subch == 0 && method >= 0x0B80u && method < 0x0C00u
                  && nv2a_pb_exec_constant_word(method, param)))
                nv2a_pb_exec_method(subch, method, param);
            hooks->after_word();
            *words += !setting_up;
        } else if (type == NV2A_CAPTURE_MEM) {
            if (walked)
                walk_memory(capture_u32(at + 4), capture_at(at + 12), capture_u32(at + 8));
            if (!setting_up)
                spent += now_ms() - from;
            memcpy(g_mem + capture_u32(at + 4), capture_at(at + 12), capture_u32(at + 8));
            from = now_ms();
        } else if (type == NV2A_CAPTURE_REGS) {
            replay_regs(capture_u32(at + 4), capture_at(at + 12), capture_u32(at + 8));
        } else if (type == NV2A_CAPTURE_STATE_BEGIN) {
            if (s_walk_open)                    /* the frame's last words */
                walk_to(s_walk_end);
            spent += now_ms() - from;
            setting_up = 1;
            in_state = 1;
        } else if (type == NV2A_CAPTURE_STATE_END && setting_up) {
            setting_up = 0;
            in_state = 0;
            from = now_ms();
        } else if (type == NV2A_CAPTURE_STATE_END) {
            in_state = 0;
            spent = 0.0;
            *words = 0;
            g_batches = g_vertices = 0;
            from = now_ms();
        }
    }
    if (s_walk_open)                            /* the last flip's words */
        walk_to(s_walk_end);
    spent += now_ms() - from;
    if (g_flips != flips)
        hooks->frame_shown(frame);
    return spent;
}
