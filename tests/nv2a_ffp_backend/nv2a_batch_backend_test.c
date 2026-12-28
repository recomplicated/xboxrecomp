/*
 * A back end (nv2a_backend.h): what a batch, a clear and a vertex program
 * look like on arrival, what a table without small batches is not handed,
 * and that a removal or another version leaves the executor's own drawing.
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend.h"
#include "nv2a_backend_services.h"

#define MEM_BYTES 0x10000u
#define COLOR_AT  0x8000u
#define ZETA_AT   0xA000u

static uint8_t s_mem[MEM_BYTES];
static int s_fail;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

/* What the executor needs from the rest of the runtime. */
#include "../common/nv2a_exec_stubs.h"

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);

static void method(uint32_t number, uint32_t value)
{
    nv2a_pb_exec_method(0, number, value);
}

static void method_float(uint32_t number, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    method(number, bits);
}

static void put_float(uint32_t address, float value)
{
    memcpy(s_mem + address, &value, sizeof value);
}

static int near(float a, float b) { return fabsf(a - b) < 1e-3f; }

/* ---- The back end under test: keeps a copy of the last call. ---------- */

static struct {
    int draws, clears;
    Nv2aRawBatch b;
    uint32_t indices[8];
    Nv2aBatchAttr attrs[16];
    Nv2aBatchTexture textures[4];
    Nv2aCombiner combiner;
    Nv2aRenderState state;
    Nv2aTarget target;
    uint32_t reg_0394, reg_09F8;
    uint32_t program0[4];
    float c5[4];
    float inline0[4];
    float inline24[24];                 /* the first 96 bytes */
    int transformed;
    Nv2aVshOutput out[4];
    float from[4][4];
    Nv2aRawClear clear;
    Nv2aTarget clear_target;
    Nv2aRenderState clear_state;
} s_got;

/* A whole immediate batch, for test_immediate_packets. */
#define IMM_REGS_FROM 0x1500u
#define IMM_REGS_TO   0x1B00u
typedef struct {
    uint32_t prim, index_count, inline_bytes;
    Nv2aBatchAttr attrs[16];
    uint32_t regs[(IMM_REGS_TO - IMM_REGS_FROM) / 4];
    uint8_t inline_data[0x4000];
} ImmShot;
static ImmShot s_shot;

static void on_draw(const Nv2aRawBatch *b)
{
    uint32_t n = b->index_count < 4 ? b->index_count : 4;

    s_got.draws++;
    s_got.b = *b;
    memcpy(s_got.indices, b->indices,
           (b->index_count < 8 ? b->index_count : 8) * sizeof(uint32_t));
    memcpy(s_got.attrs, b->attrs, sizeof s_got.attrs);
    memcpy(s_got.textures, b->textures, sizeof s_got.textures);
    if (b->combiner)
        s_got.combiner = *b->combiner;
    s_got.state = *b->state;
    s_got.target = *b->target;
    s_got.reg_0394 = b->regs[0x0394 / 4];
    s_got.reg_09F8 = b->regs[0x09F8 / 4];
    memcpy(s_got.program0, b->program[0], sizeof s_got.program0);
    memcpy(s_got.c5, b->constants[5], sizeof s_got.c5);
    if (b->inline_data && b->inline_bytes >= sizeof s_got.inline0)
        memcpy(s_got.inline0, b->inline_data, sizeof s_got.inline0);
    if (b->inline_data)
        memcpy(s_got.inline24, b->inline_data,
               b->inline_bytes < sizeof s_got.inline24 ? b->inline_bytes : sizeof s_got.inline24);
    if (b->inline_data && b->inline_bytes <= sizeof s_shot.inline_data) {
        memset(&s_shot, 0, sizeof s_shot);
        s_shot.prim = b->prim;
        s_shot.index_count = b->index_count;
        s_shot.inline_bytes = b->inline_bytes;
        memcpy(s_shot.attrs, b->attrs, sizeof s_shot.attrs);
        memcpy(s_shot.regs, &b->regs[IMM_REGS_FROM / 4], sizeof s_shot.regs);
        memcpy(s_shot.inline_data, b->inline_data, b->inline_bytes);
    }
    s_got.transformed = nv2a_batch_transform(0, n, s_got.out);
    CHECK(!nv2a_batch_transform(b->index_count, 1, s_got.out));   /* past the end */
    CHECK(!nv2a_batch_positions(b->index_count, 1, s_got.from));
    CHECK(nv2a_batch_positions(0, n, s_got.from));
}

