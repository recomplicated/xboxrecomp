/*
 * A batch's vertices on the CPU: read from the title's arrays, and transformed
 * by its vertex program (nv2a_vsh_interp.c) or as the fixed-function unit
 * does. For the software back end, and for whoever asks through
 * nv2a_batch_transform(); the Vulkan renderer's shaders do this on the card.
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_exec_private.h"

/* Bytes one element of attribute `a` occupies, as nv2a_fetch_attr reads it. */
uint32_t nv2a_attr_elem_bytes(const VertexAttr *a)
{
    uint32_t n = a->size < 4 ? a->size : 4;

    switch (a->type) {
    case 0: case 6: return 4;
    case 1: case 5: return 2u * n;
    case 4:         return n;
    default:        return 4u * n;
    }
}

/* Read attribute `a` of vertex `index` as floats. Only the float and the
 * normalised-byte types appear in practice; anything else returns 0 so a
 * caller sees a degenerate vertex rather than reading past the array. */
int nv2a_fetch_attr(const VertexAttr *a, uint32_t index, float out[4])
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;
    uint32_t i;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!a->size && g_gpu.imm_drawing && a >= g_gpu.attr && a < g_gpu.attr + NV_VERTEX_ATTRS) {
        memcpy(out, g_gpu.imm_attr[a - g_gpu.attr], 16);    /* not laid out: alike */
        return 1;
    }
    if (!a->size || !a->stride)
        return 0;
    if (g_gpu.inline_active) {
        /* The batch arrived as INLINE_ARRAY, so `offset` is a byte offset into
         * the buffered payload rather than a guest address -- and 0 is a legal
         * one there, which is why the offset test is on the other side of this
         * branch. */
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        if (at + 4 > (size_t)g_gpu.inline_count * 4)
            return 0;
        p = (const uint8_t *)g_gpu.inline_buf + at;
    } else {
        uint64_t at = (uint64_t)a->offset + (uint64_t)index * a->stride;

        if (!a->offset || !nv2a_guest_span_ok(at, nv2a_attr_elem_bytes(a)))
            return 0;
        p = mem + at;
    }

    switch (a->type) {
    case 0:                                  /* D3DCOLOR */
        /* A DWORD 0xAARRGGBB, so little-endian bytes are B,G,R,A -- not the
         * component order of every other format here. Returned as R,G,B,A so
         * callers need not know which format the title chose. */
        out[0] = (float)p[2] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
        return 1;
    case 2:                                  /* float */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = ((const float *)p)[i];
        return 1;
    case 4:                                  /* unsigned byte, normalised */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)p[i] / 255.0f;
        return 1;
    /* The formats 3D geometry uses and screen-space quads never did. */
    case 1:                                  /* signed short, normalised */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)((const int16_t *)p)[i] / 32767.0f;
        return 1;
    case 5:                                  /* signed short, as is */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)((const int16_t *)p)[i];
        return 1;
    case 6: {                                /* packed 11:11:10 normal */
        uint32_t v = *(const uint32_t *)p;
        out[0] = (float)((int32_t)(v << 21) >> 21) / 1023.0f;
        out[1] = (float)((int32_t)(v << 10) >> 21) / 1023.0f;
        out[2] = (float)((int32_t)v >> 22) / 511.0f;
        return 1;
    }
    default:
        return 0;
    }
}

/* Attribute 3 is diffuse colour in every NV2A layout that sets one. Absent it,
 * white -- a visible wrong colour beats an invisible correct one during
 * bring-up. */
/* Which attribute carries the colour.
 *
 * Slot 3 is diffuse by convention and titles that follow it are read straight
 * from there. Half-Life 2 does not: its vertex is position, colour, texcoord
 * at stride 24, and the colour arrives in slot 5. So fall back to the format
 * rather than the slot number -- D3DCOLOR is the one attribute type that is
 * only ever a colour, which makes it a stronger signal than the convention. */
const VertexAttr *nv2a_color_attr(void)
{
    uint32_t a;

    if (g_gpu.attr[3].offset && g_gpu.attr[3].stride)
        return &g_gpu.attr[3];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (g_gpu.attr[a].type == 0 && g_gpu.attr[a].size == 4
                && g_gpu.attr[a].offset && g_gpu.attr[a].stride)
            return &g_gpu.attr[a];
    return &g_gpu.attr[3];
}

