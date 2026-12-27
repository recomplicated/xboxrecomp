/*
 * The software back end: draws what the title asks for on the CPU, into guest
 * memory (RECOMP_NV2A_VK=0, nv2a-replay --mode draw, and tests).
 * RECOMP_RASTER_TEST draws one known triangle after every clear, which
 * separates "the pixel path is broken" from "the title has not given us any
 * vertices".
 *
 * It reads the executor's own state (nv2a_exec_private.h): the batch it is
 * handed is the one that state describes.
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>              /* the raster worker pool */
#include <unistd.h>               /* sysconf(_SC_NPROCESSORS_ONLN) */
#endif
#if defined(_MSC_VER)             /* MinGW ignores __declspec(thread) */
#define NV_TLS __declspec(thread)
#else
#define NV_TLS __thread
#endif
#include "nv2a_exec_private.h"
#include "../platform/host_log.h"

/* Defined below, next to the sampler it goes through. */
static void dump_texture_bmp(uint32_t seq);

/* Repeat dumps are numbered from well past the first-use sequence, so a
 * listing sorts them after the textures they came from and no first-use file
 * is ever overwritten by one. */
#define TEX_DUMP_SEQ_BASE 1000u
#define TEX_DUMP_SEQ_MAX  40u

static void note_texture_use(void)
{
    int i;

    if (!g_gpu.texs[0].valid)
        return;
    for (i = 0; i < g_tex_use_count; i++) {
        if (g_tex_use[i].offset == g_gpu.texs[0].offset
         && g_tex_use[i].color  == g_gpu.texs[0].color) {
            g_tex_use[i].batches++;
            /* Dump a surface that is redrawn, every Nth time it is bound.
             *
             * First use alone cannot tell a decode error that is wrong in
             * every frame from one that accumulates across them. A block
             * transform that is wrong is wrong on its own, in the keyframe
             * as much as anywhere; motion compensation that is wrong starts
             * from a clean keyframe and smears further with each predicted
             * frame after it. In a single frame the two look identical, and
             * in a sequence they look nothing alike -- so the sequence is
             * what has to be captured.
             *
             * It belongs on this side of the return: a video surface keeps
             * one address for the whole film, so after the first frame it is
             * only ever found here, and the first-use dump below never fires
             * for it again. RECOMP_TEX_DUMP_EVERY=<n> sets the interval, and
             * RECOMP_TEX_DUMP still names the files. */
            {
                static int every = -1;
                static unsigned binds, seq;
                if (every < 0) {
                    const char *e = getenv("RECOMP_TEX_DUMP_EVERY");
                    every = e ? atoi(e) : 0;
                }
                if (every > 0 && ++binds % (unsigned)every == 0
                    && seq < TEX_DUMP_SEQ_MAX)
                    dump_texture_bmp(TEX_DUMP_SEQ_BASE + seq++);
            }
            return;
        }
    }
    if (g_tex_use_count < PB_EXEC_MAX_TEXTURES) {
        g_tex_use[g_tex_use_count].offset  = g_gpu.texs[0].offset;
        g_tex_use[g_tex_use_count].color   = g_gpu.texs[0].color;
        g_tex_use[g_tex_use_count].width   = g_gpu.texs[0].width;
        g_tex_use[g_tex_use_count].height  = g_gpu.texs[0].height;
        g_tex_use[g_tex_use_count].batches = 1;
        g_tex_use_count++;
        dump_texture_bmp((uint32_t)g_tex_use_count - 1);
    }
}

/* A 16-bit colour surface's pixels by its SET_SURFACE_FORMAT colour field:
 * 1 X1R5G5B5 with the top bit 0, 2 the same with it 1, otherwise R5G6B5.
 * Every 16-bit pixel used to be 5:6:5, so Fable's X1R5G5B5 front buffer came
 * out in the wrong colours from the CPU rasteriser. */
static uint16_t pack16(uint32_t argb, uint32_t format)
{
    if (format == 1 || format == 2)
        return (uint16_t)((format == 2 ? 0x8000u : 0u) | ((argb >> 9) & 0x7C00)
                          | ((argb >> 6) & 0x03E0) | ((argb >> 3) & 0x001F));
    return (uint16_t)(((argb >> 8) & 0xF800) | ((argb >> 5) & 0x07E0)
                      | ((argb >> 3) & 0x001F));
}

/* ── Rasteriser ──────────────────────────────────────────────────────────
 *
 * Fills triangles straight into the guest framebuffer, the same memory
 * soft_clear() writes and the framebuffer window already shows. That is the
 * whole reason it is done on the CPU rather than through D3D: nothing new has
 * to be plumbed for the result to be visible.
 *
 * ponytail: flat-shaded, no depth buffer, no texturing, no perspective
 * correction, and only batches whose attribute 0 is already in screen space.
 * A title running a vertex program hands over object-space positions that mean
 * nothing without executing the program, so those batches are counted and
 * skipped rather than drawn somewhere wrong. Upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c once vertex programs are
 * translated; this exists to get the first geometry on screen for every title,
 * which in practice is UI, HUD and 2D overlays -- all pre-transformed.
 */

/* One texel, in the title's own format.
 *
 * The codes are the NV097 colour field, which is the Xbox D3DFMT_ enum --
 * src/d3d/d3d8_xbox.h is the table, and it is the table to check against
 * rather than recollection: 0x1E is LIN_X8R8G8B8 and not, as this first read
 * it, a byte-reversed BGRA. Getting that one wrong turned an opaque black
 * render target into a screen of pure blue, which is the kind of wrong that
 * looks like content.
 *
 * Only the linear (LIN_) formats are read. A swizzled texture stores its
 * texels in Morton order rather than in rows, so reading one as if it had a
 * pitch does not give a slightly wrong colour, it gives a different image --
 * and inventing that image is exactly what this is not for. An unsupported
 * format samples nothing and the caller keeps the vertex colour, which is
 * visibly wrong rather than quietly wrong.
 *
 * Nearest texel, whatever SET_TEXTURE_FILTER asked for, unless the title opts
 * in to RECOMP_TEX_BILINEAR or RECOMP_TEX_ANISO (tex_filter_config below).
 */
/* Off the edge of the texture, the way the title asked for.
 *
 * Refusing to sample instead is not neutral: it hands the caller back the
 * vertex colour, so a pass whose coordinates reach the last texel by half a
 * texel gets a bright line down the edge of the screen. The dashboard's
 * resolve does exactly that -- its last column and last row, 1119 pixels of
 * white on a black frame, from a rounding step at the boundary.
 */
static uint32_t wrap_coord(uint32_t c, uint32_t size, uint32_t mode)
{
    /* Coordinates are signed: a bilinear tap one texel left of or above
     * texel 0 is -1, which must wrap to the far edge or clamp to 0 -- as an
     * unsigned value it clamped to the far edge instead. */
    int32_t sc = (int32_t)c, n = (int32_t)size;
    if (!size)
        return 0;
    if (mode == 1)                         /* wrap */
        return (uint32_t)(((sc % n) + n) % n);
    if (mode == 2) {                       /* mirror */
        int32_t m = ((sc % (2 * n)) + 2 * n) % (2 * n);
        return (uint32_t)(m < n ? m : 2 * n - 1 - m);
    }
    return sc < 0 ? 0u : (sc >= n ? size - 1 : c);   /* clamp, and the rest */
}

static uint32_t expand(uint32_t v, uint32_t bits)
{
    return d3d8_expand_channel(v, bits);
}

/* The linear format that decodes the same texels as a swizzled one.
 *
 * Swizzling changes where a texel lives, not what it says: A8R8G8B8 (0x06) and
 * LIN_A8R8G8B8 (0x12) are the same four bytes in the same order. So the whole
 * difference is the address calculation, and one of those lets every format
 * below serve both. Pairs read off the table in d3d8_xbox.h rather than
 * recalled -- the comment above this one is about getting exactly that wrong. */
static uint32_t linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;                /* L8        -> LIN_L8        */
    case 0x01: return 0x1B;                /* AY8       -> LIN_AY8       */
    case 0x02: return 0x10;                /* A1R5G5B5  -> LIN_A1R5G5B5  */
    case 0x03: return 0x1C;                /* X1R5G5B5  -> LIN_X1R5G5B5  */
    case 0x04: return 0x1D;                /* A4R4G4B4  -> LIN_A4R4G4B4  */
    case 0x05: return 0x11;                /* R5G6B5    -> LIN_R5G6B5    */
    case 0x06: return 0x12;                /* A8R8G8B8  -> LIN_A8R8G8B8  */
    case 0x07: return 0x1E;                /* X8R8G8B8  -> LIN_X8R8G8B8  */
    case 0x19: return 0x1F;                /* A8        -> LIN_A8        */
    default:   return fmt;                 /* already linear, or unhandled */
    }
}

static int zbuf_word(uint32_t addr, uint32_t x, uint32_t y, uint32_t *word);

/* Sample texel (u, v) of stage texture `t`; `face` offsets a cube map. */
static int sample_tex(const Texture *t, uint32_t face_offset,
                      uint32_t u, uint32_t v, uint32_t *argb)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;
    uint32_t fmt, base = t->offset + face_offset;

    if (!t->valid)
        return 0;
    /* BORDER (4) with FORMAT's border source set to "colour": texels outside
     * the image read SET_TEXTURE_BORDER_COLOR. Projected shadow maps rely on
     * it -- clamped instead, everything outside the projection takes the
     * edge texel and the shadow's frustum is drawn as a dark wedge.
     * (Coordinates are signed in unsigned: a negative one is >= the size.) */
    if (t->border_color
        && ((t->addr_u == 4 && u >= t->width) || (t->addr_v == 4 && v >= t->height))) {
        *argb = t->border;
        return 1;
    }
    u = wrap_coord(u, t->width,  t->addr_u);
    v = wrap_coord(v, t->height, t->addr_v);

    fmt = t->color;
    /* A D24S8 depth buffer read as a linear 32-bit colour texture, as a title
     * copies its shadow map: its depths are on the host, not in guest memory. */
    if ((fmt == 0x12 || fmt == 0x1E) && !face_offset && zbuf_word(base, u, v, argb)) {
        if (fmt == 0x1E)                            /* LIN_X8R8G8B8 */
            *argb |= 0xFF000000u;
        return 1;
    }
    if (d3d8_format_dxt_block_bytes(fmt)) {
        /* Decoded blocks, direct-mapped by address. Every texel of a DXT
         * texture decodes its whole 4x4 block, and bilinear reads four
         * neighbours that nearly always share one -- this was a tenth of
         * the executor's time. Keyed on the block's bytes as well as its
         * address, so a texture rewritten in place (a render target reused,
         * a streamed mip) never returns stale texels.
         * ponytail: single-threaded executor, so a plain static table. */
        static NV_TLS struct { uintptr_t key; uint32_t fmt; uint64_t raw[2];
                        uint32_t px[16]; } cache[4096];
        uint32_t bb = d3d8_format_dxt_block_bytes(fmt);
        uint32_t bx = u >> 2, by = v >> 2, bw = (t->width + 3) >> 2;
        const uint8_t *blk = mem + base + ((size_t)by * bw + bx) * bb;
        uintptr_t key = (uintptr_t)blk;
        size_t slot = ((key / bb) ^ (key >> 16)) & 4095;
        uint64_t raw[2] = {0, 0};
        memcpy(raw, blk, bb);
        if (cache[slot].key != key || cache[slot].fmt != fmt
            || cache[slot].raw[0] != raw[0] || cache[slot].raw[1] != raw[1]) {
            uint32_t i;
            for (i = 0; i < 16; i++)
                d3d8_dxt_decode_texel(mem + base, fmt, bx * 4 + (i & 3),
                                      by * 4 + (i >> 2), t->width,
                                      &cache[slot].px[i]);
            cache[slot].key = key;
            cache[slot].fmt = fmt;
            cache[slot].raw[0] = raw[0];
            cache[slot].raw[1] = raw[1];
        }
        *argb = cache[slot].px[(v & 3) * 4 + (u & 3)];
        return 1;
    }
    if (d3d8_format_is_swizzled(fmt)) {
        /* Morton order: a texel's index is interleaved from x and y instead of
         * v*pitch + u, so index from the base of the image. The switch below
         * casts to each format's own width, which makes that index a texel
         * index for every one of them. */
        fmt = linear_twin(fmt);
        p = mem + base;
        u = swizzle_offset(u, v, t->width, t->height);
    } else {
        p = mem + base + (size_t)v * t->pitch;
    }

    switch (fmt) {

    /* 32-bit, alpha-red-green-blue in the dword. */
    case 0x12:                                      /* LIN_A8R8G8B8 */
        *argb = ((const uint32_t *)p)[u];
        return 1;
    case 0x1E:                                      /* LIN_X8R8G8B8 */
        *argb = ((const uint32_t *)p)[u] | 0xFF000000u;
        return 1;

    /* 8-bit palette index, swizzled. Burnout 3 draws its logo and frontend
     * header art this way; without a case every such quad came out as the
     * unsupported-format fill, a white box where the logo should be. */
    case 0x0B:                                      /* SZ_I8_A8R8G8B8 */
        if (!t->palette)
            return 0;
        *argb = ((const uint32_t *)(mem + t->palette))[p[u]];
        return 1;

    /* 32-bit, other channel orders. The name gives the byte order from the
     * top of the dword down, so each is a permutation of the same four. */
    case 0x3F: {                                    /* LIN_A8B8G8R8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        return 1;
    }
    case 0x40: {                                    /* LIN_B8G8R8A8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24)                 /* A, from the bottom */
              | (((t >>  8) & 0xFFu) << 16)         /* R */
              | (((t >> 16) & 0xFFu) <<  8)         /* G */
              |  ((t >> 24) & 0xFFu);               /* B, from the top */
        return 1;
    }
    case 0x41: {                                    /* LIN_R8G8B8A8 */
        uint32_t t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (t >> 8);
        return 1;
    }

    /* 16-bit. */
    case 0x10: {                                    /* LIN_A1R5G5B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = ((t & 0x8000u) ? 0xFF000000u : 0u)
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1C: {                                    /* LIN_X1R5G5B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x11: {                                    /* LIN_R5G6B5 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (expand((t >> 11) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x3F, 6) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1D: {                                    /* LIN_A4R4G4B4 */
        uint32_t t = ((const uint16_t *)p)[u];
        *argb = (expand((t >> 12) & 0x0F, 4) << 24)
              | (expand((t >>  8) & 0x0F, 4) << 16)
              | (expand((t >>  4) & 0x0F, 4) <<  8)
              |  expand( t        & 0x0F, 4);
        return 1;
    }

    /* 8-bit. */
    case 0x13: {                                    /* LIN_L8 */
        uint32_t t = p[u];
        *argb = 0xFF000000u | (t << 16) | (t << 8) | t;
        return 1;
    }
    case 0x1F:                                      /* LIN_A8 */
        *argb = ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
        return 1;
    case 0x1B:                                      /* LIN_AY8: one byte, all four */
        *argb = (uint32_t)p[u] * 0x01010101u;
        return 1;

    /* 4:2:2 packed YUV, two texels per four bytes.
     *
     * This is how a title hands over a decoded video frame, and without it
     * the frame falls through to `default` -- which returns 0, so the caller
     * paints the quad's vertex colour and the movie is a flat rectangle.
     *
     * The chroma pair is shared between an even texel and the one after it,
     * so the group is found by masking the bottom bit of the index. BT.601,
     * the same coefficients the D3D8 upload path converts with, so the two
     * paths agree rather than each having its own idea of the colour. */
    case 0x24:                                      /* LC_CR8YB8CB8YA8, YUY2 */
    case 0x25: {                                    /* LC_YB8CR8YA8CB8, UYVY */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(u & ~1u) * 2;
        int c  = (int)g[(u & 1u) ? 2 + yoff : yoff] - 16;
        int cu = (int)g[1 - yoff] - 128;
        int cv = (int)g[3 - yoff] - 128;
        int r = (298 * c + 409 * cv + 128) >> 8;
        int gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8;
        int b = (298 * c + 516 * cu + 128) >> 8;
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        if (gg < 0) gg = 0;
        if (gg > 255) gg = 255;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        *argb = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8)
              | (uint32_t)b;
        return 1;
    }

    default:
        return 0;
    }
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb)
{
    return sample_tex(&g_gpu.texs[0], 0, u, v, argb);
}

