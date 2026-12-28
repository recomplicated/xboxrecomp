/*
 * The GP DSP state and helpers that translated effects chains use.
 *
 * A title's GP effects image (DirectSound's effects code, uploaded to the GP
 * at P:$171 and called once per frame) is translated to one C function per
 * image at regen time by tools/apu/gp_fx_gen.py. That generated file includes
 * this header and nothing else; the runtime that feeds it is apu_gp.c.
 *
 * Semantics are the DSP56300 manual's, checked against the console with the
 * lab's own titles: arithmetic, loops, scaling and the DMA engine's scratch
 * side bit-exact on all 24 distinct effects of ten titles; the mixbin
 * aliasing and DMA formats by a separate test (see apu_gp.c).
 */
#ifndef APU_GP_CHAIN_H
#define APU_GP_CHAIN_H

#include <stdint.h>
#include <string.h>

#define M24 0xFFFFFFu
#define XSIZE 0x2000
#define YSIZE 0x800
#define SR_C 1u
#define SR_V 2u
#define SR_Z 4u
#define SR_N 8u
#define SR_S0 (1u << 10)
#define SR_S1 (1u << 11)
#define SR_SM (1u << 20)

/* X:$1400-$17FF (the mixbins as the DSP addresses them) is the same memory
 * as X RAM $0C00-$0FFF: the VP's mix is put there each frame, and the DSP's
 * writes replace it. */
#define GP_MIXBUF      0x0C00u
#define GP_MIXBUF_ALT  0x1400u
#define GP_MIXBUF_WORDS 0x400u

typedef struct apu_gp_dsp {
    uint32_t x[XSIZE], y[YSIZE];
    int64_t a, b;
    uint32_t x0, x1, y0, y1, r[8], n[8], m[8], sr;
    uint32_t dma_next, dma_start, dma_ctl, dma_cfg, irq, eol;
    int64_t icount;
    int err;                    /* non-zero: the chain did something unmodelled */
    uint32_t at;                /* err 44 (over its budget): where, from P:$171 */
    void *ctx;                  /* the runtime's, for scratch access */
} dsp_t;

/* The 4 bytes at GP scratch byte address sa, or NULL if unmapped. The
 * runtime resolves it through GPSADDR's table (apu_gp.c); a test harness
 * may use a flat buffer. */
uint8_t *apu_gp_scratch(dsp_t *s, uint32_t sa);

static inline uint32_t gp_mixbuf(uint32_t a)
{
    return a - GP_MIXBUF_ALT < GP_MIXBUF_WORDS ? a - (GP_MIXBUF_ALT - GP_MIXBUF) : a;
}

/* Runs the DMA list at dma_next to its end node. Node: next, control,
 * count, DSP address, scratch offset (the address itself for a linear
 * buffer, console gp v5), circular base, circular size - 1. */
static inline void apu_gp_dma_run(dsp_t *s)
{
    if (!(s->dma_ctl & 0x10) || (s->dma_ctl & 0x08)) return;
    while (!(s->dma_next & 0x4000)) {   /* the $FFFFC5 flag only reports the end */
        uint32_t node = s->dma_next & 0x3FFF, *d, nxt, ctl, count, doff, soff, sbase, ssize, i;
        uint32_t fmt, buf, out, shift, *mem, lim, y;
        if (node + 7 > XSIZE) { s->err = 10; return; }
        d = &s->x[node];
        nxt = d[0]; ctl = d[1]; count = d[2]; doff = d[3]; soff = d[4]; sbase = d[5]; ssize = d[6] + 1;
        s->dma_next = nxt;
        if (nxt & 0x4000) s->eol = 1;
        if ((ctl & 0x200C) || (ctl & 1)) { s->err = 11; return; }
        fmt = ctl >> 10 & 7; buf = ctl >> 5 & 0xF; out = ctl >> 1 & 1;
        /* DSP address: $0000 X, $1800 Y (xemu's map; Y checked on the console) */
        y = doff >= 0x1800;
        mem = y ? s->y : s->x;
        lim = y ? 0x1800 + YSIZE : 0x1800;
        if ((fmt != 2 && fmt != 6) || (buf != 0xE && buf != 0xF) || doff + count > lim) { s->err = 12; return; }
        if (y) doff -= 0x1800;
        /* format 2: the top 24 bits of each 32-bit word; format 6: the low 24 */
        shift = fmt == 2 ? 8 : 0;
        if (buf == 0xE && soff >= ssize) soff = 0;
        for (i = 0; i < count; i++) {
            uint32_t sa = buf == 0xE ? sbase + soff : soff + 4 * i;
            uint32_t a = y ? doff + i : gp_mixbuf(doff + i);
            uint8_t *p = apu_gp_scratch(s, sa);
            if (!p) { s->err = 13; return; }
            if (out) { uint32_t v = mem[a] << shift; memcpy(p, &v, 4); }
            else { uint32_t v; memcpy(&v, p, 4); mem[a] = v >> shift & M24; }
            if (buf == 0xE) { soff += 4; if (soff >= ssize) soff = 0; }
        }
        if (ctl & 0x10) s->x[node + 4] = soff & M24;
    }
}