static void on_clear(const Nv2aTarget *t, const Nv2aRenderState *rs,
                     const Nv2aRawClear *c)
{
    s_got.clears++;
    s_got.clear = *c;
    s_got.clear_target = *t;
    s_got.clear_state = *rs;
}

static struct { int clears, reports, idles, accept; Nv2aReport r; } s_rep;

static void on_report_clear(void) { s_rep.clears++; }

static int on_report(const Nv2aReport *r)
{
    s_rep.reports++;
    s_rep.r = *r;
    return s_rep.accept;
}

static void on_idle(void) { s_rep.idles++; }

static struct { int calls; uint32_t va, bytes; } s_freed;

static void on_memory_freed(uint32_t va, uint32_t bytes)
{
    s_freed.calls++;
    s_freed.va = va;
    s_freed.bytes = bytes;
}

static Nv2aBackend s_ours;

static void register_ours(void)
{
    s_ours = *nv2a_backend_none();
    s_ours.draw = on_draw;
    s_ours.clear = on_clear;
    s_ours.memory_freed = on_memory_freed;
    s_ours.report_clear = on_report_clear;
    s_ours.report = on_report;
    s_ours.idle = on_idle;
    nv2a_backend_register(&s_ours);
}

/* A 16x8 surface, positions at 0x2000 (float4 x 3) under an orthographic
 * composite matrix. */
static void configure(void)
{
    static const float matrix[16] = {
        8, 0, 0, 8,   0, -4, 0, 4,   0, 0, 1, 0,   0, 0, 0, 1,
    };
    static const float pos[12] = { -1, -1, 0, 1,   1, -1, 0, 1,   0, 1, 0, 1 };
    unsigned i;

    method(0x0208, 0x0118);                      /* 32-bit colour, Z16, pitch */
    method(0x0200, 16u << 16);
    method(0x0204, 8u << 16);
    method(0x020C, 64u | (32u << 16));
    method(0x0210, COLOR_AT);
    method(0x0214, ZETA_AT);
    for (i = 0; i < 16; i++)
        method_float(0x0680 + 4 * i, matrix[i]);
    method(0x1E94, 0);                           /* fixed function */
    for (i = 0; i < 12; i++)
        put_float(0x2000 + 4 * i, pos[i]);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (4 << 4) | (16 << 8));
}

static void draw_arrays(uint32_t prim, uint32_t first, uint32_t count)
{
    method(0x17FC, prim);
    method(0x1810, first | ((count - 1u) << 24));
    method(0x17FC, 0);
}

static void test_fixed_function(void)
{
    memset(s_mem + COLOR_AT, 0, 64 * 8);
    method_float(0x0394, 0.25f);
    method(0x09F8, 0x12345678u);                 /* no field of its own */
    draw_arrays(5, 0, 3);
    CHECK(s_got.draws == 1 && s_got.b.prim == 5 && s_got.b.index_count == 3);
    CHECK(s_got.indices[0] == 0 && s_got.indices[2] == 2);
    CHECK(s_got.b.inline_data == NULL);
    CHECK(s_got.b.transform == NV2A_TRANSFORM_FIXED);
    CHECK(s_got.attrs[0].offset == 0x2000 && s_got.attrs[0].type == 2);
    CHECK(s_got.attrs[0].size == 4 && s_got.attrs[0].stride == 16);
    /* an attribute nobody wrote reads 0,0,0,0, as on the console */
    CHECK(s_got.attrs[3].size == 0 && near(s_got.attrs[3].current[3], 0));
    CHECK(s_got.target.color_va == COLOR_AT && s_got.target.zeta_va == ZETA_AT);
    CHECK(s_got.target.color_pitch == 64 && s_got.target.zeta_pitch == 32);
    CHECK(s_got.target.format == 0x0118 && s_got.target.bytes_per_pixel == 4);
    CHECK(s_got.target.clip_w == 16 && s_got.target.clip_h == 8);
    CHECK(s_got.target.aa_sx == 1 && s_got.target.aa_sy == 1);
    CHECK(s_got.b.combiner == NULL);
    CHECK(near(s_got.state.depth_min, 0.25f));
    CHECK(s_got.reg_0394 == 0x3E800000u && s_got.reg_09F8 == 0x12345678u);
    CHECK(s_got.transformed);
    CHECK(near(s_got.out[0].pos[0], 0) && near(s_got.out[0].pos[1], 8));
    CHECK(near(s_got.out[1].pos[0], 16) && near(s_got.out[2].pos[1], 0));
    CHECK(near(s_got.from[1][0], 1) && near(s_got.from[1][1], -1) && near(s_got.from[1][3], 1));
    CHECK(!nv2a_batch_transform(0, 1, s_got.out));   /* outside draw() */
    CHECK(!nv2a_batch_positions(0, 1, s_got.from));
    {
        unsigned i, touched = 0;
        for (i = 0; i < 64 * 8; i++)
            touched |= s_mem[COLOR_AT + i];
        CHECK(!touched);                         /* drawn once, not twice */
    }
}