/* Write a bound texture out as a BMP, through the sampler rather than around it.
 *
 * "Which texture is this" is not answerable from an address and a format, and
 * it is the question behind most of the ones that matter -- is that a font
 * page or an icon atlas, did the swizzle decode, is the alpha inverted. Going
 * through sample_texture means the file shows exactly what the rasteriser
 * sees, so a decode bug appears here rather than only as a wrong-looking
 * triangle.
 *
 * ponytail: RGB only, alpha dropped. A glyph page is alpha and would come out
 * black, so alpha is composited onto mid-grey to stay legible; that is a
 * viewing choice, not a decode. One file per distinct texture, first use only.
 */
static void dump_texture_bmp(uint32_t seq)
{
    const char *prefix = getenv("RECOMP_TEX_DUMP");
    uint32_t w = g_gpu.texs[0].width, h = g_gpu.texs[0].height, x, y;
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    char path[512];
    FILE *f;

    if (!prefix || !w || !h || w > 4096 || h > 4096)
        return;
    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%02u_%08X_fmt%02X.bmp",
             prefix, seq, g_gpu.texs[0].offset, g_gpu.texs[0].color);
    f = fopen(path, "wb");
    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t argb = 0, a;
            uint8_t px[3];
            if (!sample_texture(x, h - 1 - y, &argb))
                argb = 0;
            a = (argb >> 24) & 0xFFu;
            /* over mid-grey, so an alpha-only page is visible either way */
            px[0] = (uint8_t)(((argb & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[1] = (uint8_t)((((argb >> 8) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[2] = (uint8_t)((((argb >> 16) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            fwrite(px, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    xbox_HostLog("  [TEXDUMP] %s (%ux%u fmt 0x%02X)\n",
                 path, w, h, g_gpu.texs[0].color);
}

/* The surface, resolved once per batch.
 *
 * nv2a_dma_resolve consults the contiguous arena's high-water mark and
 * nv2a_surface_hits_image walks the image range; both were being done per pixel
 * -- nv2a_dma_resolve twice -- which cost more than the rasterisation they
 * guarded. Neither answer can change inside a batch, because the colour
 * offset arrives as a method and a method cannot arrive mid-triangle.
 *
 * This is not a micro-optimisation for its own sake: the loader's video
 * paces on frames actually presented, so the rasteriser's throughput is the
 * playback rate. */
static uint8_t *s_surface;          /* host address of surface row 0 */

/* Element index of pixel (x, y) in the current colour surface, relative to
 * the `row` it sets: the row itself, or the surface base for a swizzled one. */
static inline size_t surface_index(int x, int y, uint8_t **row)
{
    if (g_swz_on) {
        *row = s_surface;
        return swizzle_deposit((uint32_t)x, g_swz_mx)
             | swizzle_deposit((uint32_t)y, g_swz_my);
    }
    *row = s_surface + (size_t)y * g_gpu.pitch;
    return (size_t)x;
}

static int surface_begin_batch(const uint8_t *mem)
{
    uint32_t base = nv2a_dma_resolve(g_gpu.color_offset);

    nv2a_surface_swizzle_update();

    if (nv2a_surface_hits_image(base, (g_gpu.clip_y + g_gpu.clip_h) * g_gpu.pitch))
        return 0;
    s_surface = (uint8_t *)mem + base;
    return 1;
}

static uint32_t pack_color(const float c[4]);

/* One GL blend factor, per channel (r g b a). */
static void blend_factor(uint32_t f, const float s[4], const float d[4],
                         float out[4])
{
    int k;
    for (k = 0; k < 4; k++) {
        float c = (float)((g_gpu.blend_color >> (k == 3 ? 24 : 16 - 8 * k))
                          & 0xFF) / 255.0f;
        switch (f) {
        case 0x0000: out[k] = 0.0f;            break;   /* ZERO                */
        case 0x0001: out[k] = 1.0f;            break;   /* ONE                 */
        case 0x0300: out[k] = s[k];            break;   /* SRC_COLOR           */
        case 0x0301: out[k] = 1.0f - s[k];     break;
        case 0x0302: out[k] = s[3];            break;   /* SRC_ALPHA           */
        case 0x0303: out[k] = 1.0f - s[3];     break;
        case 0x0304: out[k] = d[3];            break;   /* DST_ALPHA           */
        case 0x0305: out[k] = 1.0f - d[3];     break;
        case 0x0306: out[k] = d[k];            break;   /* DST_COLOR           */
        case 0x0307: out[k] = 1.0f - d[k];     break;
        case 0x0308: out[k] = k == 3 ? 1.0f : fminf(s[3], 1.0f - d[3]); break;
        case 0x8001: out[k] = c;               break;   /* CONSTANT_COLOR      */
        case 0x8002: out[k] = 1.0f - c;        break;
        case 0x8003: out[k] = (float)(g_gpu.blend_color >> 24) / 255.0f; break;
        case 0x8004: out[k] = 1.0f - (float)(g_gpu.blend_color >> 24) / 255.0f; break;
        default:     out[k] = f ? 1.0f : 0.0f; break;
        }
    }
}

static void put_pixel(uint8_t *mem, uint32_t bpp, int x, int y, uint32_t argb)
{
    uint8_t *row;
    size_t xi;

    (void)mem;
    if (x < (int)g_gpu.clip_x || x >= (int)(g_gpu.clip_x + g_gpu.clip_w))
        return;
    if (y < (int)g_gpu.clip_y || y >= (int)(g_gpu.clip_y + g_gpu.clip_h))
        return;
    /* A swizzled target is 1<<log on a side, whatever the clip says: past
     * it the swizzle index wraps onto other texels (xemu bounds it too). */
    if (g_swz_on && ((uint32_t)x >> ((g_gpu.format >> 16) & 0xF)
                     || (uint32_t)y >> ((g_gpu.format >> 24) & 0xF)))
        return;
    g_gpu.pixels++;
    if ((argb & 0x00FFFFFFu) > (g_gpu.pixel_max & 0x00FFFFFFu))
        g_gpu.pixel_max = argb;
    xi = surface_index(x, y, &row);

    /* Blending, with the GL factor set and equations the NV2A takes.
     *
     * Only SRC_ALPHA / ONE_MINUS_SRC_ALPHA used to be honoured and every other
     * pair was written opaque. Menus never noticed; a race does: Burnout 3
     * finishes its 3D frame with screen-space passes that modulate or add
     * over the scene, and written opaque they paint the whole view over. */
    if (g_gpu.blend_enable
        && !(g_gpu.blend_sfactor == 1 && g_gpu.blend_dfactor == 0)) {
        uint32_t dst = 0xFF000000u;
        float sc[4], dc[4], sf[4], df[4], out[4];
        int k;
        if (bpp == 4) {
            dst = ((const uint32_t *)row)[xi];
        } else if (bpp == 2) {
            dst = 0xFF000000u | unpack16(((const uint16_t *)row)[xi], g_gpu.format & 0xF);
        }
        for (k = 0; k < 4; k++) {           /* r g b a, 0..1 */
            int sh = k == 3 ? 24 : 16 - 8 * k;
            sc[k] = (float)((argb >> sh) & 0xFF) / 255.0f;
            dc[k] = (float)((dst  >> sh) & 0xFF) / 255.0f;
        }
        blend_factor(g_gpu.blend_sfactor, sc, dc, sf);
        blend_factor(g_gpu.blend_dfactor, sc, dc, df);
        for (k = 0; k < 4; k++) {
            float a = sc[k] * sf[k], b = dc[k] * df[k];
            switch (g_gpu.blend_equation) {
            case 0x800A: out[k] = a - b; break;               /* SUBTRACT     */
            case 0x800B: out[k] = b - a; break;               /* REV_SUBTRACT */
            case 0x8007: out[k] = fminf(sc[k], dc[k]); break; /* MIN          */
            case 0x8008: out[k] = fmaxf(sc[k], dc[k]); break; /* MAX          */
            default:     out[k] = a + b; break;               /* ADD          */
            }
        }
        argb = pack_color(out);
    }

    if (g_gpu.color_mask != 0x01010101u) {
        uint32_t keep = 0, old;
        if (!(g_gpu.color_mask & 0x01000000u)) keep |= 0xFF000000u;
        if (!(g_gpu.color_mask & 0x00010000u)) keep |= 0x00FF0000u;
        if (!(g_gpu.color_mask & 0x00000100u)) keep |= 0x0000FF00u;
        if (!(g_gpu.color_mask & 0x00000001u)) keep |= 0x000000FFu;
        if (keep == 0xFFFFFFFFu)
            return;
        if (bpp == 4) {
            old = ((const uint32_t *)row)[xi];
        } else {
            old = unpack16(((const uint16_t *)row)[xi], g_gpu.format & 0xF);
        }
        argb = (argb & ~keep) | (old & keep);
    }
    if (bpp == 4) {
        ((uint32_t *)row)[xi] = argb;
    } else if (bpp == 2) {
        ((uint16_t *)row)[xi] = pack16(argb, g_gpu.format & 0xF);
    }
}

/* Texture filtering for the CPU rasteriser. Both switches are per-title
 * opt-ins: off, the default, keeps the nearest texel for every title.
 *
 *   RECOMP_TEX_BILINEAR=1    four taps, blended
 *   RECOMP_TEX_ANISO=8|16    up to that many bilinear taps along the longer
 *                            texel gradient of the triangle; implies bilinear.
 *                            Any other value leaves it off.
 *
 * ponytail: no mip levels, so a minified texture is not blurred by level, only
 * averaged along its stretched axis. Add the level choice when a title needs it. */
static void tex_filter_config(int *bilinear, int *aniso)
{
    static int b = -1, n = -1;

    if (b < 0) {
        const char *e = getenv("RECOMP_TEX_BILINEAR");
        b = e && strcmp(e, "0") != 0;
    }
    if (n < 0) {
        const char *e = getenv("RECOMP_TEX_ANISO");
        int v = e ? atoi(e) : 0;
        n = v >= 16 ? 16 : v >= 8 ? 8 : 0;
    }
    *aniso = n;
    *bilinear = b || n;
}

/* Adds the bilinear blend around (su, sv), texel units, to acc[] (one sum per
 * ARGB channel, 65536 per tap). 0: a tap sampled nothing, so the caller keeps
 * the vertex colour. A tap off the edge goes through sample_tex, which wraps,
 * mirrors, clamps or reads the border colour as the title asked. */
static int bilinear_accum(float su, float sv, uint32_t acc[4])
{
    const Texture *t = &g_gpu.texs[0];
    float fx = su - 0.5f, fy = sv - 0.5f;
    int32_t x0 = (int32_t)floorf(fx), y0 = (int32_t)floorf(fy);
    uint32_t wx = (uint32_t)((fx - (float)x0) * 256.0f);
    uint32_t wy = (uint32_t)((fy - (float)y0) * 256.0f);
    uint32_t c[4], w[4], i, ch;

    if (wx > 255) wx = 255;
    if (wy > 255) wy = 255;
    if (!sample_tex(t, 0, (uint32_t)x0,       (uint32_t)y0,       &c[0])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)y0,       &c[1])
     || !sample_tex(t, 0, (uint32_t)x0,       (uint32_t)(y0 + 1), &c[2])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)(y0 + 1), &c[3]))
        return 0;
    w[0] = (256 - wx) * (256 - wy);
    w[1] = wx * (256 - wy);
    w[2] = (256 - wx) * wy;
    w[3] = wx * wy;
    for (ch = 0; ch < 4; ch++)
        for (i = 0; i < 4; i++)
            acc[ch] += ((c[i] >> (8 * ch)) & 0xFFu) * w[i];
    return 1;
}

/* The average of `taps` bilinear blends gathered in acc[]. */
static uint32_t filter_result(const uint32_t acc[4], uint32_t taps)
{
    uint32_t total = taps << 16, out = 0, ch;

    for (ch = 0; ch < 4; ch++)
        out |= ((acc[ch] + total / 2) / total) << (8 * ch);
    return out;
}

/* Taps for one pixel, from its texel gradients gx = (du, dv) per screen x and
 * gy per screen y. The longer one is the major axis and the shorter one sets
 * how stretched the footprint is. The taps spread over the major gradient,
 * centred on the pixel: start + i * step for i < the returned count. */
static uint32_t aniso_footprint(const float gx[2], const float gy[2],
                                uint32_t max_taps, float start[2], float step[2])
{
    float lx = sqrtf(gx[0] * gx[0] + gx[1] * gx[1]);
    float ly = sqrtf(gy[0] * gy[0] + gy[1] * gy[1]);
    const float *major = lx >= ly ? gx : gy;
    float longer = lx >= ly ? lx : ly, shorter = lx >= ly ? ly : lx;
    uint32_t n = 1;

    if (longer > 1e-6f) {
        float ratio = shorter > 1e-6f ? longer / shorter : (float)max_taps;
        n = ratio >= (float)max_taps ? max_taps : (uint32_t)ceilf(ratio);
        if (n < 1) n = 1;
    }
    step[0] = major[0] / (float)n;
    step[1] = major[1] / (float)n;
    start[0] = -0.5f * major[0] + 0.5f * step[0];
    start[1] = -0.5f * major[1] + 0.5f * step[1];
    return n;
}

/* The same for a triangle whose screen-to-texel mapping is affine: the
 * footprint is then the same everywhere in it, so it is worked out once.
 * `area` is the triangle's signed edge-function area. */
static uint32_t aniso_taps(const float a[2], const float b[2], const float c[2],
                           const float uv[3][2], float area, uint32_t max_taps,
                           float start[2], float step[2])
{
    float e1x = b[0] - a[0], e1y = b[1] - a[1];
    float e2x = c[0] - a[0], e2y = c[1] - a[1];
    float du1 = uv[1][0] - uv[0][0], du2 = uv[2][0] - uv[0][0];
    float dv1 = uv[1][1] - uv[0][1], dv2 = uv[2][1] - uv[0][1];
    float gx[2] = { (du1 * e2y - du2 * e1y) / area, (dv1 * e2y - dv2 * e1y) / area };
    float gy[2] = { (du2 * e1x - du1 * e2x) / area, (dv2 * e1x - dv1 * e2x) / area };

    return aniso_footprint(gx, gy, max_taps, start, step);
}

/* Half-space fill. Barycentric edge functions rather than scanline slopes:
 * the same test decides both windings, so a title that emits clockwise
 * triangles does not silently render nothing. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2])
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = nv2a_surface_bpp();
    float area;
    int minx, maxx, miny, maxy, x, y;
    int textured = uv && g_gpu.texs[0].valid;
    int bilinear = 0, aniso = 0;
    uint32_t taps = 1;
    float tap_start[2] = {0.0f, 0.0f}, tap_step[2] = {0.0f, 0.0f};

    if (bpp != 4 && bpp != 2)
        return;

    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f)
        return;                            /* degenerate */

    if (textured) {
        tex_filter_config(&bilinear, &aniso);
        if (aniso)
            taps = aniso_taps(a, b, c, uv, area, (uint32_t)aniso, tap_start, tap_step);
    }

    /* Where this batch writes. The same check the per-pixel path made, made
     * once: a surface address landing on the title's own image is no safer
     * one pixel at a time than 4.9 MB at once. */
    if (!surface_begin_batch(mem))
        return;

    minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));

    if (minx < (int)g_gpu.clip_x) minx = (int)g_gpu.clip_x;
    if (miny < (int)g_gpu.clip_y) miny = (int)g_gpu.clip_y;
    if (maxx > (int)(g_gpu.clip_x + g_gpu.clip_w)) maxx = (int)(g_gpu.clip_x + g_gpu.clip_w);
    if (maxy > (int)(g_gpu.clip_y + g_gpu.clip_h)) maxy = (int)(g_gpu.clip_y + g_gpu.clip_h);
    if (minx >= maxx || miny >= maxy) {
        g_gpu.tris_skipped_offscreen++;
        return;
    }

    for (y = miny; y < maxy; y++) {
        for (x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            if (!((w0 >= 0 && w1 >= 0 && w2 >= 0)
               || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
                continue;
            if (textured) {
                /* Barycentric, straight from the edge functions already
                 * computed: w1 is the area opposite a, w2 opposite b, w0
                 * opposite c, and the three sum to the whole triangle.
                 *
                 * No perspective divide. These are screen-space vertices with
                 * no w to divide by -- which is exactly the case a full-screen
                 * pass is, and the only case that reaches here. */
                uint32_t texel;
                float su = (w1 * uv[0][0] + w2 * uv[1][0] + w0 * uv[2][0]) / area;
                float sv = (w1 * uv[0][1] + w2 * uv[1][1] + w0 * uv[2][1]) / area;
                if (bilinear) {
                    /* Filtered: a negative coordinate is a tap off the edge
                     * and must reach sample_tex's addressing, not be clamped. */
                    uint32_t acc[4] = {0, 0, 0, 0}, i;
                    for (i = 0; i < taps; i++)
                        if (!bilinear_accum(su + tap_start[0] + (float)i * tap_step[0],
                                            sv + tap_start[1] + (float)i * tap_step[1], acc))
                            break;
                    if (i == taps) {
                        put_pixel(mem, bpp, x, y, filter_result(acc, taps));
                        continue;
                    }
                    put_pixel(mem, bpp, x, y, argb);
                    continue;
                }
                if (su < 0.0f) su = 0.0f;
                if (sv < 0.0f) sv = 0.0f;
                if (sample_texture((uint32_t)su, (uint32_t)sv, &texel)) {
                    put_pixel(mem, bpp, x, y, texel);
                    continue;
                }
            }
            put_pixel(mem, bpp, x, y, argb);
        }
    }
    g_gpu.tris_drawn++;
    nv2a_note_drawn();
}

static uint32_t vertex_color(uint32_t index)
{
    float c[4];

    if (!nv2a_fetch_attr(nv2a_color_attr(), index, c))
        return 0xFFFFFFFFu;
    return ((uint32_t)(c[3] * 255.0f) << 24)
         | ((uint32_t)(c[0] * 255.0f) << 16)
         | ((uint32_t)(c[1] * 255.0f) <<  8)
         |  (uint32_t)(c[2] * 255.0f);
}

/* RECOMP_STRIP_ALT_WINDING, off by default: emit every odd triangle of a
 * triangle strip with its first two vertices swapped, so all of a strip's
 * triangles wind the same way, as a strip does on hardware. Left alone the
 * executor emits (i, i+1, i+2) for every i, so a back end that culls or lights
 * two-sided from the winding drops or back-lights every second triangle. */
static int strip_alt_winding(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_STRIP_ALT_WINDING");
        on = e && strcmp(e, "0") != 0;
    }
    return on;
}

/* An untransformed batch drawn as if it were screen space smears a few pixels
 * into the corner, so the batch has to be classified before it is rasterised.
 *
 * This used to demand that every vertex land inside the surface, which is a
 * different question and the wrong one: geometry that extends past the
 * viewport is ordinary, and clipping it is raster_triangle's job (it clamps
 * its span to the clip rect). The dashboard is exactly the case that exposed
 * it -- a full-screen pass drawn as one oversized triangle, vertices at
 * (-0.5,-0.5), (2*w,-0.5), (-0.5,2*h), all correct and all rejected.
 *
 * What actually separates the two is scale. Object-space positions are model
 * units, a handful either side of the origin; screen-space ones are measured
 * in pixels of a surface hundreds of pixels wide. So: the batch has to be able
 * to touch the surface at all, and it has to be bigger than object space.
 *
 * ponytail: a genuinely tiny screen-space sprite reads as object space and is
 * skipped. It is counted as skipped rather than silently dropped, and the
 * unambiguous answer needs the vertex-program state, which is not tracked yet.
 */
#define OBJECT_SPACE_SPAN 8.0f

static int batch_is_screen_space(void)
{
    float p[4], lo_x, hi_x, lo_y, hi_y;
    uint32_t i;

    if (!g_gpu.clip_w || !g_gpu.clip_h || !g_gpu.idx_count)
        return 0;
    if (!nv2a_fetch_attr(&g_gpu.attr[0], g_gpu.idx[0], p))
        return 0;
    lo_x = hi_x = p[0];
    lo_y = hi_y = p[1];
    for (i = 1; i < g_gpu.idx_count; i++) {
        if (!nv2a_fetch_attr(&g_gpu.attr[0], g_gpu.idx[i], p))
            return 0;
        if (p[0] < lo_x) lo_x = p[0];
        if (p[0] > hi_x) hi_x = p[0];
        if (p[1] < lo_y) lo_y = p[1];
        if (p[1] > hi_y) hi_y = p[1];
    }

    /* Entirely off the surface: nothing to draw under either reading. The
     * positions are in logical pixels and the clip rect is in real ones. */
    if (hi_x * nv2a_aa_scale_x() < (float)g_gpu.clip_x
     || lo_x * nv2a_aa_scale_x() > (float)(g_gpu.clip_x + g_gpu.clip_w)
     || hi_y * nv2a_aa_scale_y() < (float)g_gpu.clip_y
     || lo_y * nv2a_aa_scale_y() > (float)(g_gpu.clip_y + g_gpu.clip_h))
        return 0;

    /* Small enough to be model units rather than pixels. */
    if (hi_x - lo_x < OBJECT_SPACE_SPAN && hi_y - lo_y < OBJECT_SPACE_SPAN)
        return 0;

    return 1;
}

/* How many post-draw captures to keep: enough to see whether the geometry
 * is stable from frame to frame, few enough not to fill a directory. */
#define FB_DUMP_AFTER_DRAW 8
static int s_drawn_dumps;

/* A fixed-function batch without texture coordinates is drawn untextured, as
 * the screen-space path does, whatever stale texture the stage still holds. */
static int s_xf_no_tex;

/* One triangle by vertex index: gather position and, if the batch has one,
 * texture coordinate 0. A vertex whose position cannot be read is not drawn;
 * a batch whose texcoords cannot be read is drawn untextured rather than not
 * at all, so a missing coordinate stream costs the colour and not the shape.
 */
static void raster_indexed(uint32_t i0, uint32_t i1, uint32_t i2, uint32_t argb)
{
    float p[3][4], uv[3][2];
    int textured, j;

    if (!nv2a_fetch_attr(&g_gpu.attr[0], i0, p[0])
     || !nv2a_fetch_attr(&g_gpu.attr[0], i1, p[1])
     || !nv2a_fetch_attr(&g_gpu.attr[0], i2, p[2]))
        return;
    for (j = 0; j < 3; j++) {                        /* logical -> real pixels */
        p[j][0] *= nv2a_aa_scale_x();
        p[j][1] *= nv2a_aa_scale_y();
    }

    textured = nv2a_fetch_texcoord(i0, uv[0])
            && nv2a_fetch_texcoord(i1, uv[1])
            && nv2a_fetch_texcoord(i2, uv[2]);

    raster_triangle(p[0], p[1], p[2], argb,
                    textured ? (const float (*)[2])uv : NULL);
}

/* ---- 3D: vertex programs and depth -------------------------------------
 *
 * A batch drawn while TRANSFORM_EXECUTION_MODE says "program" carries
 * model-space positions. Each vertex is run through the title's own vertex
 * program (nv2a_vsh_interp.c), whose oPos output on Xbox D3D is already
 * screen space -- the runtime appends the viewport transform and the divide
 * by w -- with the clip-space w left in oPos.w. So the rasteriser gets pixel
 * coordinates and a depth, and w for perspective-correct texturing.
 *
 * ponytail: no clipping. A triangle with any vertex behind the eye (w <= 0)
 * is dropped rather than clipped, which loses the slivers that cross the near
 * plane; road right under the camera is where that shows. Clip in
 * homogeneous space if it matters. */

/* Depth buffers, host-side, one per zeta surface the title uses. The real one
 * lives in guest memory in a tiled format nothing here decodes, and nothing
 * the title does reads it back, so a float buffer per zeta offset is enough. */
#define NV_ZBUF_W 1280   /* 640x480 at 2x2 anti-aliasing */
#define NV_ZBUF_H 1024
/* A clear is only noted (zpend, spend) and filled in when the CPU rasteriser
 * next reads the buffer: with another back end drawing, it never does. */
static struct {
    uint32_t offset, addr, bits;
    float *z;
    uint8_t *s;                 /* stencil, Z24S8 */
    float zval;
    uint8_t sval, zpend, spend;
} s_zbufs[4];
static int s_zbuf_next;

/* Slot i's buffers as its last clears left them. */
static void zbuf_settle(int i)
{
    size_t k;

    if (s_zbufs[i].zpend && s_zbufs[i].z) {
        for (k = 0; k < (size_t)NV_ZBUF_W * NV_ZBUF_H; k++)
            s_zbufs[i].z[k] = s_zbufs[i].zval;
        s_zbufs[i].zpend = 0;
    }
    if (s_zbufs[i].spend) {
        if (!s_zbufs[i].s)
            s_zbufs[i].s = (uint8_t *)calloc((size_t)NV_ZBUF_W * NV_ZBUF_H, 1);
        if (s_zbufs[i].s) {
            memset(s_zbufs[i].s, s_zbufs[i].sval, (size_t)NV_ZBUF_W * NV_ZBUF_H);
            s_zbufs[i].spend = 0;
        }
    }
}

/* The depth at (x, y) of the depth buffer at `addr` (resolved), and its bits,
 * if the rasteriser has one there: a title reading its depth buffer as a
 * texture reads it here, not in guest memory. */
static int zbuf_read(uint32_t addr, uint32_t x, uint32_t y, float *z, uint32_t *bits)
{
    int i;

    if (x >= NV_ZBUF_W || y >= NV_ZBUF_H)
        return 0;
    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].addr == addr) {
            zbuf_settle(i);
            *z = s_zbufs[i].z[(size_t)y * NV_ZBUF_W + x];
            *bits = s_zbufs[i].bits;
            return 1;
        }
    return 0;
}

/* Texel (x, y) of a 32-bit colour texture at `addr` when that is a D24S8
 * depth buffer: the word the hardware keeps, depth in the top 24 bits and
 * the stencil in the low byte (0 if nothing has used it). */
static int zbuf_word(uint32_t addr, uint32_t x, uint32_t y, uint32_t *word)
{
    float z;
    uint32_t bits;
    int i;

    if (!zbuf_read(addr, x, y, &z, &bits) || bits != 24)
        return 0;
    /* Rounded before it is clamped: 16777215 + 0.5 is 16777216 in a float,
     * which shifts out of the word and reads as the nearest depth. */
    z = rintf(z);
    z = z < 0.0f ? 0.0f : (z > 16777215.0f ? 16777215.0f : z);
    *word = (uint32_t)z << 8;
    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].addr == addr) {
            zbuf_settle(i);
            if (s_zbufs[i].s)
                *word |= s_zbufs[i].s[(size_t)y * NV_ZBUF_W + x];
        }
    return 1;
}

