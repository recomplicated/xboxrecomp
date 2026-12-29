/*
 * The pushbuffer walk: reads the commands a title submits the way the GPU's
 * DMA engine does, up to DMA_PUT, and moves DMA_GET as it goes.
 *
 * Each method goes to the executor (nv2a_pb_exec.c) under RECOMP_PB_EXEC.
 * RECOMP_BRINGUP also counts the methods by (subchannel, method), an
 * inventory of what a title asks for, printed with the walk's report.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>

#include "guest_guard.h"
#include "platform/bringup.h"
#include "nv2a_capture.h"
#include "../platform/host_log.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_walks;
static uint32_t s_tot_calls;

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param);
extern int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n);
extern uint32_t nv2a_pb_exec_imm_run(uint32_t method, const uint32_t *p, uint32_t n);
extern int nv2a_pb_exec_imm_span(uint32_t method, uint32_t count);
extern void nv2a_pb_exec_report(void);

/* One word to the executor. SET_TRANSFORM_CONSTANT words, the bulk of a
 * skinning title's stream, take the executor's short path (see
 * nv2a_pb_exec_constant_word). */
static void exec_word(uint32_t subch, uint32_t method, uint32_t param)
{
    if (subch == 0 && method >= 0x0B80u && method < 0x0C00u
            && nv2a_pb_exec_constant_word(method, param))
        return;
    nv2a_pb_exec_method(subch, method, param);
}
static int s_exec_enabled = -1;
static int s_scan_enabled = -1;

/* Clears the NV2A request bits (nv2a_device.c); called every 256
 * words while executing, so kickoffs are answered mid-walk. */
extern void xbox_Nv2aAckBusyBits(void);
static uint32_t s_ack_tick;
/* The kickoff's PFB flush bit alone is answered at every command (D3D spins on
 * it). */
extern void xbox_Nv2aAckKickoff(void);

/* Either switch, read once. The answer "not set" has to be cached as well as
 * "set": this runs on every pass of the NV2A poll loop, and on the default
 * path -- neither switch set -- a cache that only remembered "set" called
 * getenv on every pass, which walks the whole environment. */
static int pb_walk_enabled(void)
{
    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    if (s_scan_enabled < 0)
        s_scan_enabled = xbox_BringupMs() != 0;
    return s_exec_enabled || s_scan_enabled;
}

/* Slot + 1 of each (subchannel, method) in s_seen. note() runs for every
 * pushbuffer word, so a linear search here was the executor's largest cost
 * (about 40% of its thread in X-Men Legends' levels). Only RECOMP_BRINGUP
 * prints the inventory, so without it nothing is kept: the count alone was
 * an eighth of the walk's own time in a title's busy scenes. */
static uint16_t s_seen_slot[8][0x2000 / 4];