/* Attribute 9 is texture coordinate 0 in the NV2A vertex layout, the same way
 * 0 is position and 3 is diffuse -- for a title that follows the convention.
 *
 * Half-Life 2 does not, in either place. Its menu and HUD vertex is position,
 * colour, texcoord at stride 24, with the colour in slot 5 and the texcoords
 * in slot 7, so reading slot 9 found nothing and every batch drew untextured.
 * That is invisible rather than wrong-looking: the menu paints a full-screen
 * quad and then draws its text over it, and with no sampling both come out
 * white, so the screen is blank white and nothing suggests the text was ever
 * drawn.
 *
 * Falling back to the format works because the three attributes of such a
 * vertex are distinguishable: position is float3, colour is D3DCOLOR, and a
 * float2 is a texture coordinate and nothing else.
 *
 * ponytail: takes the first float2 it finds, so a title with two texcoord sets
 * gets stage 0's -- which is what this single-texture rasteriser samples
 * anyway. Multi-texture wants the D3D11 translator, not another heuristic. */
const VertexAttr *nv2a_texcoord_attr(void)
{
    uint32_t a;

    if (g_gpu.attr[9].offset && g_gpu.attr[9].stride)
        return &g_gpu.attr[9];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (g_gpu.attr[a].type == 2 && g_gpu.attr[a].size == 2
                && g_gpu.attr[a].offset && g_gpu.attr[a].stride)
            return &g_gpu.attr[a];
    return &g_gpu.attr[9];
}

/* Texel coordinates, whichever convention the title used.
 *
 * The two are not interchangeable and the format decides which is in force: a
 * swizzled texture is addressed in [0,1], a linear one in texels. Both are
 * scaled to texels here so that everything downstream -- the barycentric
 * interpolation and the sampler -- works in one unit.
 *
 * This mattered the moment swizzled formats became samplable. Normalised
 * coordinates truncated to a texel index land on texel 0 for any coordinate
 * below 1.0, so a whole quad sampled a single texel and came out flat: the
 * background painted one near-black colour, which looks like a texture that
 * decoded wrong rather than one that was never indexed. */
int nv2a_fetch_texcoord(uint32_t index, float out[2])
{
    float t[4];

    if (!nv2a_fetch_attr(nv2a_texcoord_attr(), index, t))
        return 0;
    out[0] = t[0];
    out[1] = t[1];
    if (tex_size_from_format(g_gpu.texs[0].color)) {
        out[0] *= (float)g_gpu.texs[0].width;
        out[1] *= (float)g_gpu.texs[0].height;
    }
    return 1;
}

/* The surface's anti-aliasing scale, never below 1, for positions that arrive
 * in logical pixels (pre-transformed vertices) and must land in real ones. */
float nv2a_aa_scale_x(void) { return g_gpu.aa_sx > 1.0f ? g_gpu.aa_sx : 1.0f; }
float nv2a_aa_scale_y(void) { return g_gpu.aa_sy > 1.0f ? g_gpu.aa_sy : 1.0f; }

/* ---- Fixed-function transform and lighting --------------------------------
 *
 * With TRANSFORM_EXECUTION_MODE on "fixed" (not "program") and a composite
 * matrix uploaded, attribute 0 is an object-space position and the hardware
 * computes
 *     clip[i] = sum_j M[4i+j] * pos[j]
 * with the 16 floats in the order the methods deliver them (translation in
 * M[3], M[7], M[11]; X-Men Legends' menu matrix ends in the row 0 0 0 1), then
 *     screen = clip.xyz / clip.w + viewport offset (c[59]).
 * So on the console once the offset is written whole, as D3D writes it
 * (GPU lab v24, v26: Splinter Cell's 0.53125 puts it on the same pixel as
 * its light program, which needs that). The console's fixed function takes
 * up a new offset when 0x0A28 (z) is written; x and y written alone leave
 * the old one (one pixel right and down from the lab's start-up state,
 * v19-v22, v26). Not modelled: no captured game writes it so. The
 * composite matrix carries the viewport scale for the *logical* surface;
 * with anti-aliasing the result is scaled up to the real surface.
 *
 * The result is handed on in the same shape a vertex program produces
 * (Nv2aVshOutput, position already in screen space, w the clip w), so a
 * fixed-function batch shares the program path's near-plane clipping,
 * texturing, combiners and depth buffer.
 *
 * ponytail: of the texture-coordinate generation no linear modes (the stream's
 * coordinates stay), no point sprites. */

/* Is this batch transformed by the fixed-function unit? Where its vertices
 * come from (arrays, INLINE_ARRAY, SET_VERTEX) makes no difference. */
int nv2a_batch_is_ffp(void)
{
    return g_gpu.composite_set && (g_gpu.xf_mode & 3) != 2;
}