static float zclear_value(void)
{
    /* Zeta format in SURFACE_FORMAT bits 4-7: 1 is Z16, 2 is Z24S8. */
    uint32_t zf = (g_gpu.format >> 4) & 0xF;
    return zf == 1 ? (float)(g_gpu.zstencil_clear & 0xFFFF)
                   : (float)(g_gpu.zstencil_clear >> 8);
}

/* The slot of the current zeta surface, made with `create` (nothing filled
 * yet: far depths, stencil 0, both pending); -1 if there is none. */
static int zbuf_slot(int create)
{
    int i;

    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].offset == g_gpu.zeta_offset)
            return i;
    if (!create)
        return -1;
    i = s_zbuf_next++ & 3;
    if (!s_zbufs[i].z)
        s_zbufs[i].z = (float *)malloc(sizeof(float) * NV_ZBUF_W * NV_ZBUF_H);
    if (!s_zbufs[i].z)
        return -1;
    s_zbufs[i].offset = g_gpu.zeta_offset;
    s_zbufs[i].addr = nv2a_dma_resolve(g_gpu.zeta_offset);   /* once, not per texel */
    s_zbufs[i].bits = ((g_gpu.format >> 4) & 0xF) == 1 ? 16 : 24;   /* Z16, else Z24S8 */
    s_zbufs[i].zval = 3.4e38f;
    s_zbufs[i].zpend = 1;
    s_zbufs[i].sval = 0;
    s_zbufs[i].spend = s_zbufs[i].s != NULL;
    return i;
}

