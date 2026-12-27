/* Depth and stencil clears are filled in only when the CPU rasteriser next
 * reads the buffer; what it reads must be what the last clear wrote:
 *   - of two clears, the second wins, also after a draw wrote depth;
 *   - a clear of one zeta surface survives a clear of another between;
 *   - a stencil cleared before anything used it reads the cleared value.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define W 64
#define H 64
#define COLOR_AT  0x10000u
#define ZETA_AT   0x20000u
#define ZETA2_AT  0x30000u
#define POS_AT    0x40000u
#define DIFF_AT   0x42000u
#define MEM_BYTES 0x50000u
static uint8_t s_mem[MEM_BYTES];

#include "../common/nv2a_exec_stubs.h"

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

#define LESS   0x201
#define EQUAL  0x202
#define ALWAYS 0x207

/* The whole surface at depth z as two triangles. */
static void plane(float z)
{
    const float c[6][2] = { {0, 0}, {W, 0}, {W, H}, {0, 0}, {W, H}, {0, H} };
    uint32_t i, white = 0xFFFFFFFFu;

    for (i = 0; i < 6; i++) {
        float p[3] = { c[i][0], c[i][1], z };
        memcpy(s_mem + POS_AT + 12u * i, p, 12);
        memcpy(s_mem + DIFF_AT + 4u * i, &white, 4);
    }
    m(0x17FC, 5);                                  /* BEGIN_END: triangles */
    m(0x1810, 5u << 24);                           /* DRAW_ARRAYS: 6 from 0 */
    m(0x17FC, 0);
}

/* How many pixels a plane at z draws with DEPTH_FUNC func (depth kept). */
static int drawn(float z, uint32_t func)
{
    uint32_t k, p;
    int n = 0;

    memset(s_mem + COLOR_AT, 0, 4u * W * H);
    m(0x0354, func);                               /* DEPTH_FUNC */
    m(0x035C, 0);                                  /* DEPTH_MASK: off */
    plane(z);
    for (k = 0; k < W * H; k++) {
        memcpy(&p, s_mem + COLOR_AT + 4u * k, 4);
        n += (p & 0xFFu) == 0xFFu;
    }
    return n;
}

static void clear(uint32_t zstencil, uint32_t flags)
{
    m(0x1D8C, zstencil);                           /* ZSTENCIL_CLEAR_VALUE */
    m(0x1D94, flags);                              /* CLEAR_SURFACE */
}

static int s_fails;
static void expect(const char *what, int n, int want)
{
    printf("%s: %d of %d drawn (want %d)\n", what, n, W * H, want);
    if (n != want)
        s_fails++;
}

int main(void)
{
    static const float I[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const int all = W * H;
    int x;
    nv2a_backend_register(nv2a_backend_software());
#ifdef _WIN32
    _putenv("RECOMP_RASTER_THREADS=1");
#else
    setenv("RECOMP_RASTER_THREADS", "1", 1);
#endif
    m(0x0208, 0x0028);                             /* A8R8G8B8, Z24S8 */
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x020C, ((W * 4u) << 16) | (W * 4u));
    m(0x0210, COLOR_AT);
    m(0x0214, ZETA_AT);
    for (x = 0; x < 16; x++) mf(0x0680 + 4 * x, I[x]);
    m(0x1E94, 0);
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x1E60, 0); m(0x1E70, 0); m(0x0288, 4u); m(0x028C, 0x20u << 8);
    m(0x0358, 0x01010101u);                        /* SET_COLOR_MASK: all */
    m(0x030C, 1);                                  /* DEPTH_TEST_ENABLE */

    /* Two clears: the second wins. */
    clear(0xFFFFFF00u, 0x03);
    clear(0x80000000u, 0x03);                      /* depth 0x800000 */
    expect("near of mid clear", drawn(4194304.0f, LESS), all);
    expect("far of mid clear", drawn(12582912.0f, LESS), 0);

    /* A draw writes near depth; a clear after it wins. */
    m(0x0354, ALWAYS); m(0x035C, 1); plane(1000.0f);
    clear(0xFFFFFF00u, 0x01);
    expect("after write and far clear", drawn(12582912.0f, LESS), all);

    /* Surface A cleared near, B cleared far, back to A: still near. */
    clear(0x10000000u, 0x01);                      /* A: depth 0x100000 */
    m(0x0214, ZETA2_AT);
    clear(0xFFFFFF00u, 0x01);
    expect("B far", drawn(12582912.0f, LESS), all);
    m(0x0214, ZETA_AT);
    expect("A near after B's clear", drawn(12582912.0f, LESS), 0);

    /* Stencil cleared to 5 before any stencil test used it. */
    m(0x0214, ZETA2_AT);
    clear(0xFFFFFF05u, 0x03);
    m(0x032C, 1);                                  /* STENCIL_TEST_ENABLE */
    m(0x0364, EQUAL); m(0x036C, 0xFF); m(0x0360, 0xFF);
    m(0x0370, 0x1E00); m(0x0374, 0x1E00); m(0x0378, 0x1E00);  /* KEEP */
    m(0x0368, 5);
    expect("stencil EQUAL 5", drawn(4194304.0f, LESS), all);
    m(0x0368, 4);
    expect("stencil EQUAL 4", drawn(4194304.0f, LESS), 0);
    clear(0xFFFFFF04u, 0x02);
    expect("stencil EQUAL 4 after clear to 4", drawn(4194304.0f, LESS), all);
    return s_fails;
}