/* Fixed-function vertex lighting (SET_LIGHTING_ENABLE).
 *
 * With lighting on, the diffuse colour the combiners see is computed per
 * vertex from the normal and up to eight lights; the vertex's own colour
 * stream is ignored unless SET_COLOR_MATERIAL routes it in. Using the colour
 * stream anyway is what drew every lit mesh -- characters, streets -- black.
 *
 * XDK D3D pre-multiplies material into the light colours and folds
 * emission + material ambient * global ambient into SCENE_AMBIENT_COLOR, so
 * the hardware sum is simply
 *   colour = scene_ambient + sum_i atten_i * (ambient_i + diffuse_i * max(0, N.L_i))
 * with alpha from SET_MATERIAL_ALPHA. With emission or ambient taken from the
 * vertex, D3D puts what its colour is multiplied by into SET_MATERIAL_EMISSION
 * instead: 1, or the global ambient. Everything is in eye space.
 *
 * ponytail: normals go through the model-view matrix itself rather than the
 * inverse transpose (exact for rotations and uniform scale), no spot cones, no
 * highlights on back faces. Add them when a mesh looks wrong rather than dark. */
#define NV_LIGHTS 8

/* RECOMP_FFP_FLIP_NORMALS: a compatibility option, off by default. See
 * lit_color(). */
static int ffp_flip_normals(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("RECOMP_FFP_FLIP_NORMALS") != NULL;
    return on;
}

/* The normal a fixed-function vertex is lit with: attribute 2's array, or
 * with none its current value (SET_VERTEX_DATA*, SET_NORMAL3F, or the last
 * normal of an array draw), as the console lights inline, immediate and
 * array draws without a normal array (gpu lab v17-v18). */
static void ffp_normal(uint32_t index, float nrm[4])
{
    if (g_gpu.attr[2].size)
        nv2a_fetch_attr(&g_gpu.attr[2], index, nrm);         /* unreadable: 0,0,0,1 */
    else
        memcpy(nrm, g_gpu.imm_attr[2], 4 * sizeof *nrm);
}

/* An array or inline-array draw leaves its last vertex's values as the
 * current ones of every attribute it had an array for (gpu lab v17 for the
 * normal, v20 attr.carry for 1-15). The position (0) is not measured. */
void nv2a_keep_last_values(void)
{
    float v[4];
    uint32_t a;

    if (!g_gpu.idx_count)
        return;
    for (a = 1; a < NV_VERTEX_ATTRS; a++)
        if (g_gpu.attr[a].size
                && nv2a_fetch_attr(&g_gpu.attr[a], g_gpu.idx[g_gpu.idx_count - 1], v))
            memcpy(g_gpu.imm_attr[a], v, sizeof v);
}

/* SET_SKIN_MODE: the vertex is blended between model-view matrices 0 to 3
 * with the weights in attribute 1. The modes are XDK D3D's D3DRS_VERTEXBLEND
 * values: odd ones (1, 3, 5) give one weight fewer than the matrices (2, 3,
 * 4), the last being 1 less the others, as D3D's D3DVBF_nWEIGHTS; even ones
 * (2, 4, 6) give one weight for each of 2, 3 or 4 matrices. With skinning on,
 * XDK D3D sends the composite matrix as the projection alone (DOAX: no
 * rotation, no translation), so it is applied to the blended eye position.
 * Normals blend through the inverse model-view matrices (0x0580 on), which
 * hold each matrix's inverse transpose.
 *
 * ponytail: the even modes are from D3D's naming, not seen in a title yet. */
static int skin_matrices(void)
{
    uint32_t mode = g_gpu_reg[0x0328 / 4];

    return mode >= 1 && mode <= 6 ? (int)(mode + 3) / 2 : 0;
}

/* The eye-space position (w kept) and normal of a skinned vertex: 0 with
 * skinning off or the position missing. n may be NULL. */
static int skinned_eye(uint32_t index, float e[4], float n[3])
{
    uint32_t mode = g_gpu_reg[0x0328 / 4];
    int mats = skin_matrices(), k, i;
    float pos[4], nrm[4], wt[4], w[4], left = 1.0f;

    if (!mats || !nv2a_fetch_attr(&g_gpu.attr[0], index, pos))
        return 0;
    nv2a_fetch_attr(&g_gpu.attr[1], index, wt);
    for (k = 0; k < mats; k++) {
        w[k] = (mode & 1) && k == mats - 1 ? left : wt[k];
        left -= w[k];
    }
    memset(e, 0, 4 * sizeof *e);
    for (k = 0; k < mats; k++) {
        const float *mv = (const float *)&g_gpu_reg[(0x0480 + 64 * (uint32_t)k) / 4];

        for (i = 0; i < 4; i++)
            e[i] += w[k] * (mv[4 * i] * pos[0] + mv[4 * i + 1] * pos[1]
                            + mv[4 * i + 2] * pos[2] + mv[4 * i + 3] * pos[3]);
    }
    if (n) {
        memset(n, 0, 3 * sizeof *n);
        ffp_normal(index, nrm);
        for (k = 0; k < mats; k++) {
            const float *inv = (const float *)&g_gpu_reg[(0x0580 + 64 * (uint32_t)k) / 4];

            for (i = 0; i < 3; i++)
                n[i] += w[k] * (inv[4 * i] * nrm[0] + inv[4 * i + 1] * nrm[1]
                                + inv[4 * i + 2] * nrm[2]);
        }
    }
    return 1;
}