static float *zbuf_current(int create)
{
    int i = zbuf_slot(create);

    if (i < 0)
        return NULL;
    zbuf_settle(i);
    return s_zbufs[i].z;
}

/* The current zeta surface's stencil, made on first use; NULL for Z16. */
static uint8_t *stencil_current(void)
{
    int i = zbuf_slot(1);

    if (i < 0 || s_zbufs[i].bits != 24)
        return NULL;
    if (!s_zbufs[i].s)
        s_zbufs[i].s = (uint8_t *)calloc((size_t)NV_ZBUF_W * NV_ZBUF_H, 1);
    zbuf_settle(i);
    return s_zbufs[i].s;
}

static void zbuf_clear(void)
{
    int i = zbuf_slot(1);

    if (i >= 0) {
        s_zbufs[i].zval = zclear_value();
        s_zbufs[i].zpend = 1;
    }
}

static void stencil_clear(void)
{
    int i = zbuf_slot(1);

    if (i >= 0 && s_zbufs[i].bits == 24) {
        s_zbufs[i].sval = (uint8_t)(g_gpu.zstencil_clear & 0xFF);
        s_zbufs[i].spend = 1;
    }
}

/* SET_STENCIL_FUNC, _REF and _FUNC_MASK, GL's enums as the depth test's. */
static int stencil_pass(uint8_t stored)
{
    uint32_t m = g_gpu_reg[0x036C / 4], r = g_gpu_reg[0x0368 / 4] & m, s = stored & m;

    switch (g_gpu_reg[0x0364 / 4]) {
    case 0x200: return 0;
    case 0x201: return r <  s;
    case 0x202: return r == s;
    case 0x203: return r <= s;
    case 0x204: return r >  s;
    case 0x205: return r != s;
    case 0x206: return r >= s;
    default:    return 1;
    }
}

/* The operation in register `op` (SET_STENCIL_OP_FAIL, _ZFAIL or _ZPASS),
 * through SET_STENCIL_MASK. */
static void stencil_apply(uint8_t *s, uint32_t op)
{
    uint32_t v = *s, wm = g_gpu_reg[0x0360 / 4] & 0xFF;

    switch (g_gpu_reg[op / 4]) {
    case 0x0000: v = 0; break;                                  /* ZERO */
    case 0x1E01: v = g_gpu_reg[0x0368 / 4] & 0xFF; break;           /* REPLACE */
    case 0x1E02: v = v < 255 ? v + 1 : 255; break;              /* INCR */
    case 0x1E03: v = v ? v - 1 : 0; break;                      /* DECR */
    case 0x150A: v = ~v & 0xFF; break;                          /* INVERT */
    case 0x8507: v = (v + 1) & 0xFF; break;                     /* INCR_WRAP */
    case 0x8508: v = (v - 1) & 0xFF; break;                     /* DECR_WRAP */
    default:     return;                                        /* KEEP */
    }
    *s = (uint8_t)((*s & ~wm) | (v & wm));
}

static int depth_pass(float z, float stored)
{
    switch (g_gpu.depth_func) {                   /* GL enums, as the NV2A */
    case 0x200: return 0;
    case 0x201: return z <  stored;
    case 0x202: return z == stored;
    case 0x203: return z <= stored;
    case 0x204: return z >  stored;
    case 0x205: return z != stored;
    case 0x206: return z >= stored;
    default:    return 1;
    }
}

static uint32_t pack_color(const float c[4])
{
    int i;
    uint32_t b[4];
    for (i = 0; i < 4; i++) {
        float f = c[i] < 0.0f ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);
        b[i] = (uint32_t)(f * 255.0f + 0.5f);
    }
    return (b[3] << 24) | (b[0] << 16) | (b[1] << 8) | b[2];
}

static uint32_t modulate(uint32_t t, const float c[4])
{
    float f[4];
    f[0] = (float)((t >> 16) & 0xFF) / 255.0f * c[0];
    f[1] = (float)((t >> 8) & 0xFF) / 255.0f * c[1];
    f[2] = (float)(t & 0xFF) / 255.0f * c[2];
    f[3] = (float)(t >> 24) / 255.0f * c[3];
    return pack_color(f);
}

/* Bytes one texel of a (non-DXT) format takes, for cube-face strides. */
static uint32_t tex_texel_bytes(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1F:
        return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
    case 0x1C: case 0x1D:
        return 2;
    default:
        return 4;
    }
}

/* Bytes between cube faces: one face with all its mip levels, rounded up to
 * the NV2A's 128-byte face alignment (xemu texture.c). */
static uint32_t tex_face_stride(const Texture *t)
{
    uint32_t w = t->width, h = t->height, lv, total = 0;
    uint32_t block = d3d8_format_dxt_block_bytes(t->color);
    uint32_t levels = t->levels ? t->levels : 1;

    if (!tex_size_from_format(t->color))
        return (t->pitch * t->height + 127u) & ~127u;
    for (lv = 0; lv < levels; lv++) {
        uint32_t lw = (w >> lv) ? (w >> lv) : 1, lh = (h >> lv) ? (h >> lv) : 1;
        total += block ? ((lw + 3) / 4) * ((lh + 3) / 4) * block
                       : lw * lh * tex_texel_bytes(t->color);
    }
    return (total + 127u) & ~127u;
}

/* One texel at normalised (swizzled/DXT) or texel (linear) coordinates, as
 * floats. An unusable stage reads white, so a missing texture multiplies
 * through instead of blacking the pixel out. */
static void rc_tent(const Texture *t, uint32_t face, float u, float v,
                    float out[4])
{
    uint32_t texel;
    float fu = u - 0.5f, fv = v - 0.5f, wu, wv, c[4][4];
    int32_t iu = (int32_t)floorf(fu), iv = (int32_t)floorf(fv), k, j;

    wu = fu - (float)iu;
    wv = fv - (float)iv;
    for (k = 0; k < 4; k++) {
        if (sample_tex(t, face, (uint32_t)(iu + (k & 1)),
                       (uint32_t)(iv + (k >> 1)), &texel))
            nv2a_rc_unpack(texel, c[k]);
        else
            c[k][0] = c[k][1] = c[k][2] = c[k][3] = 1.0f;
    }
    for (j = 0; j < 4; j++)
        out[j] = (c[0][j] * (1.0f - wu) + c[1][j] * wu) * (1.0f - wv)
               + (c[2][j] * (1.0f - wu) + c[3][j] * wu) * wv;
}

/* `g`, when not NULL, is this pixel's gradient of (u, v): du/dx, dv/dx, du/dy,
 * dv/dy, in the units u and v are given in. RECOMP_TEX_ANISO uses it. */
static void rc_texel(const Texture *t, uint32_t face, float u, float v,
                     const float *g, float out[4])
{
    uint32_t texel, mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int bilinear, aniso;
    float gs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    tex_filter_config(&bilinear, &aniso);
    if (tex_size_from_format(t->color)) {
        u *= (float)t->width;
        v *= (float)t->height;
        if (g) {
            gs[0] = g[0] * (float)t->width;  gs[1] = g[1] * (float)t->height;
            gs[2] = g[2] * (float)t->width;  gs[3] = g[3] * (float)t->height;
            g = gs;
        }
    }
    /* RECOMP_TEX_ANISO (per-title opt-in): bilinear taps along the footprint,
     * whatever filter the title asked for. */
    if (aniso && g) {
        float gx[2] = { g[0], g[1] }, gy[2] = { g[2], g[3] }, start[2], step[2];
        float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f}, tap[4];
        uint32_t n = aniso_footprint(gx, gy, (uint32_t)aniso, start, step), i;
        int j;
        for (i = 0; i < n; i++) {
            rc_tent(t, face, u + start[0] + (float)i * step[0],
                    v + start[1] + (float)i * step[1], tap);
            for (j = 0; j < 4; j++)
                sum[j] += tap[j];
        }
        for (j = 0; j < 4; j++)
            out[j] = sum[j] / (float)n;
        return;
    }
    /* TENT (bilinear) when the title asks for it, magnifying or minifying:
     * a 64x32 sky gradient stretched over the screen is blocks with nearest
     * texels and a gradient with four. MAG 2 is tent; MIN 2 is tent at LOD 0
     * and 4/6 the tent mip modes. RECOMP_TEX_BILINEAR (per-title opt-in)
     * asks for it for every texture.
     * ponytail: level 0 only, no mip selection -- minified textures shimmer.
     * Add LOD from the screen-space derivative when that shows. */
    if (bilinear || mag == 2 || min == 2 || min == 4 || min == 6) {
        rc_tent(t, face, u, v, out);
        return;
    }
    if (sample_tex(t, face, (uint32_t)(int32_t)floorf(u),
                   (uint32_t)(int32_t)floorf(v), &texel))
        nv2a_rc_unpack(texel, out);
    else
        out[0] = out[1] = out[2] = out[3] = 1.0f;
}

/* Bits of depth in a texture of a depth buffer's format (D24S8, D16, swizzled
 * or linear), 0 for any other format. Float depths are not read. */
static uint32_t depth_texel_bits(uint32_t fmt)
{
    switch (fmt) {
    case 0x2A: case 0x2E: return 24;              /* D24S8, LIN_D24S8 */
    case 0x2C: case 0x30: return 16;              /* D16, LIN_D16     */
    default:              return 0;
    }
}

/* The depth at texel (u, v) of a depth texture. A title samples the depth
 * buffer it drew (shadow maps): the rasteriser keeps that one on the host,
 * not in guest memory, so it is read from there when the texture's address is
 * a depth buffer's; otherwise from the texture's own memory. */
static float depth_texel(const Texture *t, int32_t u, int32_t v, uint32_t bits)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = bits == 24 ? 4 : 2, word = 0;  /* D24S8: depth and stencil in a word */

    if (t->border_color
        && ((t->addr_u == 4 && (u < 0 || u >= (int32_t)t->width))
         || (t->addr_v == 4 && (v < 0 || v >= (int32_t)t->height))))
        word = t->border;
    else {
        uint32_t x = wrap_coord((uint32_t)u, t->width, t->addr_u);
        uint32_t y = wrap_coord((uint32_t)v, t->height, t->addr_v), zbits;
        float z;
        if (zbuf_read(t->offset, x, y, &z, &zbits))
            return z;
        if (d3d8_format_is_swizzled(t->color))
            memcpy(&word, mem + t->offset
                   + (size_t)swizzle_offset(x, y, t->width, t->height) * bpp, bpp);
        else
            memcpy(&word, mem + t->offset + (size_t)y * t->pitch + (size_t)x * bpp, bpp);
    }
    return bits == 24 ? (float)(word >> 8) : (float)(word & 0xFFFFu);
}

/* SET_SHADOW_COMPARE_FUNC: does the coordinate compare so with the depth? */
static float shadow_compared(float ref, float z)
{
    switch (g_gpu_reg[0x1E6C / 4] & 7) {
    case 0:  return 0.0f;
    case 1:  return ref >  z ? 1.0f : 0.0f;
    case 2:  return ref == z ? 1.0f : 0.0f;
    case 3:  return ref >= z ? 1.0f : 0.0f;
    case 4:  return ref <  z ? 1.0f : 0.0f;
    case 5:  return ref != z ? 1.0f : 0.0f;
    case 6:  return ref <= z ? 1.0f : 0.0f;
    default: return 1.0f;
    }
}

/* A depth texture sampled at (u, v) with r = `ref`, both divided by q: how
 * many of the texels pass the compare, all four channels alike. With a
 * linear filter, the four around the point weighted as a bilinear tap. */