static void note(uint32_t subch, uint32_t method, uint32_t words)
{
    uint16_t *slot = &s_seen_slot[subch & 7][(method & 0x1FFC) / 4];

    if (s_scan_enabled <= 0)
        return;
    if (*slot) {
        s_seen[*slot - 1].count += words;
        return;
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            xbox_HostLog("[PB] method table full at %d -- inventory is"
                         " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = words;
        s_seen_count++;
        *slot = (uint16_t)s_seen_count;
    }
}

/* The 3D class's methods worth naming in the survey; the others go by number. */
static const struct { uint16_t m; const char *name; } NV097_NAMES[] = {
    { 0x0100, "NO_OPERATION" },
    { 0x0110, "WAIT_FOR_IDLE" },
    { 0x0120, "SET_FLIP_READ" },
    { 0x0124, "SET_FLIP_WRITE" },
    { 0x0128, "SET_FLIP_MODULO" },
    { 0x012C, "FLIP_INCREMENT_WRITE" },
    { 0x0130, "FLIP_STALL" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x0308, "SET_CULL_FACE_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x032C, "SET_STENCIL_TEST_ENABLE" },
    { 0x033C, "SET_ALPHA_FUNC" },
    { 0x0340, "SET_ALPHA_REF" },
    { 0x0350, "SET_BLEND_EQUATION" },
    { 0x0354, "SET_DEPTH_FUNC" },
    { 0x0358, "SET_COLOR_MASK" },
    { 0x035C, "SET_DEPTH_MASK" },
    { 0x0B00, "SET_TRANSFORM_PROGRAM" },
    { 0x0B80, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17D0, "GET_REPORT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "ARRAY_ELEMENT32" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1818, "INLINE_ARRAY" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B14, "SET_TEXTURE_FILTER" },
    { 0x1B1C, "SET_TEXTURE_IMAGE_RECT" },
    { 0x1D70, "BACK_END_WRITE_SEMAPHORE_RELEASE" },
    { 0x1D8C, "SET_ZSTENCIL_CLEAR_VALUE" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1E60, "SET_COMBINER_CONTROL" },
    { 0x1E94, "SET_TRANSFORM_EXECUTION_MODE" },
};

static const char *nv097_name(uint32_t m)
{
    size_t i;

    for (i = 0; i < sizeof NV097_NAMES / sizeof NV097_NAMES[0]; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

/* Every report interval (nv2a_device.c). The survey lists each method once,
 * in the report after it was first seen. */
void nv2a_pb_scan_report(void)
{
    static int said;

    if (xbox_BringupMs())
        xbox_HostLog("[PB] %u walks, %u words, %u jumps, %u calls, %u unrecognised;"
                     " %d methods seen\n",
                     s_tot_walks, s_tot_words, s_tot_jumps, s_tot_calls,
                     s_tot_unknown, s_seen_count);
    while (said < s_seen_count) {
        uint32_t subch = s_seen[said].subch, first = s_seen[said].method, last = first;
        uint32_t count = s_seen[said].count;
        const char *name = subch ? "" : nv097_name(first);

        /* A block of registers sent in order is one line, up to the next name. */
        for (said++; said < s_seen_count && s_seen[said].subch == subch
                     && s_seen[said].method == last + 4
                     && (subch || !*nv097_name(last + 4)); said++)
            last += 4;
        if (last != first)
            xbox_HostLog("[PB]   new: subch %u methods 0x%04X to 0x%04X, x%u %s\n",
                         subch, first, last, count, name);
        else
            xbox_HostLog("[PB]   new: subch %u method 0x%04X, x%u %s\n",
                         subch, first, count, name);
    }
    if (s_exec_enabled > 0)
        nv2a_pb_exec_report();
}

/* The walk keeps a GET of its own (physical, like the register), follows JUMP
 * and CALL/RETURN (NV2A has one level of subroutine), and stops when GET
 * reaches PUT. XDK D3D sends state through CALLs into pre-built pushbuffers
 * and wraps its ring with a JUMP, so every one must be followed (see
 * docs/technical/pushbuffer-executor.md). Addresses are physical; the
 * contiguous window at XBOX_CONTIG_BASE is the physical view.
 *
 * If the walk desynchronises (a run of words that decode as nothing), GET
 * snaps to PUT rather than wandering through guest RAM. */
#define PB_PHYS_MASK 0x0FFFFFFCu
#define PB_RAM_BYTES (64u * 1024u * 1024u)   /* XBOX_CONTIG_SIZE */

/* A jump or call outside RAM means the walk is reading data as commands. */
/* The last command headers decoded, so a desync can be traced back to the
 * command that caused it. */
#define PB_HIST 8
static struct { uint32_t at, w; } s_hist[PB_HIST];
static unsigned s_hist_n;
/* The last jumps/calls/returns taken, and resyncs (w = 0xFFFFFFFF). */
static struct { uint32_t at, w, to; } s_flow[PB_HIST];
static unsigned s_flow_n;
static void pb_flow(uint32_t at, uint32_t w, uint32_t to)
{
    s_flow[s_flow_n % PB_HIST].at = at;
    s_flow[s_flow_n % PB_HIST].w = w;
    s_flow[s_flow_n % PB_HIST].to = to;
    s_flow_n++;
}

static int pb_bad_target(uint32_t w, uint32_t at, uint32_t target, uint32_t put)
{
    static unsigned total;
    unsigned k;
    if (target < PB_RAM_BYTES)
        return 0;
    if (++total <= 16 || total % 100 == 0) {
        xbox_HostLog("  [PB] bad target #%u 0x%08X from word 0x%08X at 0x%08X"
                     " (PUT 0x%08X); resync\n", total, target, w, at, put);
        if (total <= 4)
            for (k = 0; k < PB_HIST && k < s_hist_n; k++) {
                unsigned i = (s_hist_n - 1 - k) % PB_HIST;
                xbox_HostLog("  [PB]   earlier header 0x%08X at 0x%08X\n",
                             s_hist[i].w, s_hist[i].at);
            }
        if (total <= 4)
            for (k = 0; k < PB_HIST && k < s_flow_n; k++) {
                unsigned i = (s_flow_n - 1 - k) % PB_HIST;
                xbox_HostLog("  [PB]   earlier flow 0x%08X at 0x%08X -> 0x%08X\n",
                             s_flow[i].w, s_flow[i].at, s_flow[i].to);
            }
    }
    return 1;
}
/* The walk gives up and skips to PUT: everything between is lost, fence
 * releases too, and the title may then wait for ever. A loop (a JUMP back
 * to commands already run) shows as repeating flow lines. */
static void pb_gave_up(uint32_t words, uint32_t unknown, uint32_t at, uint32_t put)
{
    static unsigned total;
    unsigned k;
    if (++total <= 16 || total % 100 == 0) {
        xbox_HostLog("  [PB] walk gave up #%u at 0x%08X (PUT 0x%08X): %s, %u words;"
                     " skipped to PUT\n", total, at, put,
                     unknown > 64 ? "lost sync" : "word limit", words);
        if (total <= 4)
            for (k = 0; k < PB_HIST && k < s_flow_n; k++) {
                unsigned i = (s_flow_n - 1 - k) % PB_HIST;
                xbox_HostLog("  [PB]   earlier flow 0x%08X at 0x%08X -> 0x%08X\n",
                             s_flow[i].w, s_flow[i].at, s_flow[i].to);
            }
    }
}
static uint32_t s_get = 0xFFFFFFFFu, s_ret;
static int      s_in_call;

/* A method whose parameters the walk has not all reached: the header said
 * `count` words and PUT came first. The DMA engine stalls at PUT and carries
 * on with the same method when PUT moves; reading the next word as a new
 * header instead would decode vertex data as commands. (D3D streams large
 * inline arrays across several kicks, so this is routine, not a desync.) */
static uint32_t s_pend_left, s_pend_i, s_pend_method, s_pend_subch;
static int      s_pend_noninc;

/* DMA_GET is the GPU's fetch pointer: nothing at or past it has been read, and
 * XDK D3D relies on exactly that. Its fence wait reads GET and, when the fence
 * is far enough on, patches a "wake me" software method into the pushbuffer at
 * the fence and sleeps on an event. If GET lagged the executor -- it used to
 * move only when the walk reached PUT -- D3D patched commands the executor had
 * already passed and slept for good. So the walk is the register's only writer:
 * it publishes its position before every command (s_pub is the last value it
 * wrote), and a GET that is not what it last wrote means the title moved it,
 * and the walk follows. */
extern volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);
#define NV2A_USER_DMA_GET 0x800044u
static uint32_t s_pub = 0xFFFFFFFFu;

/* A frame capture's view of the walk (nv2a_pb_walk_capture): where it stands
 * when the capture starts, every word it reads with its address, and the PUT
 * of each walk. */
static const Nv2aPbWalkHooks *s_ring;
static int s_ring_fresh;                  /* the state is still to be given */

void nv2a_pb_walk_capture(const Nv2aPbWalkHooks *hooks)
{
    s_ring = hooks;
    s_ring_fresh = hooks != NULL;
}

void nv2a_pb_walk_state(Nv2aPbWalkState *st)
{
    st->get = s_get;
    st->ret = s_ret;
    st->in_call = (uint32_t)s_in_call;
    st->pend_left = s_pend_left;
    st->pend_i = s_pend_i;
    st->pend_method = s_pend_method;
    st->pend_subch = s_pend_subch;
    st->pend_noninc = (uint32_t)s_pend_noninc;
}

void nv2a_pb_walk_set_state(const Nv2aPbWalkState *st)
{
    volatile uint32_t *get_reg = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);

    s_get = st->get;
    s_ret = st->ret;
    s_in_call = (int)st->in_call;
    s_pend_left = st->pend_left;
    s_pend_i = st->pend_i;
    s_pend_method = st->pend_method;
    s_pend_subch = st->pend_subch;
    s_pend_noninc = (int)st->pend_noninc;
    s_pub = s_get;
    if (get_reg)
        *get_reg = s_get;
}

/* Between two words: the state first, once. */
static void ring_between(void)
{
    if (s_ring_fresh) {
        Nv2aPbWalkState st;

        nv2a_pb_walk_state(&st);
        s_ring_fresh = 0;
        s_ring->state(&st);
    }
}

/* The title moved GET itself: XDK D3D resets the ring by writing DMA_PUT and
 * DMA_GET together (CDevice::KickOff's restart path). Walking on from the old
 * position would read whatever lies between as commands. The first walk starts
 * here too, where D3D started the ring, which keeps the device state it sent
 * before its first PUT. */
static void pb_resync(uint32_t get_phys)
{
    pb_flow(s_get, 0xFFFFFFFFu, get_phys & PB_PHYS_MASK);
    s_get = get_phys & PB_PHYS_MASK;
    s_in_call = 0;
    s_pend_left = 0;
    s_pub = s_get;
}

/* How many of the `left` words at `p` the executor took at once, all for one
 * method: no more than it does in a fraction of a microsecond. */
#define PB_RUN_WORDS 128u
static uint32_t exec_run(uint32_t subch, uint32_t method, int noninc, const uint32_t *p,
                         uint32_t left)
{
    uint32_t n = left < PB_RUN_WORDS ? left : PB_RUN_WORDS;

    if (!s_exec_enabled || !noninc || subch || n < 2 || !nv2a_pb_exec_run(method, p, n))
        return 0;
    if (s_scan_enabled > 0)
        note(subch, method, n);
    return n;
}

/* Feed the parameters of the method in progress to the survey and the
 * executor, up to PUT. */
static void pb_consume(const uint8_t *mem, uint32_t put, uint32_t *words)
{
    while (s_pend_left && s_get < PB_RAM_BYTES && s_get != put) {
        uint32_t m = s_pend_noninc ? s_pend_method : s_pend_method + s_pend_i * 4;
        const uint32_t *p = (const uint32_t *)(mem + (0x80000000u | s_get));
        uint32_t param = *p, end = put > s_get && put < PB_RAM_BYTES ? put : PB_RAM_BYTES;
        uint32_t room = (end - s_get) / 4;
        uint32_t n;

        if (s_ring)
            ring_between();
        n = exec_run(s_pend_subch, m, s_pend_noninc, p, s_pend_left < room ? s_pend_left : room);
        if (n) {
            if (s_ring)
                s_ring->words(s_get, p, n);
            s_get = (s_get + 4 * n) & PB_PHYS_MASK;
            s_pend_i += n;
            s_pend_left -= n;
            *words += n;
            continue;
        }
        if (s_scan_enabled > 0)
            note(s_pend_subch, m, 1);
        /* Same walk, two consumers: the survey counts, the executor
         * acts. Keeping them on one decode means they can never
         * disagree about what the stream said. */
        if (s_ring)
            s_ring->words(s_get, p, 1);
        if (s_exec_enabled)
            exec_word(s_pend_subch, m, param);
        s_get = (s_get + 4) & PB_PHYS_MASK;
        s_pend_i++;
        s_pend_left--;
        (*words)++;
        if (s_exec_enabled && !(s_pend_i & 7))
            xbox_Nv2aAckKickoff();
    }
    if (s_exec_enabled)
        xbox_Nv2aAckKickoff();
}

/* Whether header `w` may start immediate vertex data: increasing, subchannel
 * 0, where those registers lie. Asked at every header, so kept cheap. */
static int imm_header(uint32_t w)
{
    uint32_t m = w & 0x1FFCu;

    return (w & 0xE003E003u) == 0
        && ((m >= 0x1880u && m < 0x1B00u) || (m >= 0x1500u && m < 0x1528u));
}

/* Whether `w` heads a packet of immediate vertex data that
 * nv2a_pb_exec_imm_run takes whole, all its words, from `from` on, before
 * PUT. */
static int imm_packet(uint32_t w, uint32_t from, uint32_t put)
{
    uint32_t count = (w >> 18) & 0x7FFu;
    uint32_t end = put >= from && put < PB_RAM_BYTES ? put : PB_RAM_BYTES;

    return from < PB_RAM_BYTES && (end - from) / 4 >= count
        && nv2a_pb_exec_imm_span(w & 0x1FFCu, count);
}

/* Immediate vertex data sent as many small packets, an attribute each:
 * packet after packet here, up to PB_RUN_WORDS words, as exec_run takes one
 * method's run. `w`: the header just read, one imm_packet takes, s_get after
 * it. Kept out of nv2a_pb_scan's loop, which it slows when inlined there. */
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__)
__attribute__((noinline))
#endif
static void imm_packets(const uint8_t *mem, uint32_t put, uint32_t w, uint32_t *words)
{
    uint32_t done = 0;

    for (;;) {
        uint32_t count = (w >> 18) & 0x7FFu;
        const uint32_t *p = (const uint32_t *)(mem + (0x80000000u | s_get));

        if (s_ring)
            s_ring->words(s_get, p, count);
        nv2a_pb_exec_imm_run(w & 0x1FFCu, p, count);
        s_get = (s_get + 4 * count) & PB_PHYS_MASK;
        *words += count;
        done += count + 1;
        if (s_get == put || done >= PB_RUN_WORDS || s_get >= PB_RAM_BYTES)
            return;
        w = *(const uint32_t *)(mem + (0x80000000u | s_get));
        if (!imm_header(w) || !imm_packet(w, s_get + 4, put))
            return;
        if (s_ring)
            s_ring->words(s_get, &w, 1);
        s_hist[s_hist_n % PB_HIST].at = s_get;
        s_hist[s_hist_n % PB_HIST].w = w;
        s_hist_n++;
        (*words)++;
        s_get = (s_get + 4) & PB_PHYS_MASK;
    }
}

void nv2a_pb_scan(uint32_t put_phys)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t put = put_phys & PB_PHYS_MASK;
    volatile uint32_t *get_reg = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);
    uint32_t words = 0, jumps = 0, unknown = 0;

    if (!pb_walk_enabled()) {                 /* nothing reads the ring */
        if (get_reg)
            *get_reg = put;
        return;
    }
    if (get_reg && *get_reg != s_pub)         /* the first walk, or a reset */
        pb_resync(*get_reg);
    if (s_get == 0xFFFFFFFFu) {               /* no register: start at PUT */
        s_get = put, s_pend_left = 0;
        return;
    }

    pb_consume(mem, put, &words);             /* the method PUT stalled inside */

    while (s_get != put) {
        uint32_t at, target;
        uint32_t w;

        if (get_reg) {
            uint32_t g = *get_reg;

            if (g != s_pub) {                 /* the title moved GET mid-walk */
                pb_resync(g);
                continue;
            }
            *get_reg = s_get;
            s_pub = s_get;
        }
        at = s_get;

        /* Keep answering kickoffs while executing; see xbox_Nv2aAckBusyBits. */
        if (s_exec_enabled) {
            xbox_Nv2aAckKickoff();
            if ((++s_ack_tick & 0xFFu) == 0)
                xbox_Nv2aAckBusyBits();
        }
        if (g_guest_guard_waiting)
            guest_guard_poll();

        if (s_get >= PB_RAM_BYTES) {
            s_get = put, s_pend_left = 0;
            break;
        }
        w = *(const uint32_t *)(mem + (0x80000000u | s_get));
        if (s_ring) {
            ring_between();
            s_ring->words(s_get, &w, 1);
        }
        s_hist[s_hist_n % PB_HIST].at = at;
        s_hist[s_hist_n % PB_HIST].w = w;
        s_hist_n++;

        if (++words > 0x400000u || unknown > 64) {
            pb_gave_up(words, unknown, at, put);
            s_get = put, s_pend_left = 0;                      /* lost sync, or runaway */
            break;
        }
        s_get = (s_get + 4) & PB_PHYS_MASK;

        if ((w & 0xE0000003u) == 0x20000000u) {         /* old-style jump */
            target = w & 0x1FFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 1u) {                            /* jump */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 2u) {                            /* call */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            if (s_in_call) {
                /* One level only: the hardware raises a CALL error and stops
                 * the pusher. Taking it would overwrite the return address
                 * and send the first RETURN to the wrong place. */
                s_in_call = 0;
                s_get = put, s_pend_left = 0;
                break;
            }
            s_ret = s_get;
            s_in_call = 1;
            s_tot_calls++;
            pb_flow(at, w, target);
            s_get = target;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {          /* return */
            if (s_in_call) {
                pb_flow(at, w, s_ret);
                s_get = s_ret;
                s_in_call = 0;
            }
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;

            if (imm_header(w) && s_exec_enabled && s_scan_enabled <= 0
                    && imm_packet(w, s_get, put)) {
                imm_packets(mem, put, w, &words);
                unknown = 0;
                continue;
            }

            /* PUT bounds the parameters too. A count that runs past it must
             * not carry s_get beyond PUT (the outer loop would then replay a
             * lap of stale ring contents), nor be forgotten (the leftover
             * parameters would be read as headers): the method stays pending
             * and the next walk finishes it. */
            s_pend_left = count;
            s_pend_i = 0;
            s_pend_method = method;
            s_pend_subch = subch;
            s_pend_noninc = noninc;
            pb_consume(mem, put, &words);
            unknown = 0;
            continue;
        }
        unknown++;
    }

    /* At PUT, unless the title moved GET during the last command: then the
     * next walk starts where it put it. */
    if (get_reg) {
        if (*get_reg != s_pub)
            pb_resync(*get_reg);
        else {
            *get_reg = s_get;
            s_pub = s_get;
        }
    }
    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_walks++;
    if (s_ring && !s_ring_fresh)
        s_ring->put(put);
}