/* Lit from behind: nxdk_pgraph_tests' TwoSidedLighting, whose picture from the
 * hardware has the back face's colours within 3 of 255 of these. */
static void test_two_sided(void)
{
    static const struct { uint32_t reg; float v[3]; } lit[] = {
        { 0x0A10, { 0.031373f, 0.031373f, 0.031373f } },    /* scene, front */
        { 0x17A0, { 0, 0, 0 } },
        { 0x1000, { 0, 0, 0 } },                            /* light 0: ambient */
        { 0x100C, { 1, 0, 0.25f } },                        /* diffuse */
        { 0x1034, { 0, 0, 1 } },                            /* direction */
        { 0x0C00, { 0, 0, 0.25f } },                        /* its back colours */
        { 0x0C0C, { 0, 0.75f, 0.35f } },
        { 0x0C40, { 9, 9, 9 } },                            /* light 1's, off */
    };
    unsigned i, k;

    for (i = 0; i < 16; i++)
        method_float(0x0480 + 4 * i, i % 5 ? 0.0f : 1.0f);
    for (i = 0; i < sizeof lit / sizeof lit[0]; i++)
        for (k = 0; k < 3; k++)
            method_float(lit[i].reg + 4 * k, lit[i].v[k]);
    method_float(0x03B4, 1.0f);
    method_float(0x17AC, 0.5f);
    method(0x0298, 0);
    method(0x03BC, 1);
    method(0x0314, 1);
    for (i = 0; i < 4; i++) {
        put_float(0x2800 + 12 * i, 0);
        put_float(0x2804 + 12 * i, 0);
        put_float(0x2808 + 12 * i, -1);
    }
    method(0x1720 + 4 * 2, 0x2800);
    method(0x1760 + 4 * 2, 2u | 3u << 4 | 12u << 8);
    method(0x17C4, 1);
    draw_arrays(5, 0, 3);
    CHECK(s_got.transformed);
    CHECK(near(s_got.out[0].d0[0], 0.031373f) && near(s_got.out[0].d0[3], 1));
    CHECK(near(s_got.out[0].b0[0], 0) && near(s_got.out[0].b0[1], 0.75f));
    CHECK(near(s_got.out[0].b0[2], 0.6f) && near(s_got.out[0].b0[3], 0.5f));
    CHECK(near(s_got.out[0].b1[0], 0) && near(s_got.out[0].b1[3], 1));
    method(0x0298, 1u << 12);                    /* the back diffuse: the vertex's */
    for (i = 0; i < 16; i++)
        put_float(0x2900 + 4 * i, 0.5f);
    method(0x1720 + 4 * 3, 0x2900);
    method(0x1760 + 4 * 3, 2u | 4u << 4 | 16u << 8);
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d0[0], 0.031373f) && near(s_got.out[0].b0[1], 0.375f));
    method(0x0298, 0);
    method(0x0314, 0);                           /* unlit */
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d0[0], 0.5f) && near(s_got.out[0].b0[1], 0));
    CHECK(near(s_got.out[0].b0[3], 1));
    method(0x17C4, 0);
    method(0x1760 + 4 * 2, 2);
    method(0x1760 + 4 * 3, 2);
    /* The draws left their last vertex's values current: the normal and
     * the colour, now without arrays (gpu lab v17, v20 attr.carry). */
    draw_arrays(5, 0, 3);
    CHECK(s_got.attrs[3].size == 0 && near(s_got.attrs[3].current[0], 0.5f));
    CHECK(s_got.attrs[2].size == 0 && near(s_got.attrs[2].current[2], -1));
}