/* What SET_SPECULAR_PARAMS makes of n.h, h half way between the light (l, a
 * unit vector) and the viewer: (x + L) / (M x + N), 1 where they meet, which
 * D3D fits to a power. An infinite light and viewer have h in a register. */
static float highlight(const float n[3], const float l[3], const float e[3], uint32_t light,
                       int infinite)
{
    float h[3] = { l[0], l[1], l[2] }, v[3], len, x, under;
    int i;

    if (g_gpu_reg[0x0294 / 4] & 0x10000) {          /* SET_LIGHT_CONTROL: local eye */
        const float *eye = nv2a_vsh_constant(56);   /* SET_EYE_POSITION */

        for (i = 0; i < 3; i++)
            v[i] = eye[i] - e[i];
        len = fmaxf(sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), 1e-8f);
        for (i = 0; i < 3; i++)
            h[i] += v[i] / len;
        len = fmaxf(sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]), 1e-8f);
        for (i = 0; i < 3; i++)
            h[i] /= len;
    } else if (infinite) {
        for (i = 0; i < 3; i++)
            h[i] = reg_f(light + 0x28 + 4 * (uint32_t)i);
    }
    x = fmaxf(n[0] * h[0] + n[1] * h[1] + n[2] * h[2], 0.0f);
    under = reg_f(0x09E4) * x + reg_f(0x09E8);
    return under > 1e-8f ? fmaxf(x + reg_f(0x09E0), 0.0f) / under : 0.0f;
}

/* back: what a back face shows, with SET_LIGHT_TWO_SIDE_EN: the normal turned
 * round and the back colours of the lights and the material. shine: the
 * highlights, where SET_LIGHT_CONTROL keeps them apart from the colour. */
