/*
 * GP effects runtime: stands in for DirectSound's GP DSP program and runs a
 * title's effects (reverb, crosstalk, delays) translated to C.
 *
 * DirectSound loads one program into the GP, the same 371 words in every
 * title checked (XDK 3911 to 5849). It loads an effects image's code to
 * P:$171 and its state to X:$80 when the CPU rings the doorbell, and each
 * frame calls P:$171 once, copies mixbins 0-5 out to the EP and mixbins
 * 11-30 to scratch $B000 (sends_copy). This file
 * does those steps in plain C. The code DirectSound uploads is matched by
 * its hash to a chain that tools/apu/gp_fx_gen.py translated at regen time;
 * with no match, the mixdown sums every bin (apu_dsp.c).
 *
 * What the console showed (lab titles fx v1 and gp v5, 2026-12-12):
 * - X:$0C00-$0FFF and X:$1400-$17FF are the same 1024 words, the 32
 *   mixbins. The VP's mix replaces them at the start of each frame, an
 *   effect's write replaces a value (no sum), and the output copy takes
 *   them as they are.
 * - Scratch DMA format 6 moves the low 24 bits of each 32-bit word,
 *   format 2 the top 24.
 */
#include "apu_gp.h"
#include "apu_regs.h"
#include "apu_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GP_CMD_BLOCK   0x800u      /* scratch: the six-word command block */
#define GP_CODE        0x818u      /* scratch: the effects code */
#define GP_P_WORDS     0x1000u     /* code DirectSound may load, from P:$171 */
#define GP_STATE_AT    0x80u
#define GP_OUTPUTS     6           /* mixbins the output copy sends to the EP */
#define GP_X_CPU_WORDS 0x1800u     /* X words the CPU window shows: up to the Y window at +$6000 */

static dsp_t s_gp;
static const apu_gp_chain *s_chains;
static int s_chain_count;
static const apu_gp_chain *s_cur;
static uint64_t s_logged_hash;
static int s_y_logged;

void apu_gp_register(const apu_gp_chain *chains, int count)
{
    s_chains = chains;
    s_chain_count = count;
    fprintf(stderr, "[APU-GP] effects runtime: %d translated chain(s)\n", count);
}

const dsp_t *apu_gp_state(void) { return &s_gp; }
const apu_gp_chain *apu_gp_current(void) { return s_cur; }

void apu_gp_reset(void)
{
    int i;
    memset(&s_gp, 0, sizeof s_gp);
    for (i = 0; i < 8; i++)
        s_gp.m[i] = M24;                   /* linear addressing */
    s_cur = NULL;
}

/* Scratch is the pages GPSADDR's table names: 8 bytes an entry, the page's
 * physical address first, up to GPSMAXSGE entries. */
uint8_t *apu_gp_scratch(dsp_t *s, uint32_t sa)
{
    MCPXAPUState *d = (MCPXAPUState *)s->ctx;
    uint32_t table, page;

    if (!d || (sa & 3))
        return NULL;
    table = qatomic_read(&d->regs[NV_PAPU_GPSADDR]);
    if (!table || (sa >> 12) > qatomic_read(&d->regs[NV_PAPU_GPSMAXSGE]))
        return NULL;
    page = ldl_le_phys(address_space_memory, table + (sa >> 12) * 8);
    if (!page)
        return NULL;
    /* An entry need not be page-aligned (DirectSound gives the effects'
     * delay lines unaligned ones); as for the VP, it is added as it is. */
    return mcpx_apu_phys(page + (sa & 0xFFFu));
}

/* A scratch word as a format 6 transfer reads it: the low 24 bits. */
static int scratch_word(MCPXAPUState *d, uint32_t sa, uint32_t *v)
{
    uint8_t *p;
    s_gp.ctx = d;
    p = apu_gp_scratch(&s_gp, sa);
    if (!p)
        return 0;
    memcpy(v, p, 4);
    *v &= M24;
    return 1;
}