static inline int64_t sx24(uint32_t v)
{
    v &= M24;
    return (v & 0x800000u) ? (int64_t)v - 0x1000000 : (int64_t)v;
}
static inline int64_t wrap56(int64_t v, int *ovf)
{
    int64_t w = (int64_t)((uint64_t)v << 8) >> 8;
    if (w != v) *ovf = 1;
    return w;
}
/* An accumulator read over the bus: shifted by the scaling mode, then limited. */
static inline uint32_t limit24(uint32_t sr, int64_t v)
{
    if (sr & SR_S1) v *= 2;
    else if (sr & SR_S0) v >>= 1;
    if (v >= ((int64_t)1 << 47)) return 0x7FFFFFu;
    if (v < -((int64_t)1 << 47)) return 0x800000u;
    return (uint32_t)(v >> 24) & M24;
}
static inline int64_t acc_set(int64_t v, int part, uint32_t val)
{
    uint64_t raw = (uint64_t)v & 0x00FFFFFFFFFFFFFFull;
    if (part == 0) raw = (raw & ~(uint64_t)M24) | (val & M24);
    else if (part == 1) raw = (raw & ~((uint64_t)M24 << 24)) | ((uint64_t)(val & M24) << 24);
    else raw = (raw & ~((uint64_t)0xFF << 48)) | ((uint64_t)(val & 0xFF) << 48);
    return (int64_t)(raw << 8) >> 8;
}
static inline uint32_t acc_get(int64_t v, int part)
{
    uint64_t raw = (uint64_t)v & 0x00FFFFFFFFFFFFFFull;
    if (part == 0) return (uint32_t)raw & M24;
    if (part == 1) return (uint32_t)(raw >> 24) & M24;
    return (uint32_t)((int32_t)(int8_t)(raw >> 48)) & M24;
}
/* Arithmetic saturation mode (SR bit 20), judged from bits 55, 48 and 47. */
static inline int64_t sat(uint32_t sr, int64_t v, int rounded, int *satd)
{
    uint64_t raw;
    int e7, e0, b47;
    if (!(sr & SR_SM)) return v;
    raw = (uint64_t)v & 0x00FFFFFFFFFFFFFFull;
    e7 = (int)(raw >> 55 & 1); e0 = (int)(raw >> 48 & 1); b47 = (int)(raw >> 47 & 1);
    if (e7 == e0 && e0 == b47) return v;
    *satd = 1;
    if (!e7) return rounded ? ((int64_t)0x7FFFFF << 24) : (((int64_t)1 << 47) - 1);
    return -((int64_t)1 << 47);
}
static inline uint32_t flags(uint32_t sr, int64_t v, int ovf)
{
    sr &= ~(SR_N | SR_Z | SR_V);
    if (v < 0) sr |= SR_N;
    if (v == 0) sr |= SR_Z;
    if (ovf) sr |= SR_V;
    return sr;
}
/* In a chain, whose registers are locals. */
#define FN (!!(sr & SR_N))
#define FZ (!!(sr & SR_Z))
#define FV (!!(sr & SR_V))
#define FC (!!(sr & SR_C))