static void rc_shadow(const Texture *t, float u, float v, float ref,
                      uint32_t bits, float out[4])
{
    float most = bits == 24 ? 16777215.0f : 65535.0f, r;
    int j;

    if (tex_size_from_format(t->color)) {
        u *= (float)t->width;
        v *= (float)t->height;
    }
    ref = ref < 0.0f ? 0.0f : (ref > most ? most : ref);
    if (((t->filter >> 24) & 0xF) == 1) {         /* MAG nearest */
        r = shadow_compared(ref, depth_texel(t, (int32_t)floorf(u),
                                             (int32_t)floorf(v), bits));
    } else {
        float fu = u - 0.5f, fv = v - 0.5f;
        int32_t iu = (int32_t)floorf(fu), iv = (int32_t)floorf(fv);
        float wu = fu - (float)iu, wv = fv - (float)iv;
        float p00 = shadow_compared(ref, depth_texel(t, iu,     iv,     bits));
        float p10 = shadow_compared(ref, depth_texel(t, iu + 1, iv,     bits));
        float p01 = shadow_compared(ref, depth_texel(t, iu,     iv + 1, bits));
        float p11 = shadow_compared(ref, depth_texel(t, iu + 1, iv + 1, bits));
        r = (p00 * (1.0f - wu) + p10 * wu) * (1.0f - wv)
          + (p01 * (1.0f - wu) + p11 * wu) * wv;
    }
    for (j = 0; j < 4; j++)
        out[j] = r;
}

/* What texture stage `st` contributes, by its SHADER_STAGE_PROGRAM mode
 * (xemu psh.c). Returns 0 when a clip-plane stage kills the pixel. */
static int rc_stage_fetch(int st, const float c[4], const float *cx,
                          const float *cy, float out[4])
{
    const Texture *t = &g_gpu.texs[st];
    uint32_t mode = (g_gpu.rc.stage_program >> (st * 5)) & 0x1F, j;
    float q = c[3] != 0.0f ? c[3] : 1.0f;

    switch (mode) {
    case 0:                                       /* NONE */
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
        return 1;
    case 1: case 2:                               /* PROJECT2D / 3D */
        if (depth_texel_bits(t->color) && t->valid) {
            rc_shadow(t, c[0] / q, c[1] / q, c[2] / q, depth_texel_bits(t->color), out);
            return 1;
        }
        if (cx && cy) {                           /* neighbours: the gradient */
            float qx = cx[3] != 0.0f ? cx[3] : 1.0f, qy = cy[3] != 0.0f ? cy[3] : 1.0f;
            float u = c[0] / q, v = c[1] / q;
            float g[4] = { cx[0] / qx - u, cx[1] / qx - v,
                           cy[0] / qy - u, cy[1] / qy - v };
            rc_texel(t, 0, u, v, g, out);
            return 1;
        }
        rc_texel(t, 0, c[0] / q, c[1] / q, NULL, out);
        return 1;
    case 3: {                                     /* CUBEMAP */
        float x = c[0], y = c[1], z = c[2];
        float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
        uint32_t face;
        if (!t->cube) {
            rc_texel(t, 0, c[0], c[1], NULL, out);
            return 1;
        }
        if (ax >= ay && ax >= az) {
            face = x > 0 ? 0 : 1; ma = ax; sc = x > 0 ? -z : z; tc = -y;
        } else if (ay >= az) {
            face = y > 0 ? 2 : 3; ma = ay; sc = x; tc = y > 0 ? z : -z;
        } else {
            face = z > 0 ? 4 : 5; ma = az; sc = z > 0 ? x : -x; tc = -y;
        }
        if (ma == 0.0f)
            ma = 1.0f;
        rc_texel(t, face * tex_face_stride(t), (sc / ma + 1.0f) * 0.5f,
                 (tc / ma + 1.0f) * 0.5f, NULL, out);
        return 1;
    }
    case 4:                                       /* PASSTHRU */
        for (j = 0; j < 4; j++)
            out[j] = c[j] < 0.0f ? 0.0f : (c[j] > 1.0f ? 1.0f : c[j]);
        return 1;
    case 5:                                       /* CLIPPLANE */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        for (j = 0; j < 4; j++) {
            int ge = (g_gpu.clip_plane_mode >> (st * 4 + j)) & 1;
            if (ge ? c[j] >= 0.0f : c[j] < 0.0f)
                return 0;
        }
        return 1;
    default:
        /* ponytail: bump-env and dot-product modes read zero; they are water
         * and bump effects -- add them when a title's look depends on one. */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return 1;
    }
}

/* The fixed-function fog unit, per vertex, from the program's oFog.x
 * (xemu vsh.c). Fog disabled reads as factor 1: no fog. */
static float fog_factor(float d)
{
    float f, px = g_gpu.fog_param[0], py = g_gpu.fog_param[1];
    if (!g_gpu.fog_enable)
        return 1.0f;
    /* An infinite distance -- W fog on a pre-transformed vertex whose RHW is
     * 0, as 2D quads and movies send -- means no fog in LINEAR and EXP and
     * full fog in the others (xemu vsh.c). */
    if (isinf(d))
        return g_gpu.fog_mode == 0x801 || g_gpu.fog_mode == 0x802
               || g_gpu.fog_mode == 0x803 ? 0.0f : 1.0f;
    switch (g_gpu.fog_mode) {
    case 0x800: case 0x802:                       /* EXP, EXP_ABS */
        f = px + exp2f(d * py * 16.0f) - 1.5f;
        break;
    case 0x801: case 0x803:                       /* EXP2, EXP2_ABS */
        f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f;
        break;
    default:                                      /* LINEAR, LINEAR_ABS */
        f = px + d * py - 1.0f;
        break;
    }
    if (g_gpu.fog_mode == 0x802 || g_gpu.fog_mode == 0x803
        || g_gpu.fog_mode == 0x804)
        f = fabsf(f);
    if (f != f)
        f = 1.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

static int alpha_test_pass(float a)
{
    int v = (int)(a * 255.0f + 0.5f), r = (int)(g_gpu.alpha_ref & 0xFF);
    switch (g_gpu.alpha_func) {
    case 0x200: return 0;                         /* NEVER    */
    case 0x201: return v <  r;                    /* LESS     */
    case 0x202: return v == r;                    /* EQUAL    */
    case 0x203: return v <= r;                    /* LEQUAL   */
    case 0x204: return v >  r;                    /* GREATER  */
    case 0x205: return v != r;                    /* NOTEQUAL */
    case 0x206: return v >= r;                    /* GEQUAL   */
    default:    return 1;                         /* ALWAYS   */
    }
}

/* Everything a triangle's pixels need, computed once per triangle, so the
 * pixel loop can run over any subset of rows on any thread. */
typedef struct {
    uint8_t *mem;
    uint32_t bpp;
    const Nv2aVshOutput *va, *vb, *vc;
    const float *a, *b, *c;
    float iw[3], uv[3][2], stc[3][4][4], vfog[3], fogc[4];
    double inv_area;
    float dl[3][2];                  /* d(l0,l1,l2)/dx and /dy, for texel gradients */
    float zlo, zhi;                  /* the corners' depth range */
    float clip_lo, clip_hi;          /* SET_CLIP_MIN, SET_CLIP_MAX */
    int clip;                        /* 0 off, 1 cull past them, 2 clamp to them */
    float zmax;                      /* largest depth the zeta format holds */
    float *zb;
    uint8_t *sb;                     /* the stencil, with its test on */
    int minx, maxx, miny, maxy, use_rc, textured;
    float zoff;                      /* polygon offset, kept inside 0..zmax */
} XfTri;

typedef struct { uint64_t depth_fail, pixels; uint32_t zpass; } XfCount;

/* Perspective-correct 1/w at the barycentrics (l0, l1, l2) moved one pixel
 * right (axis 0) or down (axis 1), and the matching barycentrics. */
static float xf_step_l(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *m0, float *m1, float *m2)
{
    *m0 = l0 + T->dl[0][axis];
    *m1 = l1 + T->dl[1][axis];
    *m2 = l2 + T->dl[2][axis];
    return *m0 * T->iw[0] + *m1 * T->iw[1] + *m2 * T->iw[2];
}

/* Texture coordinate of stage `st` one pixel over, as the pixel loop makes it. */
static void xf_tc_step(const XfTri *T, int st, float l0, float l1, float l2,
                       int axis, float out[4])
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);
    int j;

    for (j = 0; j < 4; j++)
        out[j] = (m0 * T->stc[0][st][j] + m1 * T->stc[1][st][j]
                + m2 * T->stc[2][st][j]) / pw;
}

/* The same for the fixed-function uv. */
static void xf_uv_step(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *u, float *v)
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);

    *u = (m0 * T->uv[0][0] + m1 * T->uv[1][0] + m2 * T->uv[2][0]) / pw;
    *v = (m0 * T->uv[0][1] + m1 * T->uv[1][1] + m2 * T->uv[2][1]) / pw;
}

/* Rows y0, y0+step, ... < maxy of triangle T. */
static void xf_rows(const XfTri *T, int y0, int step, XfCount *cnt)
{
    const float *a = T->a, *b = T->b, *c = T->c;
    const Nv2aVshOutput *va = T->va, *vb = T->vb, *vc = T->vc;
    int x, y, k, bilinear, aniso;
    /* Positions snap to 1/16 pixel, as on the Vulkan renderer, and a pixel
     * whose centre is on an edge is drawn only for a top or left edge. D3D's
     * 0.53125 offset then puts a full-surface quad's left edge through the
     * centre of column 0, which is drawn; unsnapped, column 0 and row 0 were
     * left out, and a blur pass smeared what they held across the picture.
     * In doubles: a corner the near plane cut can lie 1e5 pixels off the
     * screen, where the floats' products leave its weight at a visible pixel
     * mostly rounding, and its large 1/w turns that into texture coordinates
     * many texels off, in a grid. */
    double sa[2], sb[2], sc[2], sarea, inv_area, sgn;
    int tl0, tl1, tl2;

    for (k = 0; k < 2; k++) {
        sa[k] = floor((double)a[k] * 16.0) / 16.0;
        sb[k] = floor((double)b[k] * 16.0) / 16.0;
        sc[k] = floor((double)c[k] * 16.0) / 16.0;
    }
    sarea = (sb[0] - sa[0]) * (sc[1] - sa[1]) - (sb[1] - sa[1]) * (sc[0] - sa[0]);
    if (sarea == 0.0)
        return;
    inv_area = 1.0 / sarea;
    sgn = sarea > 0.0 ? 1.0 : -1.0;
    /* With the inside made positive, an edge is left if it runs up the
     * screen, top if it is level and runs right. */
#define XF_TOP_LEFT(p, q) (sgn * ((q)[1] - (p)[1]) < 0.0 \
                           || ((q)[1] == (p)[1] && sgn * ((q)[0] - (p)[0]) > 0.0))
    tl0 = XF_TOP_LEFT(sa, sb);
    tl1 = XF_TOP_LEFT(sb, sc);
    tl2 = XF_TOP_LEFT(sc, sa);