/* Highlights: SET_SPECULAR_PARAMS' curve of n.h, (x - 0.5) / (1.5 - x) here. */
static void test_highlights(void)
{
    static const struct { uint32_t reg; float v[3]; } lit[] = {
        { 0x0A10, { 0.1f, 0.1f, 0.1f } }, { 0x1000, { 0, 0, 0 } }, { 0x100C, { 0, 0, 0 } },
        { 0x1018, { 1, 0.5f, 0 } }, { 0x1028, { 0, 0, -0.75f } }, { 0x1034, { 0, 0, -1 } },
        { 0x09E0, { -0.5f, -1, 1.5f } },
    };
    unsigned i, k;

    for (i = 0; i < 16; i++)
        method_float(0x0480 + 4 * i, i % 5 ? 0.0f : 1.0f);
    for (i = 0; i < sizeof lit / sizeof lit[0]; i++)
        for (k = 0; k < 3; k++)
            method_float(lit[i].reg + 4 * k, lit[i].v[k]);
    for (i = 0; i < 4; i++)
        for (k = 0; k < 3; k++)
            put_float(0x2800 + 12 * i + 4 * k, k == 2 ? -1.0f : 0.0f);
    method(0x1720 + 4 * 2, 0x2800);
    method(0x1760 + 4 * 2, 2u | 3u << 4 | 12u << 8);
    method(0x0298, 0);
    method(0x03BC, 1);
    method(0x0314, 1);
    method(0x0294, 1);
    method(0x03B8, 0);
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d1[0], 0));
    method(0x03B8, 1);                           /* n.h = 0.75: a third */
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d0[0], 0.1f));
    CHECK(near(s_got.out[0].d1[0], 1 / 3.0f) && near(s_got.out[0].d1[1], 1 / 6.0f));
    method(0x0294, 0);                           /* in with the colour */
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d0[0], 0.1f + 1 / 3.0f) && near(s_got.out[0].d1[0], 0));
    method_float(0x1034 + 8, 1);                 /* the light behind */
    draw_arrays(5, 0, 3);
    CHECK(near(s_got.out[0].d0[0], 0.1f));
    method(0x03B8, 0);
    method(0x0314, 0);
    method(0x1760 + 4 * 2, 2);
}

/* Batches of one or two vertices are handed over like any other. */
static void test_points(void)
{
    int before = s_got.draws;

    draw_arrays(1, 2, 1);
    CHECK(s_got.draws == before + 1);
    CHECK(s_got.b.prim == 1 && s_got.b.index_count == 1);
    CHECK(s_got.indices[0] == 2);
}

static void test_textures_and_combiner(void)
{
    unsigned i;

    for (i = 0; i < 4; i++) {
        method(0x1B00 + 0x40 * i, 0x3000 + 0x100 * i);
        /* A8R8G8B8 swizzled, BORDER from the colour, 2 levels, 4x8 */
        method(0x1B04 + 0x40 * i, 0x28u | (0x06u << 8) | (2u << 16)
                                | (2u << 20) | (3u << 24));
        method(0x1B08 + 0x40 * i, 0x00010203u);
        method(0x1B14 + 0x40 * i, 0x02000000u + i);
        method(0x1B24 + 0x40 * i, 0xFF000000u + i);
    }
    method(0x1E60, 0x00000002u);                 /* COMBINER_CONTROL */
    method(0x0AC0, 0x11223344u);                 /* COLOR_ICW 0 */
    method(0x1E70, 0x00000421u);                 /* SHADER_STAGE_PROGRAM */
    draw_arrays(5, 0, 3);
    for (i = 0; i < 4; i++) {
        CHECK(s_got.textures[i].valid);
        CHECK(s_got.textures[i].t.offset == 0x3000 + 0x100 * i);
        CHECK(s_got.textures[i].t.width == 4 && s_got.textures[i].t.height == 8);
        CHECK(s_got.textures[i].t.color == 0x06 && s_got.textures[i].t.levels == 2);
        CHECK(s_got.textures[i].t.addr_u == 3 && s_got.textures[i].t.addr_v == 2);
        CHECK(s_got.textures[i].t.filter == 0x02000000u + i);
        CHECK(s_got.textures[i].border == 0xFF000000u + i);
        CHECK(s_got.textures[i].border_color == 1 && !s_got.textures[i].cube);
    }
    CHECK(s_got.b.combiner != NULL);
    CHECK(s_got.combiner.control == 2 && s_got.combiner.stage_program == 0x421u);
    CHECK(s_got.combiner.color_icw[0] == 0x11223344u);
}