/* Peripherals: the frame flag and the DMA engine (registers from xemu's
 * map; their behaviour as the console showed it). */
static inline uint32_t gp_periph_rd(dsp_t *s, uint32_t a)
{
    switch (a) {
    case 0xFFFFC5: return s->irq | (s->eol ? 0x80u : 0);
    case 0xFFFFD4: return s->dma_next;
    case 0xFFFFD5: return s->dma_start;
    case 0xFFFFD6: return s->dma_ctl;
    case 0xFFFFD7: return s->dma_cfg;
    }
    s->err = 20;
    return 0;
}
static inline void gp_periph_wr(dsp_t *s, uint32_t a, uint32_t v)
{
    switch (a) {
    case 0xFFFFC5: s->irq &= ~v; if (v & 0x80) s->eol = 0; return;
    case 0xFFFFD4: s->dma_next = v; return;
    case 0xFFFFD5: s->dma_start = v; return;
    case 0xFFFFD7: s->dma_cfg = v; return;
    case 0xFFFFD6:
        switch (v & 7) {
        case 1: s->dma_ctl = (s->dma_ctl | 0x10) & ~0x20u; break;   /* start */
        case 2: s->dma_ctl = (s->dma_ctl | 0x20) & ~0x10u; break;   /* stop */
        case 3: s->dma_ctl |= 0x08; break;                          /* freeze */
        case 4: s->dma_ctl &= ~0x08u; break;                        /* unfreeze */
        default: s->err = 22; return;
        }
        apu_gp_dma_run(s);
        return;
    }
    s->err = 20;
}

static inline uint32_t rd(dsp_t *s, int y, uint32_t a)
{
    if (y) {
        if (a < YSIZE) return s->y[a];
    } else if (a < XSIZE) {
        return s->x[gp_mixbuf(a)];
    }
    if (a >= 0xFFFF80u) return gp_periph_rd(s, a);
    s->err = 21;
    return 0;
}
static inline void wr(dsp_t *s, int y, uint32_t a, uint32_t v)
{
    v &= M24;
    if (y) {
        if (a < YSIZE) { s->y[a] = v; return; }
    } else if (a < XSIZE) {
        s->x[gp_mixbuf(a)] = v;
        return;
    }
    if (a >= 0xFFFF80u) { gp_periph_wr(s, a, v); return; }
    s->err = 23;
}

/* What a generated file registers: one translated chain per effects image,
 * found by the code words DirectSound uploads (their low 24 bits). */
typedef struct apu_gp_chain {
    const char *name;
    uint32_t words;
    uint64_t hash;              /* apu_gp_hash() of those words */
    void (*run)(dsp_t *s);
    /* Each effect's state, for the menu: X address and words, in pairs
     * (from the image's table). 0 and NULL: not described. */
    int effects;
    const uint16_t *effect_state;
} apu_gp_chain;

void apu_gp_register(const apu_gp_chain *chains, int count);

/* A function run before main, for a generated file to register its chains
 * without the game naming it. */
#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
#if defined(_M_IX86)
#define APU_GP_INCLUDE_SYM(f) __pragma(comment(linker, "/include:_" #f "_init"))
#else
#define APU_GP_INCLUDE_SYM(f) __pragma(comment(linker, "/include:" #f "_init"))
#endif
#define APU_GP_CONSTRUCTOR(f) \
    static void __cdecl f(void); \
    __declspec(allocate(".CRT$XCU")) void (__cdecl *f##_init)(void) = f; \
    APU_GP_INCLUDE_SYM(f) \
    static void __cdecl f(void)
#else
#define APU_GP_CONSTRUCTOR(f) \
    static void f(void) __attribute__((constructor)); \
    static void f(void)
#endif

/* FNV-1a, 64-bit, over each word's three low bytes. */
static inline uint64_t apu_gp_hash(const uint32_t *w, uint32_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t i;
    int k;
    for (i = 0; i < n; i++)
        for (k = 0; k < 3; k++) {
            h ^= (w[i] >> (8 * k)) & 0xFF;
            h *= 0x100000001B3ull;
        }
    return h;
}

#endif