static void load_code(MCPXAPUState *d, uint32_t n)
{
    static uint32_t words[GP_P_WORDS];
    uint64_t h;
    int i;

    if (!n || n > GP_P_WORDS - 0x171) {
        fprintf(stderr, "[APU-GP] effects code of %u words: not loaded\n", n);
        s_cur = NULL;
        return;
    }
    for (i = 0; i < (int)n; i++)
        if (!scratch_word(d, GP_CODE + 4 * i, &words[i])) {
            fprintf(stderr, "[APU-GP] effects code: scratch 0x%X unmapped\n", GP_CODE + 4 * i);
            s_cur = NULL;
            return;
        }
    h = apu_gp_hash(words, n);

    /* DirectSound clears X:$80-$FFF and Y before loading, and sets
     * m0-m5 linear (the others already are). */
    memset(&s_gp.x[GP_STATE_AT], 0, (0x1000 - GP_STATE_AT) * 4);
    memset(s_gp.y, 0, sizeof s_gp.y);
    for (i = 0; i < 8; i++)
        s_gp.m[i] = M24;

    s_cur = NULL;
    for (i = 0; i < s_chain_count; i++)
        if (s_chains[i].words == n && s_chains[i].hash == h)
            s_cur = &s_chains[i];
    if (s_cur)
        fprintf(stderr, "[APU-GP] effects code %u words, hash %016llX: chain %s\n",
                n, (unsigned long long)h, s_cur->name);
    else if (h != s_logged_hash)
        fprintf(stderr, "[APU-GP] effects code %u words, hash %016llX: no translated"
                        " chain, every mixbin mixed down without effects\n", n,
                (unsigned long long)h);
    s_logged_hash = h;
}

static void load_state(MCPXAPUState *d, uint32_t src, uint32_t dest, uint32_t n)
{
    uint32_t i, v;

    /* The program's DMA reaches X up to $17FF. */
    if (dest + n > 0x1800) {
        fprintf(stderr, "[APU-GP] effects state X:$%X + %u words: not loaded\n", dest, n);
        return;
    }
    for (i = 0; i < n; i++) {
        if (!scratch_word(d, src + 4 * i, &v)) {
            fprintf(stderr, "[APU-GP] effects state: scratch 0x%X unmapped\n", src + 4 * i);
            return;
        }
        s_gp.x[gp_mixbuf(dest + i)] = v;
    }
}

/* The CPU's window on GP memory, APU + $30000: X a word every 4 bytes, then Y
 * at +$6000. It is plain RAM, not trapped (titles bulk-copy it), so the
 * runtime copies its memory there after each command and frame.
 * DirectSound's GetEffectData reads an effect's state back from it before
 * updating part of it; reading zeros, it rewrote a reverb with the late
 * lines' filters at 0 and the late reverb silent. CPU writes there are not
 * seen. */
#define GP_CPU_WINDOW  0xFE830000u
static void cpu_window_update(void)
{
    extern ptrdiff_t g_xbox_mem_offset;
    static int mapped = -1;
    uint32_t *w;

    if (!g_xbox_mem_offset)
        return;
    w = (uint32_t *)((uintptr_t)g_xbox_mem_offset + GP_CPU_WINDOW);
    if (mapped < 0) {                      /* the MCPX aperture, if it was committed */
        MEMORY_BASIC_INFORMATION mi;
        mapped = VirtualQuery(w, &mi, sizeof mi) && mi.State == MEM_COMMIT
                 && (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))
                 && (uintptr_t)mi.BaseAddress + mi.RegionSize
                    >= (uintptr_t)(w + GP_X_CPU_WORDS + YSIZE);
        if (!mapped)
            fprintf(stderr, "[APU-GP] GP memory window at 0x%08X not mapped: CPU reads of it"
                            " stay 0\n", GP_CPU_WINDOW);
    }
    if (!mapped)
        return;
    memcpy(w, s_gp.x, 4 * GP_MIXBUF_ALT);
    memcpy(w + GP_MIXBUF_ALT, &s_gp.x[GP_MIXBUF], 4 * GP_MIXBUF_WORDS);
    memcpy(w + GP_X_CPU_WORDS, s_gp.y, sizeof s_gp.y);
}
void apu_gp_command(MCPXAPUState *d)
{
    uint32_t blk[6];
    int i;

    for (i = 0; i < 6; i++)
        if (!scratch_word(d, GP_CMD_BLOCK + 4 * i, &blk[i]))
            return;
    /* X:$0 state offset, X:$1 code words, X:$2 state source, X:$3 state
     * words, X:$4 command */
    if (blk[4] & 1)
        load_code(d, blk[1]);
    if (blk[4] & 2)
        load_state(d, blk[2], GP_STATE_AT + blk[0], blk[3]);
    if (blk[4] & ~3u)
        fprintf(stderr, "[APU-GP] command 0x%X: bits above 1 ignored\n", blk[4]);
    cpu_window_update();
}