static int lit_color(uint32_t index, int back, float out[4], float shine[3])
{
    const float *mv = (const float *)&g_gpu_reg[0x0480 / 4];
    float pos[4], nrm[4], vc[4], e[3], n[3], len;
    uint32_t mask = g_gpu_reg[0x03BC / 4], colmat = g_gpu_reg[0x0298 / 4] >> (back ? 8 : 0), from;
    int i, have_vc, shiny = !back && (g_gpu_reg[0x03B8 / 4] & 1);

    shine[0] = shine[1] = shine[2] = 0.0f;
    /* Lit whenever lighting is on, a normal array or not (ffp_normal()). */
    if (!g_gpu_reg[0x0314 / 4])
        return 0;
    if (skin_matrices()) {
        if (!skinned_eye(index, pos, n))
            return 0;
        memcpy(e, pos, sizeof e);
    } else {
        if (!nv2a_fetch_attr(&g_gpu.attr[0], index, pos))
            return 0;
        ffp_normal(index, nrm);
        for (i = 0; i < 3; i++) {
            e[i] = mv[4 * i] * pos[0] + mv[4 * i + 1] * pos[1]
                 + mv[4 * i + 2] * pos[2] + mv[4 * i + 3];
            n[i] = mv[4 * i] * nrm[0] + mv[4 * i + 1] * nrm[1]
                 + mv[4 * i + 2] * nrm[2];
        }
    }
    have_vc = nv2a_fetch_attr(nv2a_color_attr(), index, vc);
    len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 1e-8f) { n[0] /= len; n[1] /= len; n[2] /= len; }
    if (back) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    /* Optional (RECOMP_FFP_FLIP_NORMALS): light the side the viewer sees.
     * Some meshes carry normals that face away from the camera (X-Men
     * Legends' streets and sidewalks: authentic file data, drawn with culling
     * off), and lighting them as stored leaves only the light's ambient term
     * -- black ground. Flipping a normal that points away from the eye is
     * two-sided lighting with the back material equal to the front one.
     * This is NOT hardware behaviour: it applies even when the title left
     * two-sided lighting off (NV097_SET_TWO_SIDE_LIGHT_EN, method 0x17C4,
     * which X-Men Legends writes as 0), and how the hardware makes such a mesh
     * look right is not established. So it is a compatibility option a game
     * project turns on for meshes it has seen need it, and off otherwise, so
     * it cannot change how any other title is lit.
     * ponytail: per vertex, not per face; exact for flat ground, a vertex on
     * a silhouette may pick the other side. */
    if (!back && ffp_flip_normals() && n[0] * e[0] + n[1] * e[1] + n[2] * e[2] > 0.0f) {
        n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
    }

    for (i = 0; i < 3; i++)
        out[i] = reg_f((back ? 0x17A0u : 0x0A10u) + 4 * (uint32_t)i);
    /* COLOR_MATERIAL, emission (bits 0-1) and ambient (2-3): 1 is the vertex's
     * diffuse colour, 2 its specular one. */
    from = (colmat >> 2) & 3 ? (colmat >> 2) & 3 : colmat & 3;
    if (from) {
        float c[4];

        if (from == 1 ? have_vc : nv2a_fetch_attr(&g_gpu.attr[4], index, c))
            for (i = 0; i < 3; i++)
                out[i] += reg_f((back ? 0x17B0u : 0x03A8u) + 4 * (uint32_t)i)
                        * (from == 1 ? vc[i] : c[i]);
    }
    for (i = 0; i < NV_LIGHTS; i++) {
        uint32_t kind = (mask >> (2 * i)) & 3, b = 0x1000 + (uint32_t)i * 0x80;
        float l[3], att = 1.0f, ndl, amb[3], dif[3];
        int k;

        if (!kind)
            continue;
        if (kind == 1) {                                    /* infinite */
            l[0] = reg_f(b + 0x34); l[1] = reg_f(b + 0x38); l[2] = reg_f(b + 0x3C);
        } else {                                            /* local / spot */
            float d;
            l[0] = reg_f(b + 0x5C) - e[0];
            l[1] = reg_f(b + 0x60) - e[1];
            l[2] = reg_f(b + 0x64) - e[2];
            d = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            if (d > reg_f(b + 0x24) && reg_f(b + 0x24) > 0.0f)
                continue;                                   /* out of range */
            if (d > 1e-8f) { l[0] /= d; l[1] /= d; l[2] /= d; }
            att = reg_f(b + 0x68) + reg_f(b + 0x6C) * d + reg_f(b + 0x70) * d * d;
            att = att > 1e-8f ? 1.0f / att : 1.0f;
        }
        ndl = n[0] * l[0] + n[1] * l[1] + n[2] * l[2];
        if (ndl < 0.0f) ndl = 0.0f;
        for (k = 0; k < 3; k++) {
            uint32_t m = back ? 0x0C00 + (uint32_t)i * 0x40 : b;

            amb[k] = reg_f(m + 0x00 + 4 * k);
            dif[k] = reg_f(m + 0x0C + 4 * k);
            /* COLOR_MATERIAL: 1 in the ambient (bits 2-3) or diffuse (bits
             * 4-5) field takes that material colour from the vertex. */
            if (have_vc && ((colmat >> 2) & 3) == 1) amb[k] *= vc[k];
            if (have_vc && ((colmat >> 4) & 3) == 1) dif[k] *= vc[k];
            out[k] += att * (amb[k] + dif[k] * ndl);
        }
        if (shiny && ndl > 0.0f) {
            float pow = att * highlight(n, l, e, b, kind == 1), c[4];
            uint32_t of = (colmat >> 6) & 3;
            int vertex = of == 1 ? have_vc
                       : of == 2 && nv2a_fetch_attr(&g_gpu.attr[4], index, c);

            for (k = 0; k < 3; k++)
                shine[k] += pow * reg_f(b + 0x18 + 4 * (uint32_t)k)
                          * (!vertex ? 1.0f : of == 1 ? vc[k] : c[k]);
        }
    }
    for (i = 0; i < 3; i++) {
        if (!(g_gpu_reg[0x0294 / 4] & 1)) {
            out[i] += shine[i];
            shine[i] = 0.0f;
        }
        shine[i] = shine[i] < 0.0f ? 0.0f : shine[i] > 1.0f ? 1.0f : shine[i];
    }
    out[3] = (have_vc && ((colmat >> 4) & 3) == 1) ? vc[3] : reg_f(back ? 0x17AC : 0x03B4);
    for (i = 0; i < 4; i++)
        out[i] = out[i] < 0.0f ? 0.0f : out[i] > 1.0f ? 1.0f : out[i];
    return 1;
}

#define TEXGEN_SPHERE      0x2402u
#define TEXGEN_NORMAL      0x8511u
#define TEXGEN_REFLECTION  0x8512u

/* SET_TEXGEN_S, T and R, which take OpenGL's values: what the normal and the
 * view direction in eye space make of a coordinate, in place of the stream's.
 *
 * ponytail: always the local viewer (SET_TEXGEN_VIEW_MODEL). */