#undef XF_TOP_LEFT

    tex_filter_config(&bilinear, &aniso);
    for (y = y0; y < T->maxy; y += step) {
        for (x = T->minx; x < T->maxx; x++) {
            double px = (double)x + 0.5, py = (double)y + 0.5;
            double w0 = (sb[0] - sa[0]) * (py - sa[1]) - (sb[1] - sa[1]) * (px - sa[0]);
            double w1 = (sc[0] - sb[0]) * (py - sb[1]) - (sc[1] - sb[1]) * (px - sb[0]);
            double w2 = (sa[0] - sc[0]) * (py - sc[1]) - (sa[1] - sc[1]) * (px - sc[0]);
            float l0, l1, l2, z, col[4], pw;
            uint32_t argb;
            if (!((sgn * w0 > 0.0 || (w0 == 0.0 && tl0))
               && (sgn * w1 > 0.0 || (w1 == 0.0 && tl1))
               && (sgn * w2 > 0.0 || (w2 == 0.0 && tl2))))
                continue;
            /* w1 is opposite a, w2 opposite b, w0 opposite c. */
            l0 = (float)(w1 * inv_area);
            l1 = (float)(w2 * inv_area);
            l2 = (float)(w0 * inv_area);
            z = l0 * a[2] + l1 * b[2] + l2 * c[2];
            /* Interpolated in float, a quad drawn exactly at the far plane
             * (z = 0xFFFFFF, as 2D movie backdrops are) rounds to 0x1000000
             * in scattered pixels and then fails LEQUAL against the cleared
             * buffer: vertical streaks through every movie. Interpolation
             * can never leave the corners' own range, so clamp to that, not
             * to the zeta range: a triangle wholly beyond the far plane must
             * still fail the test against a cleared buffer. */
            if (z > T->zhi) z = T->zhi;
            else if (z < T->zlo) z = T->zlo;
            if (T->zoff != 0.0f) {
                z += T->zoff;
                z = z < 0.0f ? 0.0f : (z > T->zmax ? T->zmax : z);
            }
            /* Past the clip limits the console culls the pixel, whatever
             * the depth test, unless ZMIN_MAX_CONTROL clamps it to them. */
            if (T->clip && (z < T->clip_lo || z > T->clip_hi)) {
                if (T->clip == 1)
                    continue;
                z = z < T->clip_lo ? T->clip_lo : T->clip_hi;
            }
            {
                float *zp = T->zb ? &T->zb[(size_t)y * NV_ZBUF_W + x] : NULL;
                uint8_t *sp = T->sb ? &T->sb[(size_t)y * NV_ZBUF_W + x] : NULL;
                int shade = (g_gpu.color_mask & 0x01010101u) || g_gpu.alpha_test;
                int sfail = sp && !stencil_pass(*sp);
                int zfail = !sfail && zp && g_gpu.depth_test && !depth_pass(z, *zp);
                /* Stencil and depth tests, then shade, then alpha test, and
                 * only then the writes: an alpha-tested texel that is cut
                 * away must not leave its depth behind (foliage, fences). The
                 * hardware tests alpha first, so with a stencil a failed pixel
                 * is shaded to learn whether its stencil changes. */
                if ((sfail || zfail) && !(sp && g_gpu.alpha_test)) {
                    if (sp)
                        stencil_apply(sp, sfail ? 0x0370 : 0x0374);
                    if (zfail)
                        cnt->depth_fail++;
                    continue;
                }
                argb = 0;
                if (shade) {
                    /* Colours and fog as the texture coordinates: across the
                     * triangle in the eye's space, weighted by 1 / w. Linear on
                     * the screen, a triangle whose near corners lie far off
                     * the surface takes the far corner's colour alone. */
                    float m0 = l0 * T->iw[0], m1 = l1 * T->iw[1], m2 = l2 * T->iw[2];
                    pw = m0 + m1 + m2;
                    for (k = 0; k < 4; k++)
                        col[k] = (m0 * va->d0[k] + m1 * vb->d0[k] + m2 * vc->d0[k]) / pw;
                    if (T->use_rc) {
                        float d1[4], fog[4], t[4][4], out[4], tc[4];
                        int st, j, keep = 1;
                        for (k = 0; k < 4; k++)
                            d1[k] = (m0 * va->d1[k] + m1 * vb->d1[k] + m2 * vc->d1[k]) / pw;
                        fog[0] = T->fogc[0]; fog[1] = T->fogc[1]; fog[2] = T->fogc[2];
                        fog[3] = (m0 * T->vfog[0] + m1 * T->vfog[1] + m2 * T->vfog[2]) / pw;
                        for (st = 0; st < 4 && keep; st++) {
                            if (!((g_gpu.rc.stage_program >> (st * 5)) & 0x1F)) {
                                t[st][0] = t[st][1] = t[st][2] = 0.0f;
                                t[st][3] = 1.0f;
                                continue;
                            }
                            for (j = 0; j < 4; j++)
                                tc[j] = (l0 * T->stc[0][st][j] + l1 * T->stc[1][st][j]
                                       + l2 * T->stc[2][st][j]) / pw;
                            if (aniso) {
                                /* The same coordinate one pixel right and one
                                 * down: the difference is the gradient. */
                                float tcx[4], tcy[4];
                                xf_tc_step(T, st, l0, l1, l2, 0, tcx);
                                xf_tc_step(T, st, l0, l1, l2, 1, tcy);
                                keep = rc_stage_fetch(st, tc, tcx, tcy, t[st]);
                            } else {
                                keep = rc_stage_fetch(st, tc, NULL, NULL, t[st]);
                            }
                        }
                        if (!keep)
                            continue;
                        nv2a_rc_eval(&g_gpu.rc, col, d1, fog,
                                     (const float (*)[4])t, out);
                        if (g_gpu.alpha_test && !alpha_test_pass(out[3]))
                            continue;
                        argb = pack_color(out);
                    } else {
                        argb = pack_color(col);
                        if (T->textured) {
                            uint32_t texel;
                            float tu, tv;
                            tu = (l0 * T->uv[0][0] + l1 * T->uv[1][0] + l2 * T->uv[2][0]) / pw;
                            tv = (l0 * T->uv[0][1] + l1 * T->uv[1][1] + l2 * T->uv[2][1]) / pw;
                            if (bilinear) {
                                uint32_t acc[4] = {0, 0, 0, 0}, n = 1, i;
                                float tap0[2] = {0.0f, 0.0f}, dtap[2] = {0.0f, 0.0f};
                                if (aniso) {
                                    float ux, vx, uy, vy, gx[2], gy[2];
                                    xf_uv_step(T, l0, l1, l2, 0, &ux, &vx);
                                    xf_uv_step(T, l0, l1, l2, 1, &uy, &vy);
                                    gx[0] = ux - tu; gx[1] = vx - tv;
                                    gy[0] = uy - tu; gy[1] = vy - tv;
                                    n = aniso_footprint(gx, gy, (uint32_t)aniso, tap0, dtap);
                                }
                                for (i = 0; i < n; i++)
                                    if (!bilinear_accum(tu + tap0[0] + (float)i * dtap[0],
                                                        tv + tap0[1] + (float)i * dtap[1], acc))
                                        break;
                                if (i == n)
                                    argb = modulate(filter_result(acc, n), col);
                            } else if (sample_texture((uint32_t)(int32_t)floorf(tu),
                                                      (uint32_t)(int32_t)floorf(tv), &texel))
                                argb = modulate(texel, col);
                        }
                        if (g_gpu.alpha_test
                            && !alpha_test_pass((float)(argb >> 24) / 255.0f))
                            continue;
                    }
                }
                if (sfail || zfail) {               /* stencil and alpha test on */
                    stencil_apply(sp, sfail ? 0x0370 : 0x0374);
                    if (zfail)
                        cnt->depth_fail++;
                    continue;
                }
                if (sp)
                    stencil_apply(sp, 0x0378);
                if (zp && g_gpu.depth_mask)
                    *zp = z;
                if (g_gpu.zpass_enable)
                    cnt->zpass++;
                if (!(g_gpu.color_mask & 0x01010101u))
                    continue;              /* colour writes off: depth only */
                cnt->pixels++;
            }
            put_pixel(T->mem, T->bpp, x, y, argb);
        }
    }
}

/* Worker threads for big triangles.
 *
 * The rasteriser is a software GPU, and a Burnout 3 frame is dominated by a
 * handful of full-screen passes -- composites, blurs, the menu backdrops --
 * each two triangles of 300,000 pixels through the register combiners. Those
 * split cleanly by row: every pixel reads only its own depth and colour, so
 * interleaved rows on N threads need no locking. Small triangles stay on the
 * executor thread, where waking workers would cost more than it saves.
 * RECOMP_RASTER_THREADS=<n> sets the count (1 = off); the default leaves a
 * few cores for the title and the host.
 * ponytail: g_gpu.pixels/pixel_max in put_pixel are unsynchronised stats and
 * may undercount; nothing depends on them. */
#define NV_RASTER_MAX_THREADS 16
#define NV_RASTER_MT_MIN_PIXELS 8192

/* Worker k owns the rows y with y % n == k, for every triangle of the run,
 * in submission order. Each pixel therefore sees its triangles in the order
 * the title drew them, whichever thread draws it. */
static void xf_rows_owned(const XfTri *tris, int ntris, int k, int n,
                          XfCount *cnt)
{
    int i;
    for (i = 0; i < ntris; i++) {
        int y0 = tris[i].miny + ((k - tris[i].miny) % n + n) % n;
        xf_rows(&tris[i], y0, n, cnt);
    }
}

/* Workers that actually drew in the most recent batch, and the configured
 * pool size. Diagnostics, and the only way a test can tell a pool that ran
 * from a pool that was merely created -- tests/nv2a_raster_posix_pool. */
static int s_raster_last_workers = 1;
int nv2a_raster_last_workers(void) { return s_raster_last_workers; }

#if defined(_WIN32)
static struct {
    int n;                                  /* threads incl. the caller */
    HANDLE start[NV_RASTER_MAX_THREADS], done;
    volatile LONG pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static DWORD WINAPI raster_worker(LPVOID arg)
{
    int k = (int)(intptr_t)arg;
    for (;;) {
        WaitForSingleObject(s_pool.start[k], INFINITE);
        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);
        if (InterlockedDecrement(&s_pool.pending) == 0)
            SetEvent(s_pool.done);
    }
    return 0;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        SYSTEM_INFO si;
        int n, k;
        init = 1;
        GetSystemInfo(&si);
        n = e ? atoi(e) : (int)si.dwNumberOfProcessors - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            s_pool.done = CreateEventA(NULL, FALSE, FALSE, NULL);
            for (k = 0; k < n - 1; k++) {
                s_pool.start[k] = CreateEventA(NULL, FALSE, FALSE, NULL);
                CloseHandle(CreateThread(NULL, 0, raster_worker,
                                         (LPVOID)(intptr_t)k, 0, NULL));
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    for (k = 0; k < n - 1; k++)
        SetEvent(s_pool.start[k]);
    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);
        WaitForSingleObject(s_pool.done, INFINITE);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }
    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#else
/* The same pool on pthreads. One mutex and two conditions rather than a
 * per-worker event: a generation counter, bumped under the lock, is what a
 * worker waits on, so a batch that starts and finishes before a worker reaches
 * its wait is still seen -- a plain signal there would be lost and the batch
 * would hang on the join. */
static struct {
    int n;                                  /* threads incl. the caller */
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    unsigned long generation;
    int pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static void *raster_worker(void *arg)
{
    int k = (int)(intptr_t)arg;
    unsigned long seen = 0;
    for (;;) {
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.generation == seen)
            pthread_cond_wait(&s_pool.start, &s_pool.lock);
        seen = s_pool.generation;
        pthread_mutex_unlock(&s_pool.lock);

        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);

        pthread_mutex_lock(&s_pool.lock);
        if (--s_pool.pending == 0)
            pthread_cond_signal(&s_pool.done);
        pthread_mutex_unlock(&s_pool.lock);
    }
    return NULL;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        int n, k;
        init = 1;
        /* Same policy as the Windows branch: leave a few cores for the title
         * and the host unless the variable says otherwise. */
        n = e ? atoi(e) : (int)(cpus > 0 ? cpus : 1) - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            pthread_mutex_init(&s_pool.lock, NULL);
            pthread_cond_init(&s_pool.start, NULL);
            pthread_cond_init(&s_pool.done, NULL);
            for (k = 0; k < n - 1; k++) {
                pthread_t t;
                if (pthread_create(&t, NULL, raster_worker,
                                   (void *)(intptr_t)k) != 0) {
                    /* Short pool rather than no drawing: the rows this worker
                     * would have owned must still be drawn by someone, so fall
                     * back to the size that did start. */
                    s_pool.n = k + 1;
                    break;
                }
                pthread_detach(t);
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }

    pthread_mutex_lock(&s_pool.lock);
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    s_pool.generation++;
    pthread_cond_broadcast(&s_pool.start);
    pthread_mutex_unlock(&s_pool.lock);

    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);   /* the caller's share */
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.pending != 0)
            pthread_cond_wait(&s_pool.done, &s_pool.lock);
        pthread_mutex_unlock(&s_pool.lock);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }

    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#endif

int nv2a_raster_pool_size(void) { return raster_pool_size(); }

/* Triangles waiting for the end of their batch.
 *
 * A level is thousands of small triangles, each far below the size worth
 * waking the pool for, so they all drew on the executor thread while the
 * workers slept: Fallout: Brotherhood of Steel's first level ran at 5 fps
 * with the executor at 100% and every worker idle. Queuing a batch's
 * triangles and handing the whole run over at once costs one wake per batch.
 * GPU state cannot change inside a batch, so drawing later reads the same
 * state. The vertices are copied: near-plane clipping passes stack locals.
 * ponytail: a fixed-size queue flushed when full; 2048 covers a typical
 * batch, and a bigger one just splits into several runs. */
#define XF_QUEUE_MAX 2048
typedef struct { XfTri t; Nv2aVshOutput v[3]; } XfQueued;
static XfQueued *s_xfq;
static XfTri s_xfq_tris[XF_QUEUE_MAX];
static int s_xfq_n;
static long s_xfq_px;

static void xf_queue_flush(void)
{
    XfCount cnt = {0, 0, 0};
    int i;

    if (!s_xfq_n)
        return;
    for (i = 0; i < s_xfq_n; i++)
        s_xfq_tris[i] = s_xfq[i].t;
    xf_rows_parallel(s_xfq_tris, s_xfq_n, s_xfq_px, &cnt);
    g_gpu.xf_depth_fail += cnt.depth_fail;
    g_gpu.xf_pixels += cnt.pixels;
    g_gpu.zpass_count += cnt.zpass;
    s_xfq_n = 0;
    s_xfq_px = 0;
}

static void xf_queue_push(const XfTri *T)
{
    XfQueued *q;

    if (!s_xfq && !(s_xfq = (XfQueued *)malloc(XF_QUEUE_MAX * sizeof *s_xfq))) {
        XfCount cnt = {0, 0, 0};
        xf_rows_parallel(T, 1, 0, &cnt);
        return;
    }
    if (s_xfq_n == XF_QUEUE_MAX)
        xf_queue_flush();
    q = &s_xfq[s_xfq_n++];
    q->t = *T;
    q->v[0] = *T->va; q->v[1] = *T->vb; q->v[2] = *T->vc;
    q->t.va = &q->v[0]; q->t.vb = &q->v[1]; q->t.vc = &q->v[2];
    q->t.a = q->v[0].pos; q->t.b = q->v[1].pos; q->t.c = q->v[2].pos;
    s_xfq_px += (long)(T->maxx - T->minx) * (T->maxy - T->miny);
}