static void test_inline_and_immediate(void)
{
    int before = s_got.draws;
    unsigned i, k;

    method(0x17FC, 5);
    for (i = 0; i < 3; i++)
        for (k = 0; k < 4; k++)
            method_float(0x1818, (float)(10 * i + k));
    method(0x17FC, 0);
    CHECK(s_got.draws == before + 1);
    CHECK(s_got.b.inline_data != NULL && s_got.b.inline_bytes == 48);
    CHECK(s_got.b.index_count == 3 && s_got.attrs[0].offset == 0);
    CHECK(s_got.attrs[0].stride == 16 && near(s_got.inline0[1], 1));

    method_float(0x1A00 + 16 * 3 + 0, 0.5f);     /* diffuse, all four */
    method_float(0x1A00 + 16 * 3 + 4, 0.25f);
    method_float(0x1A00 + 16 * 3 + 8, 0.125f);
    method_float(0x1A00 + 16 * 3 + 12, 1.0f);
    method(0x17FC, 2);                           /* a line */
    for (i = 0; i < 2; i++)
        for (k = 0; k < 4; k++)
            method_float(0x1518 + 4 * k, (float)(i + k));
    method(0x17FC, 0);
    CHECK(s_got.draws == before + 2 && s_got.b.prim == 2);
    CHECK(s_got.b.index_count == 2 && s_got.b.inline_data != NULL);
    /* Each vertex carries what was written since BEGIN; the diffuse, set
     * before, and the normal, never set, are one value for the batch. */
    CHECK(s_got.attrs[0].size == 4 && s_got.attrs[0].stride == 16);
    CHECK(s_got.attrs[2].size == 0);
    CHECK(s_got.attrs[3].size == 0 && near(s_got.attrs[3].current[0], 0.5f));
    CHECK(s_got.b.inline_bytes == 32 && near(s_got.inline24[4 + 1], 2.0f));

    /* The diffuse written after the first vertex: that one keeps the value
     * it was made with. */
    method(0x17FC, 2);
    for (k = 0; k < 4; k++)
        method_float(0x1518 + 4 * k, (float)k);
    for (k = 0; k < 4; k++)
        method_float(0x1A00 + 16 * 3 + 4 * k, 0.75f);
    for (k = 0; k < 4; k++)
        method_float(0x1518 + 4 * k, (float)(1 + k));
    method(0x17FC, 0);
    CHECK(s_got.draws == before + 3 && s_got.b.index_count == 2);
    CHECK(s_got.attrs[0].stride == 32 && s_got.attrs[3].size == 4);
    CHECK(s_got.attrs[3].offset == 16 && s_got.b.inline_bytes == 64);
    CHECK(near(s_got.inline24[1], 1.0f) && near(s_got.inline24[4], 0.5f));
    CHECK(near(s_got.inline24[8 + 1], 2.0f) && near(s_got.inline24[8 + 4], 0.75f));
    CHECK(s_got.transformed);

    /* SET_NORMAL3F after the first vertex: that one keeps the normal set
     * before BEGIN. */
    for (k = 0; k < 3; k++)
        method_float(0x1530 + 4 * k, k == 0 ? 1.0f : 0.0f);
    method(0x17FC, 2);
    for (k = 0; k < 4; k++)
        method_float(0x1518 + 4 * k, (float)k);
    for (k = 0; k < 3; k++)
        method_float(0x1530 + 4 * k, k == 2 ? 1.0f : 0.0f);
    for (k = 0; k < 4; k++)
        method_float(0x1518 + 4 * k, (float)(1 + k));
    method(0x17FC, 0);
    CHECK(s_got.draws == before + 4 && s_got.b.index_count == 2);
    CHECK(s_got.attrs[2].size == 4 && s_got.attrs[2].offset == 16);
    CHECK(near(s_got.inline24[4], 1.0f) && near(s_got.inline24[6], 0.0f));
    CHECK(near(s_got.inline24[8 + 4], 0.0f) && near(s_got.inline24[8 + 6], 1.0f));
    /* The title's own arrays are back. */
    draw_arrays(5, 0, 3);
    CHECK(s_got.attrs[0].offset == 0x2000 && s_got.b.inline_data == NULL);
}

/* ---- Immediate vertex data by the packet (nv2a_pb_exec_imm_run). ------- */

extern uint32_t nv2a_pb_exec_imm_run(uint32_t method, const uint32_t *p, uint32_t n);

typedef struct { uint32_t method, count; } ImmPacket;

