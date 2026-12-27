/* A frame that only clears its surface (then CPU-blits into it, as a video
 * player does) presents that surface at the flip, not the last one drawn:
 * with the software back end and with another one doing the clearing. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_backend.h"

#define MEM_BYTES 0x10000u
#define FB_A 0x8000u
#define FB_B 0x9000u
#define FB_C 0xA000u
#define CLEAR_PIXEL 0xFF102030u

static uint32_t s_memory[MEM_BYTES / sizeof(uint32_t)];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;
static uint32_t s_presented_va, s_presented_pixel;
static unsigned s_present_count, s_windows;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

#define NV2A_STUBS_OWN_HOST_FRAME
#include "../common/nv2a_exec_stubs.h"
void xbox_HostFrameDrawing(const HostFrame *f) { (void)f; s_windows++; }

/* A frame the host shows from guest memory, as its window would. */
void xbox_HostFrameDone(const HostFrame *f)
{
    if (!f->va)
        return;
    s_present_count++;
    s_presented_va = f->va;
    if (f->va <= MEM_BYTES - sizeof(uint32_t))
        memcpy(&s_presented_pixel, s_mem + f->va, sizeof(uint32_t));
}

/* Clears, its pixels put into memory as a host renderer's copy would. */
static void table_clear(const Nv2aTarget *t, const Nv2aRenderState *rs, const Nv2aRawClear *c)
{
    (void)rs;
    if (c->flags & 0xF0)
        memcpy(s_mem + t->color_va, &c->argb, 4);
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }
static void write_float(uint32_t address, float value) { memcpy(s_mem + address, &value, 4); }

static void draw_triangle(void)
{
    static const float pos[3][3] = {{0, 0, 0}, {16, 0, 0}, {0, 16, 0}};
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 3; j++)
            write_float(0x2000 + i * 12u + j * 4u, pos[i][j]);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
}

int main(void)
{
    Nv2aBackend table = *nv2a_backend_none();

    table.clear = table_clear;
#if defined(XBOXRECOMP_NV2A_SOFT)
    nv2a_backend_register(nv2a_backend_software());
#endif
    method(0x0208, 0x0008);     /* A8R8G8B8 */
    method(0x0200, 1u << 16);   /* 1x1 clip */
    method(0x0204, 1u << 16);
    method(0x020C, 4);          /* pitch */

    /* Frame 1 draws into A. */
    method(0x0210, FB_A);
    draw_triangle();
    method(0x0130, 0);          /* flip */
    CHECK(s_present_count == 1 && s_presented_va == FB_A);

    /* Frame 2 only clears B. */
    method(0x0210, FB_B);
    method(0x1D90, CLEAR_PIXEL);
    method(0x1D94, 0xF0);       /* colour */
    method(0x0130, 0);
    CHECK(s_present_count == 2 && s_presented_va == FB_B);
#if defined(XBOXRECOMP_NV2A_SOFT)
    CHECK(s_presented_pixel == CLEAR_PIXEL);
#endif

    /* Frame 3 clears C through another back end; frame 4 only A's depth,
     * which shows nothing new. */
    nv2a_backend_register(&table);
    s_windows = 0;
    method(0x0210, FB_C);
    method(0x1D94, 0xF0);
    CHECK(s_windows == 1);
    method(0x0130, 0);
    CHECK(s_present_count == 3 && s_presented_va == FB_C);
    CHECK(s_presented_pixel == CLEAR_PIXEL);
    method(0x0210, FB_A);
    method(0x1D94, 0x03);
    CHECK(s_windows == 1);
    method(0x0130, 0);
    CHECK(s_presented_va == FB_C);

    if (!s_fail)
        puts("NV2A clear-only frame: ok");
    return s_fail;
}
