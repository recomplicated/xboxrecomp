/* --list: what each draw and clear of one frame was given: where it drew, with
 * what textures, blending, depth, stencil and combiners. */
#include <stdio.h>
#include <stdlib.h>

#include "replay.h"

static long s_frame = -1;               /* the frame to list */
static int s_methods;                   /* --list-methods */
static int s_on;                        /* in it, in the last pass */
static uint32_t s_clear;                /* CLEAR_SURFACE's flags */

int list_frame_arg(const char *s)
{
    char *end;

    s_frame = strtol(s, &end, 10);
    return end != s && !*end && s_frame >= 0;
}

void list_methods(void) { s_methods = 1; }
int list_methods_on(void) { return s_methods; }
int list_on(void) { return s_frame >= 0; }

void list_frame(uint32_t frame, int last_pass)
{
    s_on = last_pass && s_frame == (long)frame;
    if (s_on)
        printf("frame %u:\n", frame);
}

/* Every command, before it is executed. */
void list_word(uint32_t subch, uint32_t method, uint32_t param)
{
    if (!s_on)
        return;
    if (subch == 0 && method == 0x1D94)
        s_clear = param;
    if (s_methods)
        printf("    %u:%04X = %08X\n", subch, method, param);
}

static void target(const Nv2aTarget *t)
{
    printf(" to %08X pitch %u format %08X, %ux%u+%u+%u, depth %08X\n", t->color_va,
           t->color_pitch, t->format, t->clip_w, t->clip_h, t->clip_x, t->clip_y, t->zeta_va);
}

void list_clear(const Nv2aTarget *t)
{
    if (!s_on)
        return;
    printf("clear %02X", s_clear);
    target(t);
}

static void combiners(const Nv2aCombiner *c)
{
    uint32_t i, n = c->control & 0xFF;

    printf("  combiners: control %08X, textures %05X, final %08X %08X\n", c->control,
           c->stage_program, c->final0, c->final1);
    for (i = 0; i < n && i < 8; i++)
        printf("    stage %u: in %08X %08X, out %08X %08X, constants %08X %08X\n", i,
               c->color_icw[i], c->alpha_icw[i], c->color_ocw[i], c->alpha_ocw[i],
               c->factor0[i], c->factor1[i]);
}

/* A draw, with g_draw's number, the one --skip and --watch use. */
void list_batch(const Nv2aRawBatch *b)
{
    static const char *const how[] = { "vertex program", "fixed function", "screen space" };
    const Nv2aRenderState *s = b->state;
    int i;

    if (!s_on)
        return;
    printf("draw %u: primitive %u, ", g_draw, b->prim);
    if (b->inline_data)
        printf("vertices in the commands, ");
    else
        printf("%u indices, ", b->index_count);
    printf("%s", how[b->transform]);
    target(b->target);
    for (i = 0; i < 16 && !b->inline_data; i++)
        if (b->attrs[i].size)
            printf("  attribute %d: at %08X, type %u size %u stride %u\n", i,
                   b->attrs[i].offset, b->attrs[i].type,
                   b->attrs[i].size, b->attrs[i].stride);
    for (i = 0; i < 4; i++)
        if (b->textures[i].valid)
            printf("  texture %d: %08X %ux%u format %02X, %u levels, wrap %u %u, filter %08X%s\n",
                   i, b->textures[i].t.offset, b->textures[i].t.width, b->textures[i].t.height,
                   b->textures[i].t.color, b->textures[i].t.levels, b->textures[i].t.addr_u,
                   b->textures[i].t.addr_v, b->textures[i].t.filter,
                   b->textures[i].cube ? ", cube" : "");
    if (s->blend_enable)
        printf("  blend %X %X, equation %X\n", s->blend_src, s->blend_dst, s->blend_eq);
    if (s->alpha_test_enable)
        printf("  alpha test %X against %u\n", s->alpha_func, s->alpha_ref);
    printf("  depth test %u %X, write %u; colour mask %08X; cull %u %X\n", s->depth_test_enable,
           s->depth_func, s->depth_write, s->color_mask, s->cull_enable, s->cull_face);
    if (s->stencil_enable)
        printf("  stencil %X, ref %X, mask %X, write %X, ops %X %X %X\n", s->stencil_func,
               s->stencil_ref, s->stencil_func_mask, s->stencil_write_mask, s->stencil_fail,
               s->stencil_zfail, s->stencil_zpass);
    if (b->combiner)
        combiners(b->combiner);
}