static void texture_generation(uint32_t index, Nv2aVshOutput *out)
{
    const float *mv = (const float *)&g_gpu_reg[0x0480 / 4];
    const float *inv = (const float *)&g_gpu_reg[0x0580 / 4];    /* the normals' matrix */
    float n[3] = { 0 }, r[3] = { 0 }, s[3] = { 0 };
    uint32_t st, i, known = 0;

    for (st = 0; st < 4; st++) {
        const uint32_t *mode = &g_gpu_reg[(0x03C0 + 16 * st) / 4];

        for (i = 0; i < 3; i++) {
            if (mode[i] != TEXGEN_NORMAL && mode[i] != TEXGEN_REFLECTION
                && (mode[i] != TEXGEN_SPHERE || i == 2))
                continue;
            if (!known) {
                float pos[4], nrm[4], u[3], len, d;
                int k;

                if (skin_matrices()) {
                    if (!skinned_eye(index, pos, n))
                        return;
                    memcpy(u, pos, sizeof u);
                } else {
                    if (!nv2a_fetch_attr(&g_gpu.attr[0], index, pos)
                        || !nv2a_fetch_attr(&g_gpu.attr[2], index, nrm))
                        return;
                    for (k = 0; k < 3; k++) {
                        u[k] = mv[4 * k] * pos[0] + mv[4 * k + 1] * pos[1]
                             + mv[4 * k + 2] * pos[2] + mv[4 * k + 3] * pos[3];
                        n[k] = inv[4 * k] * nrm[0] + inv[4 * k + 1] * nrm[1]
                             + inv[4 * k + 2] * nrm[2];
                    }
                }
                len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (g_gpu_reg[0x03A4 / 4] && len > 1e-8f)    /* SET_NORMALIZATION_ENABLE */
                    for (k = 0; k < 3; k++)
                        n[k] /= len;
                len = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
                if (len > 1e-8f)
                    for (k = 0; k < 3; k++)
                        u[k] /= len;
                d = 2.0f * (n[0] * u[0] + n[1] * u[1] + n[2] * u[2]);
                for (k = 0; k < 3; k++)
                    r[k] = u[k] - d * n[k];
                len = 2.0f * sqrtf(r[0] * r[0] + r[1] * r[1] + (r[2] + 1.0f) * (r[2] + 1.0f));
                for (k = 0; k < 2; k++)
                    s[k] = (len > 1e-8f ? r[k] / len : 0.0f) + 0.5f;
                known = 1;
            }
            out->tex[st][i] = mode[i] == TEXGEN_NORMAL ? n[i]
                            : mode[i] == TEXGEN_REFLECTION ? r[i] : s[i];
        }
    }
}

/* SET_TEXTURE_MATRIX_ENABLE and SET_TEXTURE_MATRIX, laid out as the composite. */
static void texture_matrix(uint32_t st, float tc[4])
{
    uint32_t at = 0x06C0 + 64 * st, i;
    float in[4];

    if (!g_gpu_reg[(0x0420 + 4 * st) / 4])
        return;
    memcpy(in, tc, sizeof in);
    for (i = 0; i < 4; i++)
        tc[i] = reg_f(at + 16 * i) * in[0] + reg_f(at + 16 * i + 4) * in[1]
              + reg_f(at + 16 * i + 8) * in[2] + reg_f(at + 16 * i + 12) * in[3];
}

/* SET_FOG_GEN_MODE: the distance the fog unit takes from a fixed-function
 * vertex, in place of a program's oFog.x. 1 is the eye distance, 2 the fog
 * plane (SET_FOG_PLANE, c[57]) against the eye position -- XDK D3D sends
 * (0, 0, 1, 0), the eye depth -- 3 the same without its sign, 6 the fog
 * attribute (5) and 0 the specular colour's alpha (attribute 4). eye is
 * the vertex in eye space, w kept. */
static float ffp_fog(uint32_t index, const float eye[4])
{
    const float *plane = nv2a_vsh_constant(57);
    float a[4], d;

    switch (g_gpu_reg[0x02A0 / 4]) {
    case 1:
        return sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
    case 2:
    case 3:
        d = plane[0] * eye[0] + plane[1] * eye[1] + plane[2] * eye[2] + plane[3] * eye[3];
        return g_gpu_reg[0x02A0 / 4] == 3 ? fabsf(d) : d;
    case 6:
        nv2a_fetch_attr(&g_gpu.attr[5], index, a);
        return a[0];
    default:
        /* Without a specular array, the current specular alpha (gpu lab
         * v15, light.spec.noarray). */
        if (!g_gpu.attr[4].size)
            return g_gpu.imm_attr[4][3];
        nv2a_fetch_attr(&g_gpu.attr[4], index, a);
        return a[3];
    }
}