static void raster_xf_triangle(const Nv2aVshOutput *va, const Nv2aVshOutput *vb,
                               const Nv2aVshOutput *vc)
{
    XfTri T;
    XfCount cnt = {0, 0, 0};
    const Nv2aVshOutput *v[3];
    const float *a, *b, *c;
    float area, su = 1.0f, sv = 1.0f;
    int k;
    static int no_rc = -1;

    if (no_rc < 0)
        no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    memset(&T, 0, sizeof T);
    T.mem = (uint8_t *)xbox_GetMemoryOffset();
    T.bpp = nv2a_surface_bpp();
    T.textured = g_gpu.texs[0].valid && !s_xf_no_tex;
    T.use_rc = g_gpu.rc_seen && !no_rc;
    T.zmax = ((g_gpu.format >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f;
    T.va = va; T.vb = vb; T.vc = vc;

    v[0] = va; v[1] = vb; v[2] = vc;
    a = va->pos; b = vb->pos; c = vc->pos;
    T.a = a; T.b = b; T.c = c;
    T.zlo = fminf(a[2], fminf(b[2], c[2]));
    T.zhi = fmaxf(a[2], fmaxf(b[2], c[2]));
    /* Limits never set (both 0) leave depth alone. CULL_NEAR_FAR (bit 0)
     * culls as the default does; bit 4 clamps instead. */
    T.clip_lo = reg_f(0x0394);
    T.clip_hi = reg_f(0x0398);
    T.clip = T.clip_hi > T.clip_lo ? ((g_gpu_reg[0x1D78 / 4] & 0x10u) ? 2 : 1) : 0;
    if (T.bpp != 4 && T.bpp != 2)
        return;
    if (a[3] <= 0.0f || b[3] <= 0.0f || c[3] <= 0.0f) {
        g_gpu.tris_behind++;
        return;
    }
    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f || area != area) {
        g_gpu.xf_degenerate++;
        return;
    }
    for (k = 0; k < 3; k++) {
        if (!g_gpu.xf_seeded)
            g_gpu.xf_min[k] = g_gpu.xf_max[k] = a[k];
        if (a[k] < g_gpu.xf_min[k]) g_gpu.xf_min[k] = a[k];
        if (a[k] > g_gpu.xf_max[k]) g_gpu.xf_max[k] = a[k];
    }
    g_gpu.xf_seeded = 1;
    if (!surface_begin_batch(T.mem))
        return;
    if (g_gpu.depth_test || g_gpu.depth_mask)
        T.zb = zbuf_current(1);
    if (g_gpu_reg[0x032C / 4])                          /* SET_STENCIL_TEST_ENABLE */
        T.sb = stencil_current();
    if (tex_size_from_format(g_gpu.texs[0].color)) {
        su = (float)g_gpu.texs[0].width;
        sv = (float)g_gpu.texs[0].height;
    }
    for (k = 0; k < 3; k++) {
        T.iw[k] = 1.0f / v[k]->pos[3];
        T.uv[k][0] = v[k]->tex[0][0] * su * T.iw[k];
        T.uv[k][1] = v[k]->tex[0][1] * sv * T.iw[k];
    }
    if (T.use_rc) {
        int st, j;
        for (k = 0; k < 3; k++) {
            for (st = 0; st < 4; st++)
                for (j = 0; j < 4; j++)
                    T.stc[k][st][j] = v[k]->tex[st][j] * T.iw[k];
            T.vfog[k] = fog_factor(v[k]->fog[0]);
        }
        /* FOG_COLOR is R in bits 0-7, the reverse of a D3DCOLOR. */
        nv2a_rc_unpack(g_gpu.fog_color, T.fogc);
        { float r = T.fogc[2]; T.fogc[2] = T.fogc[0]; T.fogc[0] = r; }
    }

    T.minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    T.maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    T.miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    T.maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));
    if (T.minx < (int)g_gpu.clip_x) T.minx = (int)g_gpu.clip_x;
    if (T.miny < (int)g_gpu.clip_y) T.miny = (int)g_gpu.clip_y;
    if (T.maxx > (int)(g_gpu.clip_x + g_gpu.clip_w)) T.maxx = (int)(g_gpu.clip_x + g_gpu.clip_w);
    if (T.maxy > (int)(g_gpu.clip_y + g_gpu.clip_h)) T.maxy = (int)(g_gpu.clip_y + g_gpu.clip_h);
    if (T.maxx > NV_ZBUF_W) T.maxx = NV_ZBUF_W;
    if (T.maxy > NV_ZBUF_H) T.maxy = NV_ZBUF_H;
    if (T.minx >= T.maxx || T.miny >= T.maxy) {
        g_gpu.tris_skipped_offscreen++;
        g_gpu.xf_offscreen++;
        return;
    }
    g_gpu.xf_drawn++;
    T.inv_area = 1.0 / (((double)b[0] - a[0]) * ((double)c[1] - a[1])
                      - ((double)b[1] - a[1]) * ((double)c[0] - a[0]));
    /* The edge functions are linear, so a barycentric moves by a constant per
     * pixel step. l0 = w1/area, l1 = w2/area, l2 = w0/area as in xf_rows. */
    T.dl[0][0] = -(c[1] - b[1]) * T.inv_area;  T.dl[0][1] = (c[0] - b[0]) * T.inv_area;
    T.dl[1][0] = -(a[1] - c[1]) * T.inv_area;  T.dl[1][1] = (a[0] - c[0]) * T.inv_area;
    T.dl[2][0] = -(b[1] - a[1]) * T.inv_area;  T.dl[2][1] = (b[0] - a[0]) * T.inv_area;
    /* Polygon offset for filled triangles (shadow maps use it so a surface
     * does not shadow itself): SCALE_FACTOR times the steeper of the depth
     * slopes per pixel, plus BIAS depth steps. Depth here is in the buffer's
     * own units, so one step is 1 for Z16 and Z24 alike. */
    if (g_gpu_reg[0x0338 / 4] & 1) {             /* SET_POLY_OFFSET_FILL_ENABLE */
        double dzdx = T.dl[0][0] * (double)a[2] + T.dl[1][0] * (double)b[2]
                    + T.dl[2][0] * (double)c[2];
        double dzdy = T.dl[0][1] * (double)a[2] + T.dl[1][1] * (double)b[2]
                    + T.dl[2][1] * (double)c[2];
        double m = fmax(fabs(dzdx), fabs(dzdy));
        T.zoff = (float)(reg_f(0x0384) * m + reg_f(0x0388));  /* SCALE_FACTOR, BIAS */
    }

    xf_queue_push(&T);
    (void)cnt;
    g_gpu.tris_drawn++;
    nv2a_note_drawn();
}

/* Near-plane clipping.
 *
 * A triangle with a vertex behind the eye (w <= 0) used to be dropped whole.
 * That is invisible for distant geometry and ruinous close up: in a chase
 * view the road under the camera is exactly the set of triangles that reach
 * behind it, so the bottom of the frame showed a hole -- a quarter of every
 * race frame's triangles went this way.
 *
 * Clipping has to happen in clip space, but the D3D epilogue has already
 * divided x, y and z by w and applied the viewport, leaving w alone. Each
 * vertex is taken to (x*w, y*w, z*w, w): screen = clip / w * scale + offset
 * makes that an affine image of clip space, so clipping and interpolating
 * there is exact without knowing the scale. That matters: the viewport is
 * the title's own business -- c[58]/c[59] for most, but SSX 3's programs
 * keep it elsewhere and c[58] reads 0, which turned every clipped triangle
 * into a point. Everything else the vertex carries -- colours, fog, texture
 * coordinates -- is linear in clip space and is interpolated directly.
 *
 * The polygon is clipped against w = NV_CLIP_W and then the near plane
 * z = 0 (Sutherland-Hodgman), divided back by w, and fanned. The near plane
 * is screen z = the viewport's z offset (s_xf_o[2], 0 for D3D). Clipping at
 * w alone let geometry between the eye and the near plane through at huge
 * screen coordinates: torn streaks at the frame's edges. RECOMP_CLIP_NEAR_Z=0
 * clips at w only.
 * ponytail: near planes only; x/y/far fall to the rasteriser's bounds
 * check, which is correct, just slower for huge off-screen triangles. */
#define NV_CLIP_W 1e-3f

/* The z offset of the current batch's screen-space transform (the near
 * plane, see above), scaled like the vertices. Set by xf_set_viewport(). */
static float s_xf_o[3];

/* a * s + b * t, each weight computed on its own: with a vertex at 1e26 and
 * t a hair under 1, a + (b - a) * t rounds t to 1 and cancels to 0, which put
 * a clipped corner at the screen's origin. */
static void xf_lerp(const Nv2aVshOutput *a, const Nv2aVshOutput *b, float s,
                    float t, Nv2aVshOutput *out)
{
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)out;
    size_t i, n = sizeof(Nv2aVshOutput) / sizeof(float);
    for (i = 0; i < n; i++)
        po[i] = pa[i] * s + pb[i] * t;
}

/* Signed distance of a vertex in (x*w, y*w, z*w, w) to clip plane `pl`:
 * 0 is w = NV_CLIP_W, 1 the near plane. */
static float xf_clip_dist(const Nv2aVshOutput *v, int pl)
{
    return pl == 0 ? v->pos[3] - NV_CLIP_W : v->pos[2] - s_xf_o[2] * v->pos[3];
}

/* Sutherland-Hodgman: clip polygon in[0..n) against plane pl into out. */
static int xf_clip_poly(const Nv2aVshOutput *in, int n, int pl,
                        Nv2aVshOutput *out)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        const Nv2aVshOutput *p = &in[i], *q = &in[(i + 1) % n];
        float dp = xf_clip_dist(p, pl), dq = xf_clip_dist(q, pl);
        if (dp >= 0.0f)
            out[m++] = *p;
        if ((dp >= 0.0f) != (dq >= 0.0f)) {
            Nv2aVshOutput *v = &out[m++];
            xf_lerp(p, q, dq / (dq - dp), dp / (dp - dq), v);
            /* Exactly on the plane: at w in the 1e4s the lerp's rounding is
             * bigger than NV_CLIP_W, and a w <= 0 divides to inf/NaN. */
            if (pl == 0)
                v->pos[3] = NV_CLIP_W;
            else
                v->pos[2] = s_xf_o[2] * v->pos[3];
        }
    }
    return m;
}

static void raster_xf_clipped(const Nv2aVshOutput *a, const Nv2aVshOutput *b,
                              const Nv2aVshOutput *c)
{
    static int near_z = -1;
    const Nv2aVshOutput *in[3];
    Nv2aVshOutput p0[8], p1[8];
    int n = 3, i, j, pl, planes, inside = 1;

    if (near_z < 0) {
        const char *e = getenv("RECOMP_CLIP_NEAR_Z");
        near_z = !(e && e[0] == '0');
    }
    planes = near_z ? 2 : 1;
    in[0] = a; in[1] = b; in[2] = c;
    for (i = 0; i < 3; i++) {
        p0[i] = *in[i];
        for (j = 0; j < 3; j++)
            p0[i].pos[j] = in[i]->pos[j] * in[i]->pos[3];
        for (pl = 0; pl < planes; pl++) {
            float d = xf_clip_dist(&p0[i], pl);
            if (d != d || d - d != 0.0f)
                return;                       /* not finite: no position at all */
            if (d < 0.0f)
                inside = 0;
        }
    }
    if (inside) {
        raster_xf_triangle(a, b, c);
        return;
    }
    n = xf_clip_poly(p0, n, 0, p1);
    if (planes > 1 && n)
        n = xf_clip_poly(p1, n, 1, p0);
    else
        memcpy(p0, p1, sizeof p1);
    if (n < 3) {
        g_gpu.tris_behind++;                  /* wholly clipped away */
        return;
    }
    /* Back to screen space: divide by the (now positive) w. */
    for (i = 0; i < n; i++)
        for (j = 0; j < 3; j++)
            p0[i].pos[j] /= p0[i].pos[3];
    for (i = 1; i + 1 < n; i++)
        raster_xf_triangle(&p0[0], &p0[i], &p0[i + 1]);
}

/* About 7 MB, so allocated by the first batch that transforms rather than
 * carried in every build that never turns the executor on. */
static Nv2aVshOutput *s_xf;

static void xf_set_viewport(void)
{
    const float *of = nv2a_vsh_constant(59);

    s_xf_o[0] = of[0] * g_gpu.aa_sx;
    s_xf_o[1] = of[1] * g_gpu.aa_sy;
    s_xf_o[2] = of[2];
}