/* The VP's mixbins as 24-bit words: a 16-bit sample at 0 dB is sample << 8
 * (console, gp v5), so full scale 1.0 is 2^23. */
static uint32_t to_word(float f)
{
    float v = f * 8388608.0f;
    if (v >= 8388607.0f) return 0x7FFFFFu;
    if (v <= -8388608.0f) return 0x800000u;
    return (uint32_t)(int32_t)(v < 0 ? v - 0.5f : v + 0.5f) & M24;
}

static float to_float(uint32_t w)
{
    return (float)sx24(w) / 8388608.0f;
}

/* DirectSound's program, after the effects and the EP copy, sends mixbins
 * 11-30 to scratch $B000 (DMA node X:$1E: out, format 6, linear, $280 words
 * from X:$1560). DirectSound plays a bin back from there with a voice that
 * loops its 32 samples, so a bin an effect filters in place reaches the
 * speakers only that way. words: the bins to send, from GP X after the
 * chain. NULL, with no chain, zeroes them once: the mixdown then sums those
 * bins itself, and the voices would loop a stale frame. */
#define GP_SENDS_FROM  11u
#define GP_SENDS_AT    0xB000u
#define GP_SENDS_WORDS 0x280u
static int s_sends_out;

static void sends_copy(MCPXAPUState *d, const uint32_t *words)
{
    uint32_t i, v;
    uint8_t *p;

    if (!words && !s_sends_out)
        return;
    s_gp.ctx = d;
    for (i = 0; i < GP_SENDS_WORDS; i++) {
        if (!(p = apu_gp_scratch(&s_gp, GP_SENDS_AT + 4 * i)))
            break;
        v = words ? words[i] & M24 : 0;
        memcpy(p, &v, 4);
    }
    s_sends_out = words != NULL;
}
int apu_gp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    int b, i;

    if (!s_cur) {
        sends_copy(d, NULL);
        return 0;
    }
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            s_gp.x[GP_MIXBUF + b * NUM_SAMPLES_PER_FRAME + i] = to_word(mixbins[b][i]);
    s_gp.ctx = d;
    s_gp.err = 0;
    s_cur->run(&s_gp);
    cpu_window_update();
    if (s_gp.err) {
        if (s_gp.err == 44)
            fprintf(stderr, "[APU-GP] chain %s ran past its instruction budget, looping at"
                            " P:$%X: no effects until the next code load\n",
                    s_cur->name, 0x171 + s_gp.at);
        else
            fprintf(stderr, "[APU-GP] chain %s stopped with error %d: no effects"
                            " until the next code load\n", s_cur->name, s_gp.err);
        s_cur = NULL;
        sends_copy(d, NULL);
        return 0;
    }
    sends_copy(d, &s_gp.x[GP_MIXBUF + GP_SENDS_FROM * NUM_SAMPLES_PER_FRAME]);
    for (b = 0; b < NUM_MIXBINS; b++)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            mixbins[b][i] = b < GP_OUTPUTS
                ? to_float(s_gp.x[GP_MIXBUF + b * NUM_SAMPLES_PER_FRAME + i]) : 0.0f;
    return 1;
}

/* DirectSound hands each effect a pointer into this window (its Y memory);
 * the first access is logged to see which titles use it. */
uint32_t apu_gp_y_read(uint32_t off)
{
    if (!s_y_logged++)
        fprintf(stderr, "[APU-GP] CPU reads GP Y memory (first: +0x%X)\n", off);
    return off / 4 < YSIZE ? s_gp.y[off / 4] : 0;
}

void apu_gp_y_write(uint32_t off, uint32_t val)
{
    if (!s_y_logged++)
        fprintf(stderr, "[APU-GP] CPU writes GP Y memory (first: +0x%X)\n", off);
    if (off / 4 < YSIZE)
        s_gp.y[off / 4] = val & M24;
}