#define D2F(attr) (0x1880u + 8u * (attr))
#define D2S(attr) (0x1900u + 4u * (attr))
#define D4UB(attr) (0x1940u + 4u * (attr))
#define D4S(attr) (0x1980u + 8u * (attr))
#define D4F(attr) (0x1A00u + 16u * (attr))
#define V3F 0x1500u
#define V4F 0x1518u

/* Each packet one whole attribute, every kind, the position by each. */
static const ImmPacket s_imm_whole[] = {
    { D2F(9), 2 }, { D4UB(3), 1 }, { D2S(10), 1 }, { D4S(11), 2 }, { D4F(4), 4 },
    { D4F(0), 4 },
    { D4UB(3), 1 }, { V3F, 3 },
    { D2F(9), 2 }, { V4F, 4 },
    { D2F(0), 2 },
    { D4UB(0), 1 },
    { D2S(0), 1 },
    { D4S(0), 2 },
};

/* The other shapes: from the middle of an attribute, over two attributes or
 * two kinds, an attribute in two packets. */
static const ImmPacket s_imm_other[] = {
    { D4F(4) + 4, 3 }, { D2F(9) + 4, 1 }, { D4F(4), 8 }, { D4UB(3), 2 },
    { D4F(0), 2 }, { D4F(0) + 8, 2 },
    { D2F(15), 3 },                             /* and DATA2S's attribute 0 */
    { D4F(0), 8 },
    { D4S(11) + 4, 1 }, { D4S(0), 4 },
    { V3F, 2 }, { V3F + 8, 1 },
    { V4F, 3 }, { V4F + 12, 1 },
    { D2S(10), 3 }, { V3F, 3 },
};

/* Attributes first written after the first vertex: 6 and 7 by a whole
 * packet, 8 from its middle, 13 and 14 in one packet. */
static const ImmPacket s_imm_widen[] = {
    { D4F(4), 4 }, { D4F(0), 4 },
    { D4F(6), 4 }, { V3F, 3 },
    { D4UB(7), 1 }, { D2F(8) + 4, 1 }, { D2F(12), 2 }, { V4F, 4 },
    { D4S(13), 4 }, { D4F(0), 4 },
};

/* One batch of points from `packets`, by the packet or word by word, the
 * same words either way, from the same current values. */
static void imm_feed(const ImmPacket *packets, unsigned count, int by_packet, ImmShot *shot)
{
    uint32_t words[8], x = 12345u;               /* a fixed sequence */
    unsigned i, k;
    int before = s_got.draws;

    for (i = 0; i < 16; i++)
        for (k = 0; k < 4; k++)
            method_float(D4F(i) + 4 * k, (float)(i * 4 + k) / 8);
    method(0x17FC, 1);
    for (i = 0; i < count; i++) {
        for (k = 0; k < packets[i].count; k++)
            words[k] = x = x * 1664525u + 1013904223u;
        if (by_packet)
            CHECK(nv2a_pb_exec_imm_run(packets[i].method, words, packets[i].count)
                  == packets[i].count);
        else
            for (k = 0; k < packets[i].count; k++)
                method(packets[i].method + 4 * k, words[k]);
    }
    method(0x17FC, 0);
    CHECK(s_got.draws == before + 1);
    *shot = s_shot;
}

static void imm_both(const ImmPacket *packets, unsigned count, uint32_t vertices,
                     uint32_t stride)
{
    static ImmShot by_packet, by_word;

    imm_feed(packets, count, 1, &by_packet);
    imm_feed(packets, count, 0, &by_word);
    CHECK(by_word.prim == 1 && by_word.index_count == vertices);
    CHECK(by_word.inline_bytes == vertices * stride && by_word.attrs[0].stride == stride);
    CHECK(memcmp(&by_packet, &by_word, sizeof by_word) == 0);
}