/* One fixed-function vertex, in the shape a vertex program produces. */
static int ffp_vertex(uint32_t index, Nv2aVshOutput *out)
{
    const float *m = g_gpu.composite, *off = nv2a_vsh_constant(59);
    float in[4], clip[4], c[4], none[3], w;
    uint32_t st;
    int i;

    if (skin_matrices() ? !skinned_eye(index, in, NULL)
                        : !nv2a_fetch_attr(&g_gpu.attr[0], index, in))
        return 0;
    for (i = 0; i < 4; i++)
        clip[i] = m[4 * i] * in[0] + m[4 * i + 1] * in[1]
                + m[4 * i + 2] * in[2] + m[4 * i + 3] * in[3];
    /* A vertex behind the camera (w < 0) is kept: the clipper cuts it at the
     * near plane, and rejecting it dropped every batch that reached behind
     * the eye -- X-Men Legends' street and sidewalk meshes, which extend past
     * a top-down camera. Neither is one near w = 0, which the clipper cuts
     * as well: dropping it dropped its whole batch (a beach's sand). Only a w
     * too small for RCC (0 among them) has no image; see below. */
    w = clip[3];

    /* Divided as D3D's vertex programs end (RCC of w, then a MAD with the
     * offset), not by w: a title may draw a light over a fixed-function pass
     * with a program and a depth test of EQUAL, and a quotient differs from
     * the program's product in the last bit at a part of the pixels. */
    memset(out, 0, sizeof *out);
    {
        float r = nv2a_vsh_rcc(w);

        for (i = 0; i < 3; i++)
            out->pos[i] = clip[i] * r + off[i];
    }
    out->pos[0] *= g_gpu.aa_sx;
    out->pos[1] *= g_gpu.aa_sy;
    out->pos[3] = w;
    /* Below this RCC clamps, and position times w no longer gives the clip
     * position back: no image, which drops the triangles it is in. */
    if (fabsf(w) < 1e-19f)
        out->pos[0] = out->pos[1] = out->pos[2] = NAN;
    if (g_gpu.fog_enable) {
        float eye[4];

        if (skin_matrices())
            memcpy(eye, in, sizeof eye);
        else {
            const float *mv = (const float *)&g_gpu_reg[0x0480 / 4];

            for (i = 0; i < 4; i++)
                eye[i] = mv[4 * i] * in[0] + mv[4 * i + 1] * in[1]
                       + mv[4 * i + 2] * in[2] + mv[4 * i + 3] * in[3];
        }
        out->fog[0] = ffp_fog(index, eye);
    }

    if (!lit_color(index, 0, c, out->d1)) {
        const VertexAttr *ca = nv2a_color_attr();

        /* Without a colour array, the current colour (gpu lab v21,
         * colour.ffp.*); an array that cannot be read, white. */
        if (!ca->size)
            memcpy(c, g_gpu.imm_attr[ca - g_gpu.attr], 4 * sizeof *c);
        else if (!nv2a_fetch_attr(ca, index, c))
            c[0] = c[1] = c[2] = c[3] = 1.0f;
    }
    for (i = 0; i < 4; i++)
        out->d0[i] = c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];
    /* Unlit, a back face is black. */
    if (!g_gpu_reg[0x17C4 / 4] || !lit_color(index, 1, out->b0, none)) {
        memset(out->b0, 0, sizeof out->b0);
        out->b0[3] = 1.0f;
    }
    out->b1[3] = 1.0f;

    nv2a_fetch_attr(nv2a_texcoord_attr(), index, out->tex[0]);
    for (st = 1; st < 4; st++)
        nv2a_fetch_attr(&g_gpu.attr[9 + st], index, out->tex[st]);
    texture_generation(index, out);
    for (st = 0; st < 4; st++)
        texture_matrix(st, out->tex[st]);
    return 1;
}

/* Does this batch run the title's vertex program? RECOMP_NO_VSH turns the
 * interpreter off (the batch then falls to the screen-space heuristics). */
int nv2a_batch_uses_program(void)
{
    static int no_vsh = -1;

    if (no_vsh < 0)
        no_vsh = getenv("RECOMP_NO_VSH") != NULL;
    return (g_gpu.xf_mode & 3) == 2 && !no_vsh;
}

int nv2a_transform_vertex(uint32_t index, Nv2aVshOutput *out)
{
    float in[NV2A_VSH_INPUTS][4];
    uint32_t a;

    if (!nv2a_batch_uses_program())
        return ffp_vertex(index, out);
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        /* An attribute with no array (size 0) reads its current value, the
         * one the SET_VERTEX_DATA* methods left -- as the hardware does --
         * not a fixed 0,0,0,1. SSX 3's sprite program passes its 4x4
         * transforms in v8..v15 this way, set per batch with
         * SET_VERTEX_DATA4F; reading 0,0,0,1 there sent every vertex of
         * its front end to the viewport offset. One nobody set reads
         * 0,0,0,0, as on the console. */
        if (!g_gpu.attr[a].size && a < NV_VERTEX_ATTRS)
            memcpy(in[a], g_gpu.imm_attr[a], sizeof in[a]);
        else
            nv2a_fetch_attr(&g_gpu.attr[a], index, in[a]);   /* absent: 0,0,0,1 */
    }
    if (!nv2a_vsh_run((const float (*)[4])in, out))
        return 0;
    /* oPos.w == 0 comes from a program that never divided by w: x, y and z
     * are already surface units. The hardware draws such a vertex (xemu
     * clamps w away from zero, in front of the eye), but raster_xf_clipped
     * would count it behind the eye. w = 1 draws it at the same place and
     * keeps 1/w finite. -0 stays behind the eye and is clipped, as on xemu.
     * +inf is the reciprocal of a pre-transformed vertex's 0 RHW (2D quads,
     * movies) and is drawn at w = 1 too; xemu clamps it to 2^64, the same
     * result when a triangle's corners share one w. */
    if ((out->pos[3] == 0.0f || isinf(out->pos[3])) && !signbit(out->pos[3]))
        out->pos[3] = 1.0f;
    /* The program's viewport is in logical pixels; the surface may be larger
     * (anti-aliasing). */
    out->pos[0] *= g_gpu.aa_sx;
    out->pos[1] *= g_gpu.aa_sy;
    return 1;
}