static void raster_batch_program(void)
{
    uint32_t i, n = g_gpu.idx_count;

    if (!s_xf && !(s_xf = (Nv2aVshOutput *)calloc(NV_MAX_INDICES, sizeof *s_xf)))
        return;
    for (i = 0; i < n; i++)
        if (!nv2a_transform_vertex(g_gpu.idx[i], &s_xf[i]))
            return;                                    /* no program loaded */
    xf_set_viewport();
    {
        const VertexAttr *tc = nv2a_texcoord_attr();
        s_xf_no_tex = !nv2a_batch_uses_program() && !(tc->offset && tc->stride);
    }
    if (nv2a_batch_uses_program()) {
        g_gpu.batches_program++;
        g_gpu.verts_program += n;
    } else {
        static int ftrace = -1;

        g_gpu.batches_ffp++;
        /* RECOMP_FFP_TRACE: the matrix and the first vertices of the first few
         * fixed-function batches, raw and transformed -- the one view that
         * tells a wrong matrix layout from wrong vertex data. */
        if (ftrace < 0)
            ftrace = getenv("RECOMP_FFP_TRACE") != NULL;
        if (ftrace && g_gpu.batches_ffp <= 4) {
            const float *m = g_gpu.composite;
            float in[4];

            xbox_HostLog("  [FFP] batch %u prim %u n %u mode 0x%X"
                         " clip %ux%u+%u+%u aa %gx%g\n"
                         "  [FFP]   M = %g %g %g %g | %g %g %g %g |"
                         " %g %g %g %g | %g %g %g %g\n",
                         g_gpu.batches_ffp, g_gpu.prim, n, g_gpu.xf_mode,
                         g_gpu.clip_w, g_gpu.clip_h, g_gpu.clip_x, g_gpu.clip_y,
                         g_gpu.aa_sx, g_gpu.aa_sy,
                         m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                         m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
            for (i = 0; i < n && i < 4; i++) {
                nv2a_fetch_attr(&g_gpu.attr[0], g_gpu.idx[i], in);
                xbox_HostLog("  [FFP]   v%u (%g %g %g %g) -> (%g %g %g, w %g)\n",
                             g_gpu.idx[i], in[0], in[1], in[2], in[3],
                             s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                             s_xf[i].pos[3]);
            }
        }
    }
    if (g_gpu.blend_enable) {
        uint32_t pair = g_gpu.blend_sfactor << 16 | (g_gpu.blend_dfactor & 0xFFFF);
        int j;
        for (j = 0; j < g_gpu.blend_npairs && g_gpu.blend_pairs[j] != pair; j++)
            ;
        if (j == g_gpu.blend_npairs && j < 16)
            g_gpu.blend_pairs[g_gpu.blend_npairs++] = pair;
    }
    {
        /* RECOMP_VSH_TRACE=<n>: print n program batches -- attribute setup,
         * raw inputs, key constants, and what came out. */
        static int left = -1;
        if (left < 0) {
            const char *t = getenv("RECOMP_VSH_TRACE");
            left = t ? atoi(t) : 0;
        }
        /* Spread out: one every 20000 program batches, so a run that spends
         * its first half in menus still traces the 3D scene. */
        if (left > 0 && n >= 3 && g_gpu.batches_program % 20000 == 0) {
            float in[4];
            left--;
            xbox_HostLog("[VTRACE] prim %u n %u idx %u %u %u\n", g_gpu.prim,
                         n, g_gpu.idx[0], g_gpu.idx[1], g_gpu.idx[2]);
            for (i = 0; i < NV_VERTEX_ATTRS; i++) {
                const VertexAttr *at = &g_gpu.attr[i];
                if (!at->size)
                    continue;
                nv2a_fetch_attr(at, g_gpu.idx[0], in);
                xbox_HostLog("[VTRACE]   v%u off %08X type %u size %u"
                             " stride %u = %g %g %g %g\n", i, at->offset, at->type,
                             at->size, at->stride, in[0], in[1], in[2], in[3]);
            }
            {
                static const uint32_t cs[] = {58, 59, 96, 97, 112, 113, 114, 115};
                for (i = 0; i < 8; i++) {
                    const float *c = nv2a_vsh_constant(cs[i]);
                    xbox_HostLog("[VTRACE]   c[%u] %g %g %g %g%c", cs[i],
                                 c[0], c[1], c[2], c[3], 10);
                }
            }
            for (i = 0; i < 3; i++)
                xbox_HostLog("[VTRACE]   out%u pos %g %g %g %g\n", i,
                             s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                             s_xf[i].pos[3]);
        }
    }
    for (i = 0; i < NV2A_VSH_INPUTS; i++) {
        const VertexAttr *at = &g_gpu.attr[i];
        uint32_t f = at->type | (at->size << 4) | (i << 8), j;
        if (!at->size || !at->stride)
            continue;
        for (j = 0; j < (uint32_t)g_gpu.xf_nfmt && g_gpu.xf_fmt[j] != f; j++)
            ;
        if (j == (uint32_t)g_gpu.xf_nfmt && g_gpu.xf_nfmt < 16)
            g_gpu.xf_fmt[g_gpu.xf_nfmt++] = f;
    }
    if (g_gpu.texs[0].valid)
        note_texture_use();

    switch (g_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3)
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if ((i & 1) && strip_alt_winding())
                raster_xf_clipped(&s_xf[i+1], &s_xf[i], &s_xf[i+2]);
            else
                raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++)
            raster_xf_clipped(&s_xf[0], &s_xf[i], &s_xf[i+1]);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+2], &s_xf[i+3]);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+3]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+3], &s_xf[i+2]);
        }
        break;
    default:
        break;
    }
    if (g_ftrace == 2 && nv2a_batch_uses_program() && n >= 3)
        xbox_HostLog("[FTRACE]     v0 %g %g %g %g  v1 %g %g  v2 %g %g%c",
                     s_xf[0].pos[0], s_xf[0].pos[1], s_xf[0].pos[2],
                     s_xf[0].pos[3], s_xf[1].pos[0], s_xf[1].pos[1],
                     s_xf[2].pos[0], s_xf[2].pos[1], 10);
    /* The batch's triangles, all at once (see xf_queue_push). */
    xf_queue_flush();
}

/* The software back end's clear, from the executor's state. */
static void soft_clear(const Nv2aTarget *t, const Nv2aRenderState *rs_in,
                       const Nv2aRawClear *c)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = nv2a_surface_bpp();
    uint32_t param = c->flags;
    uint32_t y, x;

    (void)t; (void)rs_in;
    if (param & 0x01)                      /* Z */
        zbuf_clear();
    if (param & 0x02)                      /* stencil */
        stencil_clear();
    if (!(param & NV097_CLEAR_COLOR_MASK))
        return;                            /* depth/stencil only */
    if (!g_gpu.color_offset || !g_gpu.pitch || !g_gpu.clip_h || bpp == 0)
        return;
    {
        uint32_t base = nv2a_dma_resolve(g_gpu.color_offset);
        if (nv2a_surface_write_refused(base,
                                  (g_gpu.clip_y + g_gpu.clip_h) * g_gpu.pitch,
                                  "clear"))
            return;
        g_gpu.color_base = base;
    }

    nv2a_surface_swizzle_update();
    if (g_swz_on) {
        /* The clear covers CLEAR_RECT, not the surface clip: SSX 3 clears
         * its 128x128 shadow maps whole but draws them through a 124x124
         * clip, and samples them clamped -- the ring the clip leaves must be
         * the clear colour, or everything outside a shadow is dark. */
        uint8_t *base = mem + g_gpu.color_base;
        uint32_t sw = 1u << ((g_gpu.format >> 16) & 0xF);
        uint32_t sh = 1u << ((g_gpu.format >> 24) & 0xF);
        uint32_t x0 = g_gpu.clip_x, x1 = g_gpu.clip_x + g_gpu.clip_w;
        uint32_t y0 = g_gpu.clip_y, y1 = g_gpu.clip_y + g_gpu.clip_h;
        uint16_t v16 = pack16(g_gpu.clear_color, g_gpu.format & 0xF);
        if ((g_gpu.clear_rect_set & 3) == 3) {
            x0 = g_gpu.clear_rect_h & 0xFFFF; x1 = (g_gpu.clear_rect_h >> 16) + 1;
            y0 = g_gpu.clear_rect_v & 0xFFFF; y1 = (g_gpu.clear_rect_v >> 16) + 1;
        }
        if (x1 > sw) x1 = sw;
        if (y1 > sh) y1 = sh;
        for (y = y0; y < y1; y++)
            for (x = x0; x < x1; x++) {
                size_t i = swizzle_deposit(x, g_swz_mx) | swizzle_deposit(y, g_swz_my);
                if (bpp == 4)
                    ((uint32_t *)base)[i] = g_gpu.clear_color;
                else if (bpp == 2)
                    ((uint16_t *)base)[i] = v16;
            }
    } else
    for (y = 0; y < g_gpu.clip_h; y++) {
        uint8_t *row = mem + g_gpu.color_base
                     + (size_t)(g_gpu.clip_y + y) * g_gpu.pitch;
        if (bpp == 4) {
            uint32_t *p = (uint32_t *)row + g_gpu.clip_x;
            for (x = 0; x < g_gpu.clip_w; x++)
                p[x] = g_gpu.clear_color;
        } else if (bpp == 2) {
            /* The clear value is always given as A8R8G8B8; a 16-bit surface
             * takes the same colour reduced to its own format. */
            uint16_t v = pack16(g_gpu.clear_color, g_gpu.format & 0xF);
            uint16_t *p = (uint16_t *)row + g_gpu.clip_x;
            for (x = 0; x < g_gpu.clip_w; x++)
                p[x] = v;
        }
    }

    /* Prove the pixel path end to end, independent of whether the title has
     * given us any geometry yet.
     *
     * "Nothing on screen" has three very different causes -- the surface
     * address or pitch is wrong, the rasteriser is broken, or the title's
     * vertex buffers are empty -- and they are indistinguishable from a black
     * window. RECOMP_RASTER_TEST draws one known triangle into the surface
     * just cleared, so a visible triangle rules out the first two and leaves
     * only the third. On Wreckless it is the third: attribute 0 decodes
     * correctly (float, size 2, stride 16) and the buffer it points at stays
     * zero.
     *
     * ponytail: bring-up aid, not a feature. It costs one branch per clear. */
    static int raster_test = -1;
    if (raster_test < 0)
        raster_test = getenv("RECOMP_RASTER_TEST") != NULL;
    if (raster_test) {
        static int announced;
        /* Every clear, not once: the title clears each frame and double-buffers,
         * so a triangle drawn a single time is erased before anyone sees it. */
        if (g_gpu.clip_w && g_gpu.clip_h) {
            float a[2], b[2], c[2];
            a[0] = g_gpu.clip_w * 0.5f; a[1] = g_gpu.clip_h * 0.15f;
            b[0] = g_gpu.clip_w * 0.85f; b[1] = g_gpu.clip_h * 0.85f;
            c[0] = g_gpu.clip_w * 0.15f; c[1] = g_gpu.clip_h * 0.85f;
            raster_triangle(a, b, c, 0xFFFF00FFu, NULL);  /* magenta: never a clear colour */
            if (announced++ == 0)
            xbox_HostLog("  [GPU] raster self-test: triangle (%.0f,%.0f)"
                         " (%.0f,%.0f) (%.0f,%.0f) into 0x%08X %ubpp\n",
                         a[0], a[1], b[0], b[1], c[0], c[1],
                         g_gpu.color_offset, nv2a_surface_bpp());
        }
    }
}

/* The software back end's draw, from the executor's state. */
static void soft_draw(const Nv2aRawBatch *b)
{
    uint32_t i;
    uint32_t before = g_gpu.tris_drawn;

    (void)b;
    if (g_gpu.idx_count < 3)
        return;
    if (nv2a_batch_uses_program() || nv2a_batch_is_ffp()) {
        raster_batch_program();
        return;
    }
    if (!batch_is_screen_space()) {
        g_gpu.batches_untransformed++;
        return;
    }

    /* Count why, once per batch: the texture stage cannot change inside one. */
    {
        const VertexAttr *tc = nv2a_texcoord_attr();

        if (!(tc->offset && tc->stride))
            g_gpu.batches_no_uv++;
        else if (!g_gpu.texs[0].valid)
            g_gpu.batches_no_tex++;
        else {
            g_gpu.batches_textured++;
            note_texture_use();
        }
    }

    switch (g_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < g_gpu.idx_count; i += 3)
            raster_indexed(g_gpu.idx[i], g_gpu.idx[i+1], g_gpu.idx[i+2],
                           vertex_color(g_gpu.idx[i]));
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < g_gpu.idx_count; i++) {
            if ((i & 1) && strip_alt_winding())
                raster_indexed(g_gpu.idx[i+1], g_gpu.idx[i], g_gpu.idx[i+2],
                               vertex_color(g_gpu.idx[i]));
            else
                raster_indexed(g_gpu.idx[i], g_gpu.idx[i+1], g_gpu.idx[i+2],
                               vertex_color(g_gpu.idx[i]));
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < g_gpu.idx_count; i++)
            raster_indexed(g_gpu.idx[0], g_gpu.idx[i], g_gpu.idx[i+1],
                           vertex_color(g_gpu.idx[0]));
        break;
    case NV_PRIM_QUADS:
        /* Independent quads, four vertices each. A batch of eight is two
         * quads, not one six-triangle fan around the first vertex; with
         * exactly four the two agreed, which is why sharing the fan arm
         * looked right. */
        for (i = 0; i + 3 < g_gpu.idx_count; i += 4) {
            raster_indexed(g_gpu.idx[i], g_gpu.idx[i+1], g_gpu.idx[i+2],
                           vertex_color(g_gpu.idx[i]));
            raster_indexed(g_gpu.idx[i], g_gpu.idx[i+2], g_gpu.idx[i+3],
                           vertex_color(g_gpu.idx[i]));
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        /* Each vertex pair past the first closes another quad against the
         * pair before it. */
        for (i = 0; i + 3 < g_gpu.idx_count; i += 2) {
            raster_indexed(g_gpu.idx[i], g_gpu.idx[i+1], g_gpu.idx[i+3],
                           vertex_color(g_gpu.idx[i]));
            raster_indexed(g_gpu.idx[i], g_gpu.idx[i+3], g_gpu.idx[i+2],
                           vertex_color(g_gpu.idx[i]));
        }
        break;
    default:
        break;                             /* points and lines: not yet */
    }

    if (g_gpu.tris_drawn && (g_gpu.tris_drawn % 500) == 0)
        xbox_HostLog("  [GPU] %u triangles rasterised\n", g_gpu.tris_drawn);

    /* Capture the surface while the geometry is still on it.
     *
     * The periodic report dumps too, but a title clears every frame and draws
     * in only some of them, so a report almost always lands on a surface that
     * was wiped a moment ago -- which reads as "nothing was drawn" when the
     * triangles went down correctly just before it. A few frames that actually
     * contain geometry are worth more than any number of clears. */
    if (g_gpu.tris_drawn != before && s_drawn_dumps < FB_DUMP_AFTER_DRAW
        && !g_flip_dumping) {
        s_drawn_dumps++;
        nv2a_dump_surface_bmp();
    }
}

/* The software back end's 2D copy, in guest memory. */
static void soft_blit(const Nv2aBlit *b)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint8_t *s = mem + b->src, *d = mem + b->dst;
    uint32_t y;
    static int said;

    if (!said++)
        xbox_HostLog("[PB] image blit: first copy, %u rows of %u bytes, 0x%08X to"
                     " 0x%08X%c", b->h, b->row, b->src, b->dst, 10);
    /* Bottom up when the destination starts later in the same memory,
     * so an overlapping copy reads each row before it is written. */
    if (d > s)
        for (y = b->h; y-- > 0; )
            memmove(d + (size_t)y * b->dpitch, s + (size_t)y * b->spitch, b->row);
    else
        for (y = 0; y < b->h; y++)
            memmove(d + (size_t)y * b->dpitch, s + (size_t)y * b->spitch, b->row);
}

/* It draws into guest memory, so nothing waits to be shown, written back or
 * forgotten, and the executor's own pixel count is the whole answer. */
static void soft_flip(const Nv2aPresent *p) { (void)p; }
static void soft_sync(uint32_t va, uint64_t bytes) { (void)va; (void)bytes; }
static void soft_memory_freed(uint32_t va, uint32_t bytes) { (void)va; (void)bytes; }
static int soft_report(const Nv2aReport *r) { (void)r; return 0; }
static void soft_nothing(void) { }
static const Nv2aBackend s_soft = {
    soft_draw, soft_clear, soft_blit, soft_flip, soft_sync, soft_memory_freed,
    soft_nothing, soft_report, soft_nothing, soft_nothing, 1
};

const Nv2aBackend *nv2a_backend_software(void) { return &s_soft; }