static void test_immediate_packets(void)
{
    volatile float byte, by = 255.0f;
    uint32_t i, k, word;
    float got, want;

    /* 0 always; 3, 4, 9, 10 and 11 written before the first vertex. */
    imm_both(s_imm_whole, sizeof s_imm_whole / sizeof s_imm_whole[0], 7, 6 * 16);
    /* 0, 3, 4, 5 and 9, then 15, 1, 11, 10 and 12. */
    imm_both(s_imm_other, sizeof s_imm_other / sizeof s_imm_other[0], 7, 10 * 16);
    /* 0 and 4, then 6, 7, 8, 12, 13 and 14. */
    imm_both(s_imm_widen, sizeof s_imm_widen / sizeof s_imm_widen[0], 4, 8 * 16);

    /* DATA4UB's floats: each byte over 255, to the bit. */
    method(0x17FC, 1);
    for (i = 0; i < 64; i++) {
        word = (4 * i) | (4 * i + 1) << 8 | (4 * i + 2) << 16 | (4 * i + 3) << 24;
        if (i & 1)
            CHECK(nv2a_pb_exec_imm_run(D4UB(3), &word, 1) == 1);
        else
            method(D4UB(3), word);
        for (k = 0; k < 3; k++)
            method_float(V3F + 4 * k, (float)i);
    }
    method(0x17FC, 0);
    CHECK(s_shot.index_count == 64 && s_shot.inline_bytes == 64 * 32);
    CHECK(s_shot.attrs[3].size == 4 && s_shot.attrs[3].offset == 16);
    for (i = 0; i < 256; i++) {
        byte = (float)i;                        /* divided at run time */
        want = byte / by;
        memcpy(&got, s_shot.inline_data + 32 * (i / 4) + 16 + 4 * (i % 4), 4);
        CHECK(memcmp(&got, &want, 4) == 0);
    }
}

static void test_program(void)
{
    uint32_t program_rev, constants_rev;
    unsigned k;

    method(0x1E94, 2);                           /* program */
    method(0x1E9C, 0);                           /* PROGRAM_LOAD */
    for (k = 0; k < 4; k++)
        method(0x0B00 + 4 * k, 0xA0u + k);
    method(0x1EA0, 0);                           /* PROGRAM_START */
    method(0x1EA4, 5);                           /* CONSTANT_LOAD */
    for (k = 0; k < 4; k++)
        method_float(0x0B80 + 4 * k, (float)k + 0.5f);
    draw_arrays(5, 0, 3);
    CHECK(s_got.b.transform == NV2A_TRANSFORM_PROGRAM);
    CHECK(s_got.b.program_start == 0);
    CHECK(s_got.program0[0] == 0xA0 && s_got.program0[3] == 0xA3);
    CHECK(near(s_got.c5[0], 0.5f) && near(s_got.c5[3], 3.5f));
    program_rev = s_got.b.program_revision;
    constants_rev = s_got.b.constants_revision;

    draw_arrays(5, 0, 3);                        /* nothing sent between */
    CHECK(s_got.b.program_revision == program_rev);
    CHECK(s_got.b.constants_revision == constants_rev);
    method(0x1EA4, 5);
    method_float(0x0B80, 9.0f);
    draw_arrays(5, 0, 3);
    CHECK(s_got.b.program_revision == program_rev);
    CHECK(s_got.b.constants_revision != constants_rev);
    CHECK(near(s_got.c5[0], 9.0f));
    method(0x1E9C, 0);
    method(0x0B00, 0xB0);
    draw_arrays(5, 0, 3);
    CHECK(s_got.b.program_revision != program_rev && s_got.program0[0] == 0xB0);
    method(0x1E94, 0);
}

static void test_clear(void)
{
    s_got.clears = 0;
    method(0x1D8C, 0x00FFFF00u);
    method(0x1D90, 0xFF102030u);
    method(0x1D94, 0xF3);
    CHECK(s_got.clears == 1 && s_got.clear.flags == 0xF3);
    CHECK(s_got.clear.argb == 0xFF102030u && s_got.clear.zstencil == 0x00FFFF00u);
    CHECK(!s_got.clear.rect_set);
    CHECK(s_got.clear_target.color_va == COLOR_AT);
    CHECK(s_got.clear_state.zeta_va == ZETA_AT);
    CHECK(s_mem[COLOR_AT] == 0);                 /* not cleared by anyone else */
    method(0x1D98, 2u | (9u << 16));
    method(0x1D9C, 1u | (4u << 16));
    method(0x1D94, 0x01);                        /* depth alone */
    CHECK(s_got.clears == 2 && s_got.clear.flags == 1 && s_got.clear.rect_set);
    CHECK(s_got.clear.rect_h == (2u | (9u << 16)));
    CHECK(s_got.clear.rect_v == (1u | (4u << 16)));
}

extern void nv2a_pb_exec_idle(void);
extern void nv2a_pb_exec_memory_freed(uint32_t va, uint32_t bytes);

/* A freed block is passed on as it is, and not to a table no longer in use. */
static void test_memory_freed(void)
{
    nv2a_pb_exec_memory_freed(0x80123000u, 0x4000u);
    CHECK(s_freed.calls == 1 && s_freed.va == 0x80123000u && s_freed.bytes == 0x4000u);
    nv2a_backend_register(nv2a_backend_none());
    nv2a_pb_exec_memory_freed(0x80123000u, 0x4000u);
    CHECK(s_freed.calls == 1);
    nv2a_backend_register(&s_ours);
}