Nv2aTransform nv2a_batch_transform_kind(void)
{
    if (nv2a_batch_uses_program())
        return NV2A_TRANSFORM_PROGRAM;
    return nv2a_batch_is_ffp() ? NV2A_TRANSFORM_FIXED : NV2A_TRANSFORM_NONE;
}

/* A mesh names most of its vertices several times in its index list, and a
 * vertex comes out the same each time: transformed once, it is copied for
 * the rest. Over a span of at most SEEN_SPAN index values.
 *
 * ponytail: likely wrong for a program that writes constants, whose repeated
 * vertex would see what the ones between left; waiting for a title that has
 * one on this path. */
#define SEEN_SPAN 65536u

static int transform_once_each(uint32_t first, uint32_t count, Nv2aVshOutput *out)
{
    static uint32_t stamp[SEEN_SPAN], at[SEEN_SPAN], now;
    uint32_t i, lo = UINT32_MAX, hi = 0;

    for (i = 0; i < count; i++) {
        uint32_t v = g_gpu.idx[first + i];

        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
    }
    if (count && hi - lo >= SEEN_SPAN)
        return -1;
    if (++now == 0) {                   /* stamps from 2^32 calls ago */
        memset(stamp, 0, sizeof stamp);
        now = 1;
    }
    for (i = 0; i < count; i++) {
        uint32_t k = g_gpu.idx[first + i] - lo;

        if (stamp[k] == now) {
            out[i] = out[at[k]];
            continue;
        }
        if (!nv2a_transform_vertex(g_gpu.idx[first + i], &out[i]))
            return 0;
        stamp[k] = now;
        at[k] = i;
    }
    return 1;
}

int nv2a_batch_transform(uint32_t first, uint32_t count, Nv2aVshOutput *out)
{
    Nv2aTransform how = nv2a_batch_transform_kind();
    uint32_t i, k, st;

    if (!g_batch_handing_over || first > g_gpu.idx_count
        || count > g_gpu.idx_count - first)
        return 0;
    if (how != NV2A_TRANSFORM_NONE) {
        int done = transform_once_each(first, count, out);

        if (done >= 0)
            return done;
    }
    for (i = 0; i < count; i++) {
        uint32_t index = g_gpu.idx[first + i];
        Nv2aVshOutput *o = &out[i];
        float c[4];

        if (how != NV2A_TRANSFORM_NONE) {
            if (!nv2a_transform_vertex(index, o))
                return 0;
            continue;
        }
        memset(o, 0, sizeof *o);
        if (!nv2a_fetch_attr(&g_gpu.attr[0], index, o->pos))
            return 0;
        o->pos[0] *= nv2a_aa_scale_x();
        o->pos[1] *= nv2a_aa_scale_y();
        o->pos[3] = 1.0f;
        if (!nv2a_fetch_attr(nv2a_color_attr(), index, c))
            c[0] = c[1] = c[2] = c[3] = 1.0f;
        for (k = 0; k < 4; k++)
            o->d0[k] = c[k];
        nv2a_fetch_attr(nv2a_texcoord_attr(), index, o->tex[0]);
        for (st = 1; st < 4; st++)
            nv2a_fetch_attr(&g_gpu.attr[9 + st], index, o->tex[st]);
    }
    return 1;
}

int nv2a_batch_positions(uint32_t first, uint32_t count, float (*out)[4])
{
    uint32_t i;

    if (!g_batch_handing_over || first > g_gpu.idx_count
        || count > g_gpu.idx_count - first
        || skin_matrices())             /* the composite is not all of it */
        return 0;
    for (i = 0; i < count; i++)
        if (!nv2a_fetch_attr(&g_gpu.attr[0], g_gpu.idx[first + i], out[i]))
            return 0;
    return 1;
}