/* A report is the back end's to write, or the executor's. */
static void test_reports(void)
{
    uint32_t w[4];
    uint64_t first;

    memset(s_mem + 0x3000, 0xFF, 16);
    s_rep.accept = 1;
    nv2a_pb_exec_idle();
    CHECK(s_rep.idles == 0);                     /* none asked for */
    method(0x17C8, 1);
    CHECK(s_rep.clears == 1);
    method(0x17CC, 1);
    method(0x17CC, 0);
    method(0x17D0, 0x01003000u);
    CHECK(s_rep.reports == 1 && s_rep.r.pixels == 0);
    first = s_rep.r.time;
    memcpy(w, s_mem + 0x3000, 16);
    CHECK(w[2] == 0xFFFFFFFFu && w[3] == 0xFFFFFFFFu);
    nv2a_pb_exec_idle();
    nv2a_pb_exec_idle();
    CHECK(s_rep.idles == 1);
    nv2a_batch_report(s_mem + 0x3000, 0x123456789ull, 77);
    memcpy(w, s_mem + 0x3000, 16);
    CHECK(w[0] == 0x23456789u && w[1] == 1 && w[2] == 77 && w[3] == 0);

    s_rep.accept = 0;
    memset(s_mem + 0x3000, 0xFF, 16);
    method(0x17D0, 0x01003000u);
    memcpy(w, s_mem + 0x3000, 16);
    CHECK(s_rep.reports == 2 && s_rep.r.time > first);
    CHECK(w[0] == (uint32_t)s_rep.r.time && w[2] == 0 && w[3] == 0);
    nv2a_pb_exec_idle();
    CHECK(s_rep.idles == 1);

#if defined(XBOXRECOMP_NV2A_SOFT)
    /* What the software back end drew is counted. */
    nv2a_backend_register(nv2a_backend_software());
    method(0x17C8, 1);
    method(0x17CC, 1);
    draw_arrays(5, 0, 3);
    method(0x17CC, 0);
    method(0x17D0, 0x01003000u);
    memcpy(w, s_mem + 0x3000, 16);
    CHECK(w[2] > 0 && s_rep.reports == 2);
    nv2a_backend_register(&s_ours);
#endif
}

#if defined(XBOXRECOMP_NV2A_SOFT)
/* Pixels the software back end counts for a batch, by a report. */
static uint32_t soft_pixels(uint32_t prim, uint32_t count)
{
    uint32_t w[4];

    method(0x17C8, 1);
    method(0x17CC, 1);
    draw_arrays(prim, 0, count);
    method(0x17CC, 0);
    method(0x17D0, 0x01003000u);
    memcpy(w, s_mem + 0x3000, sizeof w);
    return w[2];
}

/* The software back end in its place: the executor draws and clears itself,
 * and a point or a line draws nothing. */
static void test_software_again(void)
{
    int draws = s_got.draws, clears = s_got.clears;

    nv2a_backend_register(nv2a_backend_software());
    method(0x1D94, 0xF0);
    CHECK(s_mem[COLOR_AT] == 0x30 && s_mem[COLOR_AT + 3] == 0xFF);
    CHECK(soft_pixels(1, 1) == 0);
    CHECK(soft_pixels(2, 2) == 0);
    CHECK(soft_pixels(5, 3) > 0);
    CHECK(s_got.draws == draws && s_got.clears == clears);
}
#endif

int main(void)
{
    /* The back end is told of a report each time the walk catches up, not
     * after the default quiet time: what test_reports counts. */
#if defined(_WIN32)
    _putenv_s("RECOMP_NV2A_REPORT_QUIET_US", "0");
#else
    setenv("RECOMP_NV2A_REPORT_QUIET_US", "0", 1);
#endif
    configure();
    register_ours();
    test_fixed_function();
    test_two_sided();
    test_highlights();
    test_points();
    test_textures_and_combiner();
    test_inline_and_immediate();
    test_immediate_packets();
    test_program();
    test_clear();
    test_memory_freed();
    test_reports();
#if defined(XBOXRECOMP_NV2A_SOFT)
    test_software_again();
#endif
    if (!s_fail)
        puts("NV2A batch back end: ok");
    return s_fail;
}
