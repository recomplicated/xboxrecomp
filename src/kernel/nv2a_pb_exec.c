/**
 * Execute the parts of the title's pushbuffer that produce visible pixels.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; without
 * something consuming them the framebuffer stays whatever it was, which is how
 * a fully booted title renders a black screen. This walks the same command
 * stream nv2a_pb_walk.c surveys and carries out the subset that decides what is
 * on screen: which surface is being drawn into, and clearing it.
 *
 * What draws is a back end (nv2a_backend.h): each batch, clear and copy is
 * handed to the one registered. Nothing here depends on which it is.
 *
 * What this does not handle is listed under RECOMP_BRINGUP, so what remains
 * is a list rather than a guess.
 *
 * Enabled with RECOMP_PB_EXEC. RECOMP_FB_DUMP=<prefix> writes the surface to
 * <prefix>NNN.bmp, so the result can be looked at without a display.
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel.h"   /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "xbox_memory_layout.h"
#include "nv2a_flip_counters.h"
#include "nv2a_perf.h"
#include "nv2a_late.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include "platform/host_log.h"
/* The swizzle decoder the D3D8 layer already uses -- one implementation of
 * Morton order, not a second one that can disagree with it. */
#include "../d3d/d3d8_swizzle.h"
#include "nv2a_vsh_interp.h"
#include "nv2a_exec_private.h"
#include "platform/bringup.h"
#include "nv2a_capture.h"
#include "../video/host_window.h"   /* HostFrame */

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;

/* Would writing this surface land on the title's own image?
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset within the colour DMA object,
 * not a guest virtual address, and this executor has always used it as one.
 * That is harmless while the two happen to agree and catastrophic when they do
 * not: the Xbox Dashboard names surface 0x00088000 at 1280x960x4, so clearing
 * it wrote 4.9 MB of opaque black from 0x00088000 to 0x00538000 -- straight
 * over its own code, its D3D context at 0x000BBFC0 and the register-block
 * pointer at 0x000BE2C4. The symptom was a title that submitted one perfect
 * frame and then spun forever in a pushbuffer-full loop, three layers away,
 * with every D3D global reading 0xFF000000: the clear colour.
 *
 * So refuse, and say so. Getting the address right needs the DMA object base
 * this ignores (NV097_SET_CONTEXT_DMA_COLOR); until that exists, writing
 * nothing is strictly better than writing over the guest, and a title that
 * cannot draw is easier to debug than one that has been overwritten.
 */

int nv2a_surface_hits_image(uint32_t base, uint32_t bytes)
{
    if (!bytes)
        return 0;
    /* The thread stacks sit just above the image. No surface lives there, so
     * a DMA offset that reads as a VA in that range is just as wrong as one
     * that lands on the image. */
    if (base < XBOX_HEAP_BASE && (uint64_t)base + bytes > XBOX_STACK_BASE)
        return 1;
    /* And anything that is not guest memory at all: a clear wrote to
     * 0xC532311B, an offset that names no memory the guest owns. */
    if (!nv2a_guest_span_ok(base, bytes))
        return 1;
    if (!g_xbox_image_hi)
        return 0;
    return base < g_xbox_image_hi && base + bytes > g_xbox_image_lo;
}

int nv2a_guest_writable(uint32_t va, uint64_t bytes)
{
    return bytes <= 0xFFFFFFFFu && !nv2a_surface_hits_image(va, (uint32_t)bytes);
}

/* Where a DMA-object offset actually lives.
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset inside the colour DMA object,
 * and for a framebuffer that object covers physical memory -- so the offset
 * is a physical address, not a guest VA. Memory model 2 gives every page a
 * physical number of its own, so the number names the page
 * (xbox_mem2_phys_to_guest): a framebuffer from MmAllocateContiguousMemory is
 * in the window at XBOX_CONTIG_BASE + P, the same bytes the title's own
 * writes reach. Without a layout (tests) the offset is used as it is.
 */
static uint32_t dma_resolve_offset(uint32_t offset)
{
    uint32_t va;

    if (xbox_mem2_phys_to_guest(offset, &va))
        return va;
    return offset;
}

/* Who is saving what the GPU is asked to do (nv2a_capture.h), if anyone. */
static const Nv2aCaptureHooks *s_capture;
static uint8_t s_reg_set[0x2000 / 4];

void nv2a_pb_exec_set_capture(const Nv2aCaptureHooks *hooks)
{
    s_capture = hooks;
}

/* Whether it wants every batch and word now. */
static int capturing(void)
{
    return s_capture && (!s_capture->only_saved || s_capture->saving());
}

void nv2a_pb_exec_state(const uint32_t **reg, const uint8_t **set, const float (**attrs)[4])
{
    *reg = g_gpu_reg;
    *set = s_reg_set;
    *attrs = (const float (*)[4])g_gpu.imm_attr;
}

uint32_t nv2a_dma_resolve(uint32_t offset)
{
    uint32_t va = dma_resolve_offset(offset);

    if (s_capture)
        s_capture->resolved(offset, va);
    return va;
}

int nv2a_surface_write_refused(uint32_t base, uint32_t bytes, const char *what)
{
    static int said;

    if (!nv2a_surface_hits_image(base, bytes))
        return 0;
    if (!said) {
        said = 1;
        xbox_HostLog("  [GPU] REFUSING to %s surface 0x%08X..0x%08X: that overlaps "
                     "the loaded image (0x%08X..0x%08X), a thread stack, or is "
                     "outside guest memory.\n"
                     "  [GPU]   SET_SURFACE_COLOR_OFFSET is a DMA-object offset, not "
                     "a guest VA, and this executor treats it as one. Writing here "
                     "would destroy the title's own code and globals.\n",
                     what, base, base + bytes, g_xbox_image_lo, g_xbox_image_hi);
    }
    return 1;
}

/* NV097 methods this executor acts on. */
/* Blending. The pair this title programs, read from its own pushbuffer
 * rather than guessed: BLEND_ENABLE written 1168 times and left on,
 * SFACTOR 0x0302 (SRC_ALPHA) and DFACTOR 0x0303 (ONE_MINUS_SRC_ALPHA).
 * ALPHA_TEST_ENABLE is written 390 times and left at zero, so this is
 * blending and not an alpha test. */
#define NV097_SET_BLEND_ENABLE            0x0304
#define NV097_SET_BLEND_FUNC_SFACTOR      0x0344
#define NV097_SET_BLEND_FUNC_DFACTOR      0x0348
#define NV_BLEND_SRC_ALPHA                0x0302
#define NV_BLEND_ONE_MINUS_SRC_ALPHA      0x0303
#define NV097_SET_BLEND_COLOR             0x034C
#define NV097_SET_BLEND_EQUATION          0x0350

#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200
#define NV097_SET_SURFACE_CLIP_VERTICAL   0x0204
#define NV097_SET_SURFACE_FORMAT          0x0208
#define NV097_SET_SURFACE_PITCH           0x020C
#define NV097_SET_SURFACE_COLOR_OFFSET    0x0210
#define NV097_SET_COLOR_CLEAR_VALUE       0x1D90
#define NV097_CLEAR_SURFACE               0x1D94
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720   /* +i*4, 16 attributes */
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760   /* +i*4 */
#define NV097_SET_BEGIN_END               0x17FC
#define NV097_SET_TEXTURE_OFFSET          0x1B00   /* +i*0x40 */
#define NV097_SET_TEXTURE_FORMAT          0x1B04
#define NV097_SET_TEXTURE_PALETTE         0x1B20   /* offset | size<<2 | dma */
#define NV097_SET_TEXTURE_ADDRESS         0x1B08
#define NV097_SET_TEXTURE_CONTROL1        0x1B10
#define NV097_SET_TEXTURE_IMAGE_RECT      0x1B1C

/* The 2D classes' methods this executor acts on. */
#define NV_CONTEXT_SURFACES_2D                           0x0062
#define NV062_SET_CONTEXT_DMA_IMAGE_SOURCE                 0x00000184
#define NV062_SET_CONTEXT_DMA_IMAGE_DESTIN                 0x00000188
#define NV062_SET_COLOR_FORMAT                             0x00000300
#define NV062_SET_COLOR_FORMAT_LE_Y8                    0x01
#define NV062_SET_COLOR_FORMAT_LE_R5G6B5                0x04
#define NV062_SET_COLOR_FORMAT_LE_X8R8G8B8_Z8R8G8B8     0x06
#define NV062_SET_COLOR_FORMAT_LE_X8R8G8B8              0x07
#define NV062_SET_COLOR_FORMAT_LE_A8R8G8B8              0x0A
#define NV062_SET_COLOR_FORMAT_LE_Y32                   0x0B
#define NV062_SET_PITCH                                    0x00000304
#define NV062_SET_OFFSET_SOURCE                            0x00000308
#define NV062_SET_OFFSET_DESTIN                            0x0000030C
#define NV_IMAGE_BLIT                                    0x009F
#define NV09F_SET_OPERATION                                0x000002FC
#define NV09F_SET_OPERATION_SRCCOPY                        3
#define NV09F_CONTROL_POINT_IN                             0x00000300
#define NV09F_CONTROL_POINT_OUT                            0x00000304
#define NV09F_SIZE                                         0x00000308
/* The buffer flip. A title double-buffers by telling the GPU which buffer
 * the CRTC reads and which it draws into, advancing the write index and
 * then stalling until the flip has happened. Ignoring these means the
 * stall never clears: Half-Life 2's loader submits its initialisation,
 * asks for a flip, and waits for it in a loop that makes no kernel calls
 * and burns no dispatch, which reads as a hang with no cause.
 *
 * FLIP_STALL waits while the flip indices are equal, until the title's
 * vblank interrupt completes a flip (nv2a_flip_counters.h). The swap's
 * interval is the title's own: it reads it from the NO_OPERATION D3D pushes
 * before the flip, software method 1. */
#define NV097_NO_OPERATION                0x0100
#define NV097_ARRAY_ELEMENT16             0x1800
/* Draw a run of vertices straight out of the arrays, with no index list:
 * bits 0..23 are the first vertex, bits 24..31 the count minus one. It may
 * appear several times inside one BEGIN_END to draw a longer run. */
#define NV097_DRAW_ARRAYS                 0x1810
#define NV097_INLINE_ARRAY                0x1818
/* Immediate-mode vertices. SET_VERTEX3F/4F carry the position, and writing
 * its last component completes a vertex using whatever the SET_VERTEX_DATA*
 * registers currently hold for the other attributes. This is how Half-Life
 * 2's Xbox loader and the game's own 2D drawing submit every quad -- neither
 * uses INLINE_ARRAY -- so without these the executor saw SET_BEGIN_END pairs
 * with nothing attached and reported `draws 0` while a million and a half
 * textured quads a minute went past it. */
#define NV097_SET_VERTEX3F                0x1500   /* +0..0x08, 3 floats */
#define NV097_SET_VERTEX4F                0x1518   /* +0..0x0C, 4 floats */
#define NV097_SET_VERTEX_DATA2F_M         0x1880   /* + attr*8,  2 floats */
#define NV097_SET_VERTEX_DATA4F_M         0x1A00   /* + attr*16, 4 floats */
#define NV097_SET_VERTEX_DATA4UB          0x1940   /* + attr*4,  4 x u8 */
#define NV097_SET_VERTEX_DATA2S           0x1900   /* + attr*4,  2 x s16 */
#define NV097_SET_NORMAL3F                0x1530   /* +0..0x08, attribute 2's x, y, z */
#define NV097_SET_VERTEX_DATA4S_M         0x1980   /* + attr*8,  4 x s16 */

Nv2aExec g_gpu;
uint32_t g_gpu_reg[0x2000 / 4];

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE lands; see nv2a_backend.h. */
static uint32_t s_sem_va;
void nv2a_pb_set_semaphore_target(uint32_t guest_va) { s_sem_va = guest_va; }
int nv2a_pb_progress_word(uint32_t addr) { return s_sem_va && addr == s_sem_va; }

/* RECOMP_BRINGUP: the methods nothing here handles, in the order they were
 * first seen. Slot + 1 of each in s_unhandled: some come millions of times a
 * second, so no search. */
#define PB_EXEC_MAX_UNHANDLED 2048
typedef struct { uint32_t subch, method, count, last_param; } PbUnhandled;
static PbUnhandled s_unhandled[PB_EXEC_MAX_UNHANDLED];
static uint16_t s_unhandled_slot[8][0x2000 / 4];
static int s_unhandled_count;

static void note_unhandled(uint32_t subch, uint32_t method, uint32_t param)
{
    uint16_t *slot = &s_unhandled_slot[subch & 7u][(method & 0x1FFC) / 4];
    PbUnhandled *u;

    if (!xbox_BringupMs())
        return;
    if (!*slot) {
        if (s_unhandled_count == PB_EXEC_MAX_UNHANDLED)
            return;
        *slot = (uint16_t)++s_unhandled_count;
        u = &s_unhandled[*slot - 1];
        u->subch = subch;
        u->method = method;
    }
    u = &s_unhandled[*slot - 1];
    u->count++;
    u->last_param = param;
}

#define NV_TEX_FIRST 0x1B00
#define NV_TEX_LAST  0x1BFC

/* A pitch is a linear texture's property. A swizzled one has no rows and
 * so no pitch, and requiring one here refused every swizzled texture --
 * which is nearly all of them, since swizzled is the Xbox default. That
 * left the title's own textures unsampled and every textured quad drawn in
 * flat vertex colour. */
static void tex_update_valid(Texture *t)
{
    t->valid = t->offset && t->width && t->height
            && (tex_size_from_format(t->color) || t->pitch);
}

/* A batch ran into NV_MAX_INDICES or NV_MAX_INLINE, this executor's limits,
 * not the hardware's: what came after is not drawn. Said for the first few. */
static void batch_cut_report(void)
{
    static unsigned said;

    if (said >= 8)
        return;
    said++;
    xbox_HostLog("[GPU] batch cut at the executor's limit: primitive %u, "
                 "%u indices, %u inline dwords, %u immediate vertices%c",
                 g_gpu.prim, g_gpu.idx_count, g_gpu.inline_count, g_gpu.imm_count, 10);
}

/* Is [addr, addr + bytes) inside memory the guest owns (xbox_GuestMapped)?
 * The index of a vertex comes from the title's pushbuffer, 32 bits of it, so
 * after a desync it can be anything; this is the one place every vertex read
 * passes through. */
int nv2a_guest_span_ok(uint64_t addr, uint32_t bytes)
{
    return addr <= 0xFFFFFFFFu && xbox_GuestMapped((uint32_t)addr, bytes);
}

void nv2a_note_drawn(void)
{
    uint32_t i;

    if (g_gpu.drawn_stale)
        g_gpu.frame_surfs = 0;
    for (i = 0; i < g_gpu.frame_surfs; i++)
        if (g_gpu.frame_surf[i].offset == g_gpu.color_offset)
            break;
    if (i < NV_FRAME_SURFACES
        && (i == g_gpu.frame_surfs
            || g_gpu.clip_w * g_gpu.clip_h
               > g_gpu.frame_surf[i].w * g_gpu.frame_surf[i].h)) {
        g_gpu.frame_surf[i].offset = g_gpu.color_offset;
        g_gpu.frame_surf[i].pitch = g_gpu.pitch;
        g_gpu.frame_surf[i].bpp = nv2a_surface_bpp();
        g_gpu.frame_surf[i].format = g_gpu.format & 0xF;
        g_gpu.frame_surf[i].x = g_gpu.clip_x; g_gpu.frame_surf[i].y = g_gpu.clip_y;
        g_gpu.frame_surf[i].w = g_gpu.clip_w; g_gpu.frame_surf[i].h = g_gpu.clip_h;
        if (i == g_gpu.frame_surfs)
            g_gpu.frame_surfs++;
    }

    if (!g_gpu.drawn_stale && g_gpu.drawn_offset
        && g_gpu.clip_w * g_gpu.clip_h < g_gpu.drawn_w * g_gpu.drawn_h)
        return;
    g_gpu.drawn_stale = 0;
    g_gpu.drawn_offset = g_gpu.color_offset;
    g_gpu.drawn_pitch = g_gpu.pitch;
    g_gpu.drawn_bpp = nv2a_surface_bpp();
    g_gpu.drawn_format = g_gpu.format & 0xF;
    g_gpu.drawn_x = g_gpu.clip_x; g_gpu.drawn_y = g_gpu.clip_y;
    g_gpu.drawn_w = g_gpu.clip_w; g_gpu.drawn_h = g_gpu.clip_h;
}

/* At a flip: the surface to present. D3D's swap method carries the address
 * of the frame buffer it flips to; when this frame drew into that one, it is
 * the picture, whatever larger target was also drawn. Otherwise (no swap
 * method, or its buffer not drawn into) the largest surface drawn stands. */
static void flip_pick_drawn(void)
{
    uint32_t i;

    if (!g_gpu.swap_named)
        return;
    g_gpu.swap_named = 0;
    if (g_gpu.drawn_stale)                      /* nothing drawn this frame */
        return;
    for (i = 0; i < g_gpu.frame_surfs; i++) {
        if ((g_gpu.frame_surf[i].offset & 0x07FFFFF0u) != g_gpu.swap_fb)
            continue;
        g_gpu.drawn_offset = g_gpu.frame_surf[i].offset;
        g_gpu.drawn_pitch = g_gpu.frame_surf[i].pitch;
        g_gpu.drawn_bpp = g_gpu.frame_surf[i].bpp;
        g_gpu.drawn_format = g_gpu.frame_surf[i].format;
        g_gpu.drawn_x = g_gpu.frame_surf[i].x; g_gpu.drawn_y = g_gpu.frame_surf[i].y;
        g_gpu.drawn_w = g_gpu.frame_surf[i].w; g_gpu.drawn_h = g_gpu.frame_surf[i].h;
        return;
    }
}

uint32_t nv2a_surface_bpp(void)
{
    /* The surface format says it outright (NV097_SET_SURFACE_FORMAT_COLOR).
     * Deriving it from pitch / clip width -- the only way before -- is right
     * only while the clip spans the whole surface: Burnout 3 narrows the clip
     * to a 250-pixel window to draw its option values, 2560 / 250 came out as
     * 10 bytes a pixel, and every such text quad was refused. */
    switch (g_gpu.format & 0xF) {
    case 0x1: case 0x2: case 0x3: case 0xA:
        return 2;
    case 0x4: case 0x5: case 0x6: case 0x7: case 0x8:
        return 4;
    case 0x9:
        return 1;
    default:
        break;
    }
    /* The pitch and the clip width together give the pixel size, which is more
     * reliable than decoding the format field: the format's colour code is
     * only meaningful alongside a type the title also sets, while the pitch is
     * always exactly how many bytes a row occupies. */
    if (!g_gpu.clip_w)
        return 0;
    return g_gpu.pitch / g_gpu.clip_w;
}

/* Write the current surface out as a 24-bit BMP.
 *
 * A framebuffer window needs someone watching it. A file does not, which makes
 * this the only way to check what a title actually rendered on a machine you
 * are not sitting at -- and the only way to put a picture in a bug report.
 *
 * ponytail: bottom-up 24bpp BMP, no palette, no compression. That is the one
 * format every viewer reads and it is 30 lines; PNG would need a dependency.
 */
/* Set while RECOMP_FB_DUMP_FLIPS is dumping every flip: the report and
 * after-draw dumps stand down then, or they would put duplicate frames into
 * the sequence. */
int g_flip_dumping;

/* ---- The back end (nv2a_backend.h) -------------------------------------- */

/* No back end: the state is followed, and nothing is drawn. */
static void none_said(void)
{
    static int said;

    if (!said++)
        xbox_HostLog("[PB] no back end is registered: nothing is drawn\n");
}

static void none_draw(const Nv2aRawBatch *b) { (void)b; none_said(); }
static void none_clear(const Nv2aTarget *t, const Nv2aRenderState *rs,
                       const Nv2aRawClear *c)
{
    (void)t; (void)rs; (void)c;
    none_said();
}
static void none_blit(const Nv2aBlit *b) { (void)b; none_said(); }
static void none_flip(const Nv2aPresent *p) { (void)p; }
static void none_range(uint32_t va, uint64_t bytes) { (void)va; (void)bytes; }
static void none_freed(uint32_t va, uint32_t bytes) { (void)va; (void)bytes; }
static int none_report(const Nv2aReport *r) { (void)r; return 0; }
static void none_nothing(void) { }
static const Nv2aBackend s_none = {
    none_draw, none_clear, none_blit, none_flip, none_range, none_freed,
    none_nothing, none_report, none_nothing, none_nothing, 0
};
const Nv2aBackend *nv2a_backend_none(void) { return &s_none; }

/* The one in use. */
static const Nv2aBackend *volatile s_be = &s_none;

void nv2a_dump_surface_bmp(void)
{
    const char *prefix = getenv("RECOMP_FB_DUMP");
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int drawn = g_gpu.drawn_offset != 0;
    uint32_t offset = drawn ? g_gpu.drawn_offset : g_gpu.color_offset;
    uint32_t pitch = drawn ? g_gpu.drawn_pitch : g_gpu.pitch;
    uint32_t cx = drawn ? g_gpu.drawn_x : g_gpu.clip_x;
    uint32_t cy = drawn ? g_gpu.drawn_y : g_gpu.clip_y;
    static int seq;
    char path[512];
    uint32_t w = drawn ? g_gpu.drawn_w : g_gpu.clip_w;
    uint32_t h = drawn ? g_gpu.drawn_h : g_gpu.clip_h, y, x;
    uint32_t bpp = drawn ? g_gpu.drawn_bpp : nv2a_surface_bpp();
    uint32_t format = drawn ? g_gpu.drawn_format : g_gpu.format & 0xF;
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    FILE *f;

    if (!prefix || !w || !h || (bpp != 2 && bpp != 4) || !offset)
        return;
    s_be->sync(nv2a_dma_resolve(offset), (uint64_t)(cy + h) * pitch);

    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq++);
    f = fopen(path, "wb");
    if (!f)
        return;

    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54;
    hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1;
    hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    /* BMP rows run bottom-up. */
    for (y = h; y-- > 0; ) {
        const uint8_t *row = mem + nv2a_dma_resolve(offset)
                           + (size_t)(cy + y) * pitch;
        for (x = 0; x < w; x++) {
            uint8_t bgr[3];
            if (bpp == 4) {
                uint32_t v = ((const uint32_t *)row)[cx + x];
                bgr[0] = (uint8_t)(v);
                bgr[1] = (uint8_t)(v >> 8);
                bgr[2] = (uint8_t)(v >> 16);
            } else {
                uint32_t v = unpack16(((const uint16_t *)row)[cx + x], format);
                bgr[0] = (uint8_t)(v);
                bgr[1] = (uint8_t)(v >> 8);
                bgr[2] = (uint8_t)(v >> 16);
            }
            fwrite(bgr, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    if (seq == 1)
        xbox_HostLog("  [GPU] framebuffer dump: %s (%ux%u from 0x%08X %ubpp)\n",
                     path, w, h, g_gpu.color_offset, bpp);
}

/* The surface rectangle in real pixels.
 *
 * SET_SURFACE_CLIP_* is in logical pixels; with anti-aliasing on, the surface
 * is larger by the AA factor in SET_SURFACE_FORMAT bits 12-15 (0 = 1x1,
 * 1 = 2x1 "center corner 2", 2 = 2x2 "square offset 4"), and so are the
 * coordinates a vertex program or the composite matrix produces. X-Men
 * Legends renders its 640x480 menu into a 1280x960 surface (pitch 5120),
 * which read as an 8-bytes-per-pixel surface and drew nothing until this was
 * applied. */
static void surface_apply_clip(void)
{
    uint32_t aa = (g_gpu.format >> 12) & 0xF;
    uint32_t sx = aa ? 2 : 1, sy = aa == 2 ? 2 : 1;

    g_gpu.aa_sx = (float)sx;
    g_gpu.aa_sy = (float)sy;

    g_gpu.clip_x = (g_gpu.clip_raw_h & 0xFFFF) * sx;
    g_gpu.clip_w = ((g_gpu.clip_raw_h >> 16) & 0xFFFF) * sx;
    g_gpu.clip_y = (g_gpu.clip_raw_v & 0xFFFF) * sy;
    g_gpu.clip_h = ((g_gpu.clip_raw_v >> 16) & 0xFFFF) * sy;
}

/* ---- Registering a back end (nv2a_backend.h) ---------------------------- */

static int s_report_taken;              /* since it was last told of idling */

void nv2a_pb_exec_sync_drawn(void) { s_be->sync(0, 0x100000000ull); }

void nv2a_backend_register(const Nv2aBackend *backend)
{
    s_be = backend;
    s_report_taken = 0;
}

/* A time, the count, and 0 for "done", last: the title polls it. */
void nv2a_batch_report(void *to, uint64_t time, uint32_t pixels)
{
    uint8_t *p = (uint8_t *)to;

    memcpy(p, &time, 8);
    memcpy(p + 8, &pixels, 4);
#if defined(_WIN32)
    InterlockedExchange((volatile LONG *)(p + 12), 0);
#else
    __atomic_store_n((uint32_t *)(p + 12), 0u, __ATOMIC_RELEASE);
#endif
}

/* RECOMP_NV2A_REPORT_QUIET_US=<us>: the back end is told of a taken report
 * once the walk has had nothing new for that long, when the title may be
 * waiting for its answer, not each time the walk catches up. Unset: 25 us;
 * 0: at once. (docs/technical/nv2a-vulkan-submits.md, part 2.) */
#define REPORT_QUIET_US_DEFAULT 25
static int64_t s_report_quiet_ns = -1;
static uint64_t s_caught_up_ns;

static int64_t report_quiet_ns(void)
{
    if (s_report_quiet_ns < 0) {
        const char *e = getenv("RECOMP_NV2A_REPORT_QUIET_US");
        int64_t us = e ? atoll(e) : REPORT_QUIET_US_DEFAULT;

        s_report_quiet_ns = us > 0 ? us * 1000 : 0;
    }
    return s_report_quiet_ns;
}

static void report_idle(void)
{
    s_report_taken = 0;
    s_be->idle();
}

/* From the thread that walks the pushbuffer, once it has walked all of it. */
void nv2a_pb_exec_idle(void)
{
    if (!s_report_taken)
        return;
    if (report_quiet_ns()) {
        s_caught_up_ns = xbox_HostNowNs();
        return;
    }
    report_idle();
}

/* From the same thread, on each pass that found nothing new to walk. */
void nv2a_pb_exec_idle_poll(void)
{
    s_be->poll();
    if (s_report_taken && report_quiet_ns()
            && xbox_HostNowNs() - s_caught_up_ns >= (uint64_t)report_quiet_ns())
        report_idle();
}

/* From the allocator, on the thread that freed the block. */
void nv2a_pb_exec_memory_freed(uint32_t va, uint32_t bytes)
{
    s_be->memory_freed(va, bytes);
}

/* Render state in the NV2A's own values, gathered from what the executor
 * tracks and from the register mirror for what it does not (culling, the
 * depth range). */
static void current_render_state(Nv2aRenderState *r)
{
    r->blend_enable      = g_gpu.blend_enable;
    r->blend_src         = g_gpu.blend_sfactor;
    r->blend_dst         = g_gpu.blend_dfactor;
    r->blend_eq          = g_gpu.blend_equation;
    r->blend_color       = g_gpu.blend_color;
    r->alpha_test_enable = g_gpu.alpha_test;
    r->alpha_func        = g_gpu.alpha_func;
    r->alpha_ref         = g_gpu.alpha_ref;
    r->depth_test_enable = g_gpu.depth_test;
    r->depth_func        = g_gpu.depth_func;
    r->depth_write       = g_gpu.depth_mask;
    r->color_mask        = g_gpu.color_mask;
    r->cull_enable       = g_gpu_reg[0x0308 / 4];        /* SET_CULL_FACE_ENABLE */
    r->cull_face         = g_gpu_reg[0x039C / 4];        /* SET_CULL_FACE */
    r->front_face        = g_gpu_reg[0x03A0 / 4];        /* SET_FRONT_FACE */
    r->zeta_va           = g_gpu.zeta_offset ? nv2a_dma_resolve(g_gpu.zeta_offset) : 0;
    r->depth_min         = reg_f(0x0394);            /* SET_CLIP_MIN */
    r->depth_max         = reg_f(0x0398);            /* SET_CLIP_MAX */
    r->stencil_enable    = g_gpu_reg[0x032C / 4];        /* SET_STENCIL_TEST_ENABLE */
    r->stencil_write_mask = g_gpu_reg[0x0360 / 4];       /* SET_STENCIL_MASK */
    r->stencil_func      = g_gpu_reg[0x0364 / 4];        /* SET_STENCIL_FUNC */
    r->stencil_ref       = g_gpu_reg[0x0368 / 4];        /* SET_STENCIL_FUNC_REF */
    r->stencil_func_mask = g_gpu_reg[0x036C / 4];        /* SET_STENCIL_FUNC_MASK */
    r->stencil_fail      = g_gpu_reg[0x0370 / 4];        /* SET_STENCIL_OP_FAIL */
    r->stencil_zfail     = g_gpu_reg[0x0374 / 4];        /* SET_STENCIL_OP_ZFAIL */
    r->stencil_zpass     = g_gpu_reg[0x0378 / 4];        /* SET_STENCIL_OP_ZPASS */
}

static void current_target(Nv2aTarget *t)
{
    memset(t, 0, sizeof *t);
    t->color_va        = g_gpu.color_offset ? nv2a_dma_resolve(g_gpu.color_offset) : 0;
    t->zeta_va         = g_gpu.zeta_offset ? nv2a_dma_resolve(g_gpu.zeta_offset) : 0;
    t->color_pitch     = g_gpu.pitch;
    t->zeta_pitch      = g_gpu_reg[0x020C / 4] >> 16;    /* SET_SURFACE_PITCH */
    t->format          = g_gpu.format;
    t->bytes_per_pixel = nv2a_surface_bpp();
    t->clip_x          = g_gpu.clip_x;
    t->clip_y          = g_gpu.clip_y;
    t->clip_w          = g_gpu.clip_w;
    t->clip_h          = g_gpu.clip_h;
    t->aa_sx           = g_gpu.aa_sx > 1.5f ? 2 : 1;
    t->aa_sy           = g_gpu.aa_sy > 1.5f ? 2 : 1;
}

int g_swz_on;
uint32_t g_swz_mx, g_swz_my;

void nv2a_surface_swizzle_update(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("RECOMP_SWIZZLED_RT");
        enabled = !(e && e[0] == '0');
    }
    g_swz_on = enabled && ((g_gpu.format >> 8) & 0xF) == 2;
    if (g_swz_on)
        xbox_swizzle_masks(1u << ((g_gpu.format >> 16) & 0xF),
                           1u << ((g_gpu.format >> 24) & 0xF),
                           &g_swz_mx, &g_swz_my);
}

/* Rows of the surface per displayed row: 2 with 2x2 anti-aliasing, else 1. */
static uint32_t surface_aa_sy(void)
{
    return g_gpu.aa_sy > 1.5f ? 2 : 1;
}

/* A surface was cleared: the host shows it until the title flips. */
static void show_cleared_surface(void)
{
    HostFrame f;

    memset(&f, 0, sizeof f);
    /* Show the surface actually being drawn into. A title that double-buffers
     * renders into the back buffer, so following AvSetDisplayMode's address
     * would show the one nothing is writing. */
    /* The window has to read where the pixels actually are, which is the
     * resolved address rather than the DMA-object offset. */
    /* Only until the title flips. Following the draw surface on every scan
     * shows the buffer being written right now, half a frame at a time; past
     * the first flip the window is repointed at the finished one instead. */
    if (g_gpu.flips == 0) {
        f.va = nv2a_dma_resolve(g_gpu.color_offset);
        f.pitch = g_gpu.pitch;
        f.aa_sy = surface_aa_sy();
        f.format = g_gpu.format & 0xF;
    }

    /* And open the window, rather than waiting for AvSetDisplayMode to do it.
     *
     * That was the only caller, so a title which draws before setting a display
     * mode -- or never sets one at all -- got no window however much it
     * rendered. The Xbox Dashboard clears a 1280x960 surface at 0x00088000 on
     * its first frame and had not called AvSetDisplayMode by then, so
     * RECOMP_FB_WINDOW=1 was set, the executor knew the address and the pitch,
     * and nothing appeared.
     *
     * Here is the better trigger anyway: this runs when a surface address is
     * known to be real, because a clear just used it. Idempotent and gated on
     * RECOMP_FB_WINDOW, so the cost is one interlocked compare per clear. */
    xbox_HostFrameDrawing(&f);
}

/* After a clear, whichever back end did it. */
static void clear_done(uint32_t flags)
{
    g_gpu.clears++;
    if (!(flags & NV097_CLEAR_COLOR_MASK) || !g_gpu.color_offset
            || !g_gpu.pitch || !g_gpu.clip_h || !nv2a_surface_bpp())
        return;
    /* A colour clear makes this the drawn surface: a frame that only clears
     * and CPU-blits (a Bink video) otherwise flips a stale buffer. Swizzled
     * targets are textures and stay out. */
    nv2a_surface_swizzle_update();
    if (!g_swz_on)
        nv2a_note_drawn();
    show_cleared_surface();
}

/* CLEAR_SURFACE, to the back end. */
static void backend_clear(uint32_t flags)
{
    Nv2aTarget target;
    Nv2aRenderState rs;
    Nv2aRawClear c;
    int part;

    current_target(&target);
    current_render_state(&rs);
    c.flags    = flags;
    c.argb     = g_gpu.clear_color;
    c.zstencil = g_gpu.zstencil_clear;
    c.rect_set = (g_gpu.clear_rect_set & 3) == 3;
    c.rect_h   = g_gpu.clear_rect_h;
    c.rect_v   = g_gpu.clear_rect_v;
    c.regs     = g_gpu_reg;
    part = nv2a_perf_part(NV2A_PERF_DRAWS);
    s_be->clear(&target, &rs, &c);
    nv2a_perf_part(part);
    clear_done(flags);
}

int g_batch_handing_over;

/* A batch and everything it points at that is not kept elsewhere. */
typedef struct {
    Nv2aRawBatch b;
    Nv2aBatchAttr attrs[NV_VERTEX_ATTRS];
    Nv2aBatchTexture textures[4];
    Nv2aRenderState rs;
    Nv2aTarget target;
} RawBatch;

static void fill_raw_batch(RawBatch *r, int inline_data)
{
    uint32_t i;

    memset(&r->b, 0, sizeof r->b);
    for (i = 0; i < NV_VERTEX_ATTRS; i++) {
        r->attrs[i].offset = g_gpu.attr[i].offset;
        r->attrs[i].type   = g_gpu.attr[i].type;
        r->attrs[i].size   = g_gpu.attr[i].size;
        r->attrs[i].stride = g_gpu.attr[i].stride;
        memcpy(r->attrs[i].current, g_gpu.imm_attr[i], sizeof r->attrs[i].current);
    }
    for (i = 0; i < 4; i++) {
        const Texture *t = &g_gpu.texs[i];
        Nv2aBatchTexture *o = &r->textures[i];

        o->t.offset = t->offset;
        o->t.width  = t->width;
        o->t.height = t->height;
        o->t.pitch  = t->pitch;
        o->t.color  = t->color;
        o->t.addr_u = t->addr_u;
        o->t.addr_v = t->addr_v;
        o->t.levels = tex_size_from_format(t->color) ? t->levels : 1;
        o->t.filter = t->filter;
        o->palette      = t->palette;
        o->border       = t->border;
        o->border_color = t->border_color;
        o->cube         = t->cube;
        o->valid        = t->valid;
    }
    current_render_state(&r->rs);
    current_target(&r->target);

    r->b.prim        = g_gpu.prim;
    r->b.indices     = g_gpu.idx;
    r->b.index_count = g_gpu.idx_count;
    r->b.attrs       = r->attrs;
    if (inline_data) {
        r->b.inline_data  = g_gpu.inline_buf;
        r->b.inline_bytes = g_gpu.inline_count * 4;
    }
    r->b.transform = nv2a_batch_transform_kind();
    r->b.program   = nv2a_vsh_program_memory(&r->b.program_start,
                                             &r->b.program_revision);
    r->b.constants = nv2a_vsh_constants(&r->b.constants_revision);
    r->b.textures  = r->textures;
    r->b.combiner  = g_gpu.rc_seen ? &g_gpu.rc : NULL;
    r->b.state     = &r->rs;
    r->b.target    = &r->target;
    r->b.regs      = g_gpu_reg;
}

/* The batch, to the back end. */
static void raster_batch_drawn(void)
{
    const Nv2aBackend *be = s_be;
    RawBatch r;

    fill_raw_batch(&r, g_gpu.inline_active);
    g_batch_handing_over = 1;
    be->draw(&r.b);
    g_batch_handing_over = 0;
    if (!be->reads_executor)
        nv2a_note_drawn();
}

static void raster_batch(void)
{
    int part = nv2a_perf_part(NV2A_PERF_DRAWS);

    raster_batch_drawn();
    nv2a_perf_part(part);
}

static void draw_primitive(void)
{
    if (!g_gpu.prim || !g_gpu.idx_count)
        return;
    g_gpu.draws++;
    raster_batch();
}

/* Draw the vertices the title wrote straight into the pushbuffer.
 *
 * INLINE_ARRAY carries no offsets and no indices: the dwords between BEGIN and
 * END *are* the vertex buffer, packed in attribute order using the same
 * SET_VERTEX_DATA_ARRAY_FORMAT registers an ordinary array would use. So the
 * whole batch is describable as a vertex array whose base happens to be that
 * payload, which means synthesising the layout and handing it to the existing
 * path -- rather than a second copy of the topology and rasterisation code.
 *
 * The title's own attribute table is saved and put back: these offsets and
 * strides are ours, and it has not stopped using its.
 *
 * ponytail: each attribute is padded to a whole dword. That is exact for the
 * float, D3DCOLOR and two- or four-short formats; a packed sub-dword
 * attribute would need the unpadded layout.
 */
static void draw_inline_array(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t off = 0, a, i, vsize, count;

    memcpy(saved, g_gpu.attr, sizeof saved);

    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        if (!g_gpu.attr[a].size)
            continue;
        g_gpu.attr[a].offset = off;
        off += (nv2a_attr_elem_bytes(&g_gpu.attr[a]) + 3u) & ~3u;
    }
    vsize = off;
    if (!vsize)
        goto out;

    count = (g_gpu.inline_count * 4) / vsize;
    if (!count || count > NV_MAX_INDICES)
        goto out;
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (g_gpu.attr[a].size)
            g_gpu.attr[a].stride = vsize;

    for (i = 0; i < count; i++)
        g_gpu.idx[i] = i;
    g_gpu.idx_count = count;

    g_gpu.inline_active = 1;
    draw_primitive();
    nv2a_keep_last_values();
    g_gpu.inline_active = 0;

out:
    memcpy(g_gpu.attr, saved, sizeof saved);
    g_gpu.idx_count = 0;
}

/* Draw the vertices SET_VERTEX3F/4F completed.
 *
 * Same trick as draw_inline_array: rather than a second copy of the topology
 * and rasterisation code, describe what was accumulated as an ordinary vertex
 * array and hand it to the existing path. The layout is ours and fixed, so
 * the attribute table is written out here rather than derived from the
 * title's format registers.
 *
 * The title's own table is saved and put back -- it has not stopped using it.
 *
 * ponytail: position, diffuse and texcoord0 only. That is what a 2D quad
 * carries and what this rasteriser samples; a second texcoord set or a normal
 * would need the D3D11 translator, not more slots here.
 */
static void draw_immediate(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t i, at;

    if (!g_gpu.imm_count)
        return;

    memcpy(saved, g_gpu.attr, sizeof saved);
    memset(g_gpu.attr, 0, sizeof g_gpu.attr);
    /* Offsets are byte offsets into inline_buf here, not guest addresses --
     * nv2a_fetch_attr reads them that way while inline_active is set, which is
     * also why 0 is a legal offset for position. Every attribute a vertex
     * carries is a float4, in attribute order; the others (imm_compact) have
     * no size, so the back end takes their current value, which no vertex of
     * the batch changed. */
    for (i = 0, at = 0; i < NV_VERTEX_ATTRS; i++) {
        if (!(g_gpu.imm_lay >> i & 1))
            continue;
        g_gpu.attr[i].type = 2;
        g_gpu.attr[i].size = 4;
        g_gpu.attr[i].offset = at;
        g_gpu.attr[i].stride = g_gpu.imm_stride * 4;
        at += 16;
    }

    for (i = 0; i < g_gpu.imm_count && i < NV_MAX_INDICES; i++)
        g_gpu.idx[i] = i;
    g_gpu.idx_count = i;

    /* nv2a_fetch_attr bounds-checks against inline_count dwords. */
    g_gpu.inline_count = g_gpu.imm_count * g_gpu.imm_stride;
    g_gpu.inline_active = 1;
    g_gpu.imm_drawing = 1;
    draw_primitive();
    g_gpu.imm_drawing = 0;
    g_gpu.inline_active = 0;

    memcpy(g_gpu.attr, saved, sizeof saved);
    g_gpu.idx_count = 0;
    g_gpu.inline_count = 0;
}

static int popcount16(uint16_t v)
{
    int n = 0;

    for (; v; v &= (uint16_t)(v - 1))
        n++;
    return n;
}

/* The attributes each vertex carries from now on. */
static void imm_layout(uint16_t lay)
{
    uint32_t i, n = 0;

    for (i = 0; i < NV_VERTEX_ATTRS; i++)
        if (lay >> i & 1)
            g_gpu.imm_list[n++] = (uint8_t)i;
    g_gpu.imm_lay = lay;
    g_gpu.imm_stride = 4u * n;
}

/* A vertex is complete: append its attributes in the layout draw_immediate
 * describes. All 16 for a back end that reads them as they are
 * laid out; for another, the position and those written since BEGIN when
 * the first vertex came (a Crash-mode pileup's debris: tens of thousands of
 * vertices a frame). The others are the same for every vertex, their
 * current values. */
static void imm_emit_vertex(void)
{
    uint32_t at, i, n;
    uint32_t *out;

    if (!g_gpu.prim)
        return;
    if (!g_gpu.imm_count) {
        g_gpu.imm_compact = !s_be->reads_executor;
        imm_layout(g_gpu.imm_compact ? (uint16_t)(g_gpu.imm_used | 1u) : 0xFFFFu);
    }
    at = g_gpu.imm_count * g_gpu.imm_stride;
    if (at + g_gpu.imm_stride > NV_MAX_INLINE) {
        g_gpu.batch_cut = 1;
        return;
    }
    out = &g_gpu.inline_buf[at];
    if (g_gpu.imm_lay == 0xFFFFu) {
        memcpy(out, g_gpu.imm_attr, sizeof g_gpu.imm_attr);
    } else {
        for (i = 0, n = g_gpu.imm_stride / 4; i < n; i++, out += 4)
            memcpy(out, g_gpu.imm_attr[g_gpu.imm_list[i]], 16);
    }
    g_gpu.imm_count++;
}

/* Attribute `attr` is about to be written. One the vertices so far do not
 * carry had one value for all of them, which they now get. Rare: a title
 * sets each vertex's attributes alike. */
static void imm_widen(uint32_t attr)
{
    uint16_t lay = (uint16_t)(g_gpu.imm_lay | 1u << attr);
    uint32_t stride = 4u * (uint32_t)popcount16(lay), n = g_gpu.imm_count, v, i, from, to;

    if (n * stride > NV_MAX_INLINE) {           /* the last ones go */
        n = NV_MAX_INLINE / stride;
        g_gpu.batch_cut = 1;
    }
    for (v = n; v-- > 0;) {                     /* in place, from the last */
        from = v * g_gpu.imm_stride + g_gpu.imm_stride;
        to = v * stride + stride;
        for (i = NV_VERTEX_ATTRS; i-- > 0;) {
            if (!(lay >> i & 1))
                continue;
            to -= 4;
            if (i == attr) {
                memcpy(&g_gpu.inline_buf[to], g_gpu.imm_attr[i], 16);
            } else {
                from -= 4;
                memmove(&g_gpu.inline_buf[to], &g_gpu.inline_buf[from], 16);
            }
        }
    }
    g_gpu.imm_count = n;
    imm_layout(lay);
}

/* Before attribute `attr`'s value changes. */
static void imm_written(uint32_t attr)
{
    if (g_gpu.imm_count && !(g_gpu.imm_lay >> attr & 1))
        imm_widen(attr);
    g_gpu.imm_used |= (uint16_t)(1u << attr);
}

/* A byte as SET_VERTEX_DATA4UB's float: (float)i / 255.0f, to the bit. */
#define UB1(i)  (float)(i) / 255.0f
#define UB4(i)  UB1(i), UB1((i) + 1), UB1((i) + 2), UB1((i) + 3)
#define UB16(i) UB4(i), UB4((i) + 4), UB4((i) + 8), UB4((i) + 12)
#define UB64(i) UB16(i), UB16((i) + 16), UB16((i) + 32), UB16((i) + 48)
static const float s_ub_float[256] = { UB64(0), UB64(64), UB64(128), UB64(192) };

static void imm_4ub(float *a, uint32_t param)
{
    /* Bytes in register order, x from the low byte (xemu). */
    a[0] = s_ub_float[ param        & 0xFF];
    a[1] = s_ub_float[(param >>  8) & 0xFF];
    a[2] = s_ub_float[(param >> 16) & 0xFF];
    a[3] = s_ub_float[ param >> 24        ];
}

/* The immediate-mode writes. Returns 1 if `method` was one of them.
 *
 * Split out because it is a range test against five separate bases, and that
 * reads better than five more cases in an already long switch.
 */
/* The immediate-mode attribute methods (xemu pgraph.c SET_VERTEX_DATA*).
 * Each sets an attribute's current value; completing attribute 0 -- the
 * position -- emits a vertex carrying every attribute as it stands. This used
 * to keep position, diffuse and texcoord 0 only, which dropped any quad with
 * a second texture coordinate: Burnout 3 composites its whole 3D scene into
 * the frame with exactly such a quad, and the frame never got the scene. */
static int imm_vertex_method(uint32_t method, uint32_t param)
{
    union { uint32_t u; float f; } v;
    uint32_t attr, c;
    float *a;
    v.u = param;

    /* Most common first: a Crash-mode pileup's debris sends each vertex as
     * DATA2F, DATA4UB and DATA4F packets. */
    if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        attr = (method - NV097_SET_VERTEX_DATA4F_M) / 16;
        c = ((method - NV097_SET_VERTEX_DATA4F_M) % 16) / 4;
        imm_written(attr);
        g_gpu.imm_attr[attr][c] = v.f;
        if (attr == 0 && c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4UB
            && method < NV097_SET_VERTEX_DATA4UB + NV_VERTEX_ATTRS * 4) {
        attr = (method - NV097_SET_VERTEX_DATA4UB) / 4;
        imm_written(attr);
        imm_4ub(g_gpu.imm_attr[attr], param);
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA2F_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA2F_M) % 8) / 4;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        a[c] = v.f;
        if (c == 1) {
            a[2] = 0.0f; a[3] = 1.0f;
        }
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_NORMAL3F && method < NV097_SET_NORMAL3F + 12) {
        imm_written(2);
        g_gpu.imm_attr[2][(method - NV097_SET_NORMAL3F) / 4] = v.f;
        return 1;
    }
    if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16) {
        c = (method - NV097_SET_VERTEX4F) / 4;
        imm_written(0);
        g_gpu.imm_attr[0][c] = v.f;
        if (c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12) {
        c = (method - NV097_SET_VERTEX3F) / 4;
        imm_written(0);
        g_gpu.imm_attr[0][c] = v.f;
        if (c == 2) {
            g_gpu.imm_attr[0][3] = 1.0f;
            imm_emit_vertex();
        }
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2S
            && method < NV097_SET_VERTEX_DATA2S + NV_VERTEX_ATTRS * 4) {
        attr = (method - NV097_SET_VERTEX_DATA2S) / 4;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(param & 0xFFFF);
        a[1] = (float)(int16_t)(param >> 16);
        a[2] = 0.0f; a[3] = 1.0f;
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4S_M
            && method < NV097_SET_VERTEX_DATA4S_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA4S_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA4S_M) % 8) / 4;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        a[c * 2]     = (float)(int16_t)(param & 0xFFFF);
        a[c * 2 + 1] = (float)(int16_t)(param >> 16);
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    return 0;
}

/* A packet that is one whole attribute, from its first component: decided
 * once, then as imm_vertex_method does its words one by one. Returns 0 for
 * any other packet, which is left to that. */
static int imm_whole(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t attr, off;
    float *a;

    /* 2F, 2S, 4UB, 4S and 4F lie one after another, up to NV_TEX_FIRST. */
    if (method >= NV_TEX_FIRST)
        return 0;
    if (method >= NV097_SET_VERTEX_DATA4F_M) {
        off = method - NV097_SET_VERTEX_DATA4F_M;
        if (n != 4 || (off & 15u))
            return 0;
        attr = off >> 4;
        imm_written(attr);
        memcpy(g_gpu.imm_attr[attr], p, 16);
    } else if (method >= NV097_SET_VERTEX_DATA4S_M) {
        off = method - NV097_SET_VERTEX_DATA4S_M;
        if (n != 2 || (off & 7u))
            return 0;
        attr = off >> 3;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(p[0] & 0xFFFF);
        a[1] = (float)(int16_t)(p[0] >> 16);
        a[2] = (float)(int16_t)(p[1] & 0xFFFF);
        a[3] = (float)(int16_t)(p[1] >> 16);
    } else if (method >= NV097_SET_VERTEX_DATA4UB) {
        if (n != 1)
            return 0;
        attr = (method - NV097_SET_VERTEX_DATA4UB) >> 2;
        imm_written(attr);
        imm_4ub(g_gpu.imm_attr[attr], p[0]);
    } else if (method >= NV097_SET_VERTEX_DATA2S) {
        if (n != 1)
            return 0;
        attr = (method - NV097_SET_VERTEX_DATA2S) >> 2;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(p[0] & 0xFFFF);
        a[1] = (float)(int16_t)(p[0] >> 16);
        a[2] = 0.0f; a[3] = 1.0f;
    } else if (method >= NV097_SET_VERTEX_DATA2F_M) {
        off = method - NV097_SET_VERTEX_DATA2F_M;
        if (n != 2 || (off & 7u))
            return 0;
        attr = off >> 3;
        imm_written(attr);
        a = g_gpu.imm_attr[attr];
        memcpy(a, p, 8);
        a[2] = 0.0f; a[3] = 1.0f;
    } else if (method == NV097_SET_VERTEX4F && n == 4) {
        attr = 0;
        imm_written(0);
        memcpy(g_gpu.imm_attr[0], p, 16);
    } else if (method == NV097_SET_VERTEX3F && n == 3) {
        attr = 0;
        imm_written(0);
        memcpy(g_gpu.imm_attr[0], p, 12);
        g_gpu.imm_attr[0][3] = 1.0f;
    } else {
        return 0;
    }
    memcpy(&g_gpu_reg[method / 4], p, 4 * n);
    if (attr == 0)
        imm_emit_vertex();
    return 1;
}
/* The texture stage registers, all four stages. Stage i's registers are
 * 0x1B00 + 0x40*i onwards; only stage 0 used to be decoded, which was
 * enough for menus drawn one texture at a time and not for a 3D frame that
 * composites its scene through a second stage. */
static void tex_stage_method(uint32_t method, uint32_t param)
{
    uint32_t stage = (method - NV_TEX_FIRST) / 0x40;
    uint32_t reg = NV_TEX_FIRST + ((method - NV_TEX_FIRST) & 0x3F);
    Texture *t = &g_gpu.texs[stage];

    switch (reg) {
    case NV097_SET_TEXTURE_OFFSET:
        /* A DMA-object offset like a surface's: physical, reached through
         * the contiguous window when it names contiguous memory. */
        t->offset = nv2a_dma_resolve(param);
        break;
    case NV097_SET_TEXTURE_FORMAT:
        t->color = (param >> 8) & 0xFF;
        t->cube = (param >> 2) & 1;
        t->border_color = (param >> 3) & 1;    /* BORDER_SOURCE: colour */
        t->levels = (param >> 16) & 0xF;
        /* A swizzled texture carries its own dimensions here, as log2 in
         * BASE_SIZE_U/V. It has to: IMAGE_RECT describes a linear image, and
         * a title that only uses swizzled textures never sends one. */
        if (tex_size_from_format(t->color)) {
            t->width  = 1u << ((param >> 20) & 0xF);
            t->height = 1u << ((param >> 24) & 0xF);
        }
        break;
    case NV097_SET_TEXTURE_PALETTE:
        /* The low six bits carry the DMA context and the entry count. */
        t->palette = nv2a_dma_resolve(param & ~0x3Fu);
        break;
    case NV097_SET_TEXTURE_ADDRESS:
        /* Four bits per axis: 1 wrap, 2 mirror, 3 clamp-to-edge, 4 border
         * (the border colour when FORMAT selects it, else clamped). */
        t->addr_u =  param        & 0xF;
        t->addr_v = (param >>  8) & 0xF;
        break;
    case NV097_SET_TEXTURE_CONTROL1:
        t->pitch = param >> 16;          /* linear formats only */
        break;
    case NV097_SET_TEXTURE_IMAGE_RECT:
        t->width  = param >> 16;
        t->height = param & 0xFFFF;
        break;
    case 0x1B14:                                  /* SET_TEXTURE_FILTER */
        t->filter = param;
        break;
    case 0x1B24:                                  /* SET_TEXTURE_BORDER_COLOR */
        t->border = param;
        break;
    default:
        break;
    }
    tex_update_valid(t);
}

/* RECOMP_FLIP_INTERVAL, the settings menu, or the title's own code while it
 * runs: every swap asks for this many vblanks, whatever the title pushed (0:
 * as asked; above 3 is ignored). It is written into the swap's software
 * method before the title's handler reads it (nv2a_swap_force_interval), so
 * it takes effect at the next swap. Any thread. Said when it changes. */
static volatile unsigned s_interval_forced;

void nv2a_pb_flip_interval_set(unsigned vblanks)
{
    static const char *const fps[] = { "as the title asks", "60 fps", "30 fps", "20 fps" };

    if (vblanks > 3 || vblanks == s_interval_forced)
        return;
    s_interval_forced = vblanks;
    xbox_HostLog("  [GPU] flip interval: %s\n", fps[vblanks]);
}

unsigned nv2a_pb_flip_interval(void)
{
    return s_interval_forced;
}

/* FLIP_STALLs that waited on the flip indices (xbox_Nv2aFlipStall) since
 * the last report, and for how long. */
static uint32_t s_stall_waits;
static uint64_t s_stall_ns;

uint32_t nv2a_pb_flip_count(void)
{
    return *(volatile uint32_t *)&g_gpu.flips;
}

/* The stall's line in the periodic [GPU] report, then reset. */
static void flip_stall_report(void)
{
    if (s_stall_waits)
        xbox_HostLog("[GPU] flip stall: %u waited for the title's flip,"
                     " %.1f ms\n", s_stall_waits, s_stall_ns / 1e6);
    s_stall_waits = 0;
    s_stall_ns = 0;
}

static int s_exec_inited;

/* SET_TRANSFORM_CONSTANT(i), 0x0B80..0x0BFC on the 3D subchannel, without
 * the general dispatch. A title that skins or animates on the GPU uploads
 * these by the hundred thousand a frame -- most of its pushbuffer words --
 * and each one went through every early check in nv2a_pb_exec_method and the
 * whole range ladder of its default case before reaching the constant store.
 * The dispatcher does exactly three things with such a word: its one-time
 * setup, the register file, and nv2a_vsh_constant_word. This does the last
 * two, and leaves the word to the dispatcher (returns 0) until the setup has
 * run. RECOMP_PB_CONST_FAST=0 sends every word through the dispatcher. */
int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PB_CONST_FAST");
        on = !(e && e[0] == '0');
    }
    if (!on || !s_exec_inited)
        return 0;
    if (s_capture && s_capture->saving())
        s_capture->word(0, method, param);
    g_gpu_reg[(method & 0x1FFCu) / 4] = param;
    nv2a_vsh_constant_word(param);
    return 1;
}

/* A run of one method's words, without the general dispatch: the indices and
 * inline vertices of a draw, most of what a title sends. The same is done with
 * each of them as below. 0: not such a method, nothing done. */
int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t i;

    if (!s_exec_inited || !n
            || (method != NV097_ARRAY_ELEMENT16 && method != 0x1808
                && method != NV097_INLINE_ARRAY))
        return 0;
    if (s_capture && s_capture->saving())
        for (i = 0; i < n; i++)
            s_capture->word(0, method, p[i]);
    g_gpu_reg[method / 4] = p[n - 1];
    if (!g_gpu.prim)
        return 1;
    switch (method) {
    case NV097_ARRAY_ELEMENT16:
        for (i = 0; i < n && g_gpu.idx_count + 2 <= NV_MAX_INDICES; i++) {
            g_gpu.idx[g_gpu.idx_count++] = p[i] & 0xFFFF;
            g_gpu.idx[g_gpu.idx_count++] = p[i] >> 16;
        }
        if (i < n)
            g_gpu.batch_cut = 1;
        break;
    case 0x1808:                            /* ARRAY_ELEMENT32 */
        for (i = 0; i < n && g_gpu.idx_count < NV_MAX_INDICES; i++)
            g_gpu.idx[g_gpu.idx_count++] = p[i];
        if (i < n)
            g_gpu.batch_cut = 1;
        break;
    default:
        for (i = 0; i < n && g_gpu.inline_count < NV_MAX_INLINE; i++)
            g_gpu.inline_buf[g_gpu.inline_count++] = p[i];
        if (i < n)
            g_gpu.batch_cut = 1;
        break;
    }
    return 1;
}

/* Immediate vertex data's registers, those imm_vertex_method takes. */
static int imm_register(uint32_t method)
{
    return (method >= NV097_SET_VERTEX_DATA2F_M && method < NV_TEX_FIRST)    /* every kind */
        || (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12)
        || (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16);
}

/* Whether nv2a_pb_exec_imm_run takes all `count` words of a packet from
 * `method` on. */
int nv2a_pb_exec_imm_span(uint32_t method, uint32_t count)
{
    uint32_t last = method + 4 * (count - 1);

    if (!s_exec_inited || !count)
        return 0;
    return (method >= NV097_SET_VERTEX_DATA2F_M && last < NV_TEX_FIRST)
        || (method >= NV097_SET_VERTEX3F && last < NV097_SET_VERTEX3F + 12)
        || (method >= NV097_SET_VERTEX4F && last < NV097_SET_VERTEX4F + 16);
}

/* A packet of immediate vertex data, its words to successive registers, as
 * nv2a_pb_exec_method does each, up to the first other register. Returns the
 * words taken. */
uint32_t nv2a_pb_exec_imm_run(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t i;
    int hook;

    if (!s_exec_inited)
        return 0;
    /* These words set no state a capture keeps: only a saved frame needs them. */
    hook = s_capture && s_capture->saving();
    if (!hook && imm_whole(method, p, n))
        return n;
    for (i = 0; i < n && imm_register(method); i++, method += 4) {
        if (hook)
            s_capture->word(0, method, p[i]);
        g_gpu_reg[method / 4] = p[i];
        imm_vertex_method(method, p[i]);
    }
    return i;
}

/* The title's graphics objects, read back from where it put them. Instance
 * memory is at 0x700000 of the aperture; the object table in it (PFIFO
 * 0x2210 gives its place and size) pairs a handle with an instance, and an
 * instance's first word carries its class. A handle is looked up a few
 * times a run, so the table is searched rather than hashed. 0: not there. */
#define NV_RAMIN 0x700000u
static uint32_t object_instance(uint32_t handle)
{
    volatile uint32_t *ht = xbox_Nv2aRegPtr(0x002210);
    uint32_t base, size, i;

    if (!ht)
        return 0;
    base = NV_RAMIN + (((*ht >> 4) & 0x1Fu) << 12);
    size = 0x1000u << ((*ht >> 16) & 3u);
    for (i = 0; i < size; i += 8) {
        volatile uint32_t *e = xbox_Nv2aRegPtr(base + i);

        if (!e || !xbox_Nv2aRegPtr(base + i + 4))
            break;
        if (e[0] == handle && (e[1] & 0x80000000u))
            return NV_RAMIN + ((e[1] & 0xFFFFu) << 4);
    }
    return 0;
}

/* The class of the object each subchannel has (method 0); 0 if unknown. */
static uint32_t s_subch_class[8];

/* A linear DMA object's physical start and its last byte's offset; 0 if the
 * handle names none that is present. */
static int dma_object_range(uint32_t handle, uint32_t *phys, uint32_t *limit)
{
    uint32_t inst = object_instance(handle);
    volatile uint32_t *o = inst ? xbox_Nv2aRegPtr(inst) : NULL;

    if (!o || !xbox_Nv2aRegPtr(inst + 8) || (o[0] & 0x3000u) != 0x3000u)
        return 0;
    /* flags with the start's offset in its page; the limit; the page */
    *phys = (o[2] & ~0xFFFu) + (o[0] >> 20);
    *limit = o[1];
    return 1;
}

/* 2D copies: a CONTEXT_SURFACES_2D object (class 0x62) names the source and
 * destination surfaces, an IMAGE_BLIT object (class 0x9F) copies a rectangle
 * between them when SIZE arrives. D3D's CopyRects uses them, and so does
 * PersistDisplay, whose copy the next boot reads back. One state for all
 * objects: a title binds one of each. Only SRCCOPY is modelled. */
static struct {
    uint32_t src_phys, src_limit, dst_phys, dst_limit;
    int src_dma, dst_dma;                  /* the object was resolved */
    uint32_t format, pitch, off_src, off_dst;
    uint32_t operation, point_in, point_out;
    int operation_set;
} s_blit;

static uint32_t blit_bpp(uint32_t format)
{
    switch (format) {
    case NV062_SET_COLOR_FORMAT_LE_Y8:                return 1;
    case NV062_SET_COLOR_FORMAT_LE_R5G6B5:            return 2;
    case NV062_SET_COLOR_FORMAT_LE_X8R8G8B8_Z8R8G8B8:
    case NV062_SET_COLOR_FORMAT_LE_X8R8G8B8:
    case NV062_SET_COLOR_FORMAT_LE_A8R8G8B8:
    case NV062_SET_COLOR_FORMAT_LE_Y32:               return 4;
    default:                                          return 0;
    }
}

/* Is the span [off, off + bytes) inside a DMA object of this limit? */
static int blit_in_object(int known, uint32_t limit, uint64_t off, uint64_t bytes)
{
    return !known || off + bytes <= (uint64_t)limit + 1u;
}

/* Blits not done, said four times at most. */
static int s_blit_skipped;

static void image_blit(uint32_t size)
{
    uint32_t w = size & 0xFFFFu, h = size >> 16;
    uint32_t sx = s_blit.point_in & 0xFFFFu, sy = s_blit.point_in >> 16;
    uint32_t dx = s_blit.point_out & 0xFFFFu, dy = s_blit.point_out >> 16;
    uint32_t spitch = s_blit.pitch & 0xFFFFu, dpitch = s_blit.pitch >> 16;
    uint32_t bpp = blit_bpp(s_blit.format), row;
    uint64_t sfirst, dfirst, sspan, dspan;
    uint32_t sbase, dbase;
    Nv2aBlit b;

    if (!w || !h)
        return;
    if (!s_blit.operation_set
            || s_blit.operation != NV09F_SET_OPERATION_SRCCOPY || !bpp) {
        if (s_blit_skipped++ < 4)
            xbox_HostLog("[PB] image blit not modelled: operation %u%s,"
                         " colour format 0x%X%c", s_blit.operation,
                         s_blit.operation_set ? "" : " (never set)",
                         s_blit.format, 10);
        return;
    }
    row = w * bpp;
    sfirst = s_blit.off_src + (uint64_t)sy * spitch + (uint64_t)sx * bpp;
    dfirst = s_blit.off_dst + (uint64_t)dy * dpitch + (uint64_t)dx * bpp;
    sspan = (uint64_t)(h - 1) * spitch + row;
    dspan = (uint64_t)(h - 1) * dpitch + row;
    if (!blit_in_object(s_blit.src_dma, s_blit.src_limit, sfirst, sspan)
            || !blit_in_object(s_blit.dst_dma, s_blit.dst_limit, dfirst, dspan)) {
        if (s_blit_skipped++ < 4)
            xbox_HostLog("[PB] image blit past its DMA object: %ux%u"
                         " from 0x%X to 0x%X%c", w, h, s_blit.off_src,
                         s_blit.off_dst, 10);
        return;
    }
    /* Surfaces are resolved as the 3D class resolves its colour offset. */
    sbase = nv2a_dma_resolve(s_blit.src_phys + s_blit.off_src);
    dbase = nv2a_dma_resolve(s_blit.dst_phys + s_blit.off_dst);
    sfirst -= s_blit.off_src;
    dfirst -= s_blit.off_dst;
    if (!nv2a_guest_span_ok(sbase + sfirst, (uint32_t)sspan)
            || nv2a_surface_write_refused((uint32_t)(dbase + dfirst),
                                     (uint32_t)dspan, "blit to"))
        return;
    if (s_capture && s_capture->read)
        s_capture->read((uint32_t)(sbase + sfirst), (uint32_t)sspan);
    b.src = (uint32_t)(sbase + sfirst);
    b.dst = (uint32_t)(dbase + dfirst);
    b.spitch = spitch;
    b.dpitch = dpitch;
    b.row = row;
    b.h = h;
    s_be->blit(&b);
}

/* Methods of the 2D classes; 0 if not one of theirs. */
static int blit_method(uint32_t cls, uint32_t method, uint32_t param)
{
    if (cls == NV_CONTEXT_SURFACES_2D) {
        switch (method) {
        case NV062_SET_CONTEXT_DMA_IMAGE_SOURCE:
            s_blit.src_phys = 0;
            s_blit.src_dma = dma_object_range(param, &s_blit.src_phys,
                                              &s_blit.src_limit);
            return 1;
        case NV062_SET_CONTEXT_DMA_IMAGE_DESTIN:
            s_blit.dst_phys = 0;
            s_blit.dst_dma = dma_object_range(param, &s_blit.dst_phys,
                                              &s_blit.dst_limit);
            return 1;
        case NV062_SET_COLOR_FORMAT:  s_blit.format = param;  return 1;
        case NV062_SET_PITCH:         s_blit.pitch = param;   return 1;
        case NV062_SET_OFFSET_SOURCE: s_blit.off_src = param; return 1;
        case NV062_SET_OFFSET_DESTIN: s_blit.off_dst = param; return 1;
        default: return 0;
        }
    }
    if (cls == NV_IMAGE_BLIT) {
        switch (method) {
        case NV09F_SET_OPERATION:
            s_blit.operation = param;
            s_blit.operation_set = 1;
            return 1;
        case NV09F_CONTROL_POINT_IN:  s_blit.point_in = param;  return 1;
        case NV09F_CONTROL_POINT_OUT: s_blit.point_out = param; return 1;
        case NV09F_SIZE:              image_blit(param);        return 1;
        default: return 0;
        }
    }
    return 0;
}

/* FLIP_STALL: the frame the title has finished, to the back end and then the
 * host. Unless a back end owns the window, the host copies it from guest
 * memory now.
 *
 * The buffer the title has finished is the one the last batch drew into,
 * which is what drawn_offset holds and why it exists: by the flip,
 * color_offset has already moved to the next buffer. Copying here, rather
 * than letting the window read guest memory on its own clock, is what stops
 * it showing a surface the rasteriser is still writing. */
static void flip_hand_over(void)
{
    static uint32_t draws_at_flip;
    uint32_t done = g_gpu.drawn_offset ? g_gpu.drawn_offset : g_gpu.color_offset;
    uint32_t pitch = g_gpu.drawn_offset ? g_gpu.drawn_pitch : g_gpu.pitch;
    uint32_t va = 0;
    Nv2aPresent p;
    HostFrame f;

    if (g_gpu.pitch && done)
        va = nv2a_dma_resolve(done);
    p.va = va;
    p.pitch = pitch;
    p.aa_sy = surface_aa_sy();
    s_be->flip(&p);
    memset(&f, 0, sizeof f);
    if (va) {
        f.va = va;
        f.pitch = pitch;
        f.aa_sy = surface_aa_sy();
        f.format = g_gpu.drawn_offset ? g_gpu.drawn_format : g_gpu.format & 0xF;
    }
    f.draws = g_gpu.draws - draws_at_flip;
    draws_at_flip = g_gpu.draws;
    xbox_HostFrameDone(&f);
}

/* RECOMP_FB_DUMP_FLIPS: dump every presented frame, not one per report -- a
 * consecutive sequence, which is what a headless recording (frames ->
 * ffmpeg) needs. "1" dumps from boot; any other value names a file, and
 * frames are dumped while it exists, so a capture can start mid-game without
 * writing gigabytes of menus first. */
static void flip_dump(void)
{
    static const char *spec = (const char *)-1;

    if (spec == (const char *)-1)
        spec = getenv("RECOMP_FB_DUMP_FLIPS");
    if (spec) {
        int on = strcmp(spec, "1") == 0;
        if (!on) {
            FILE *f = fopen(spec, "rb");
            if (f) { fclose(f); on = 1; }
        }
        g_flip_dumping = on;
        if (on)
            nv2a_dump_surface_bmp();
    }
}

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (capturing() || (s_capture && subch))
        s_capture->word(subch, method, param);
    if (method == 0) {
        uint32_t inst = object_instance(param);
        volatile uint32_t *o = inst ? xbox_Nv2aRegPtr(inst) : NULL;

        s_subch_class[subch & 7u] = o ? (*o & 0xFFFu) : 0;
    }
    /* BACK_END_WRITE_SEMAPHORE_RELEASE. The title's pointer already names the
     * semaphore word; SET_SEMAPHORE_OFFSET is not added (in X-Men Legends it
     * held 0xFF000000 at times, which put the write outside guest memory). */
    if (subch == 0 && method == 0x1D70 && s_sem_va) {
        uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
        *(volatile uint32_t *)(mem + s_sem_va) = param;
        xbox_CpuDeviceEvent();          /* the title may sleep on it */
        return;
    }
    if (!s_exec_inited) {
        const char *x = getenv("RECOMP_FLIP_INTERVAL");

        s_exec_inited = 1;
        /* Set only when given: the settings file may have set it already. */
        if (x && *x) {
            if (x[0] >= '0' && x[0] <= '3' && !x[1])
                nv2a_pb_flip_interval_set((unsigned)(x[0] - '0'));
            else
                xbox_HostLog("  [GPU] RECOMP_FLIP_INTERVAL=%s ignored: 0 to 3\n", x);
        }
        g_gpu.aa_sx = g_gpu.aa_sy = 1.0f;
        /* Stencil state as the hardware resets it: GL_ALWAYS, masks 0xFF,
         * GL_KEEP, until the title says otherwise. */
        g_gpu_reg[0x0364 / 4] = 0x207u;                            /* FUNC */
        g_gpu_reg[0x0360 / 4] = g_gpu_reg[0x036C / 4] = 0xFFu;         /* MASK, FUNC_MASK */
        g_gpu_reg[0x0370 / 4] = g_gpu_reg[0x0374 / 4] = g_gpu_reg[0x0378 / 4] = 0x1E00u;
        g_gpu.color_mask = 0x01010101u;           /* all channels, as reset */
        /* Attributes nobody has written read 0,0,0,0 on the console,
         * position included (gpu lab v14-v19, attr.fresh): imm_attr
         * starts zeroed. */
    }
    if (subch == 0) {                      /* the 3D class's register file */
        g_gpu_reg[(method & 0x1FFCu) / 4] = param;
        s_reg_set[(method & 0x1FFCu) / 4] = 1;
    }
    /* Immediate vertex data, a method per attribute: straight on, past the
     * checks below, none of which handles these. */
    if (subch == 0 && imm_register(method) && imm_vertex_method(method, param))
        return;
    if (subch == 0 && method >= NV_TEX_FIRST && method <= NV_TEX_LAST) {
        tex_stage_method(method, param);
        return;
    }
    /* The pattern object's first colour (class 0x44 or 0x18, method 0x310)
     * is kept in PGRAPH 0x400B10. XDK 5849's D3D draws no patterns and uses
     * the register as a marker: its KickOff (see d3d8ltcg-device-context.md)
     * sends, before every semaphore release,
     *
     *     ((pushbuffer_address * 8 | (fence & 0x1F)) << 2) | (wrap & 3)
     *
     * and reads it back for how far the GPU has got, waiting until its fence
     * bits and the semaphore agree. Unmodelled, 0x400B10 read 0 and that wait
     * ended only when the semaphore happened to be a multiple of 32. The
     * register's address is known from that D3D alone.
     *
     * D3D compares the latch's fence bits with the semaphore: the executor
     * writes the semaphore from the title's own releases, so the marker
     * agrees with it as it came. */
    if (method == 0x0310 && (s_subch_class[subch & 7u] == 0x44u
                             || s_subch_class[subch & 7u] == 0x18u)) {
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x400B10);
        static int said;

        if (!r)
            return;
        if (!said++)
            xbox_HostLog("[PB] pattern colour kept in PGRAPH 0x400B10"
                         " (subchannel %u)%c", subch, 10);
        *r = param;
        return;
    }
    if (subch != 0) {                      /* 3D class lives on subchannel 0 */
        if (blit_method(s_subch_class[subch & 7u], method, param))
            return;
        note_unhandled(subch, method, param);
        return;
    }
    switch (method) {
    case NV097_SET_SURFACE_CLIP_HORIZONTAL:
        g_gpu.clip_raw_h = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_CLIP_VERTICAL:
        g_gpu.clip_raw_v = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_FORMAT:
        g_gpu.format = param;
        surface_apply_clip();
        break;
    case 0x1D98:                       /* SET_CLEAR_RECT_HORIZONTAL */
        g_gpu.clear_rect_h = param;
        g_gpu.clear_rect_set |= 1;
        break;
    case 0x1D9C:                       /* SET_CLEAR_RECT_VERTICAL */
        g_gpu.clear_rect_v = param;
        g_gpu.clear_rect_set |= 2;
        break;
    case NV097_SET_SURFACE_PITCH:
        g_gpu.pitch = param & 0xFFFF;      /* colour pitch; zeta is the top half */
        break;
    case NV097_SET_SURFACE_COLOR_OFFSET:
        g_gpu.color_offset = param;
        break;
    case NV097_SET_COLOR_CLEAR_VALUE: {
        /* Latched in PGRAPH 0x40186C. D3D's graphics interrupt handler (all
         * five XDKs here, 3925 to 5849) sends this and ZSTENCIL_CLEAR_VALUE
         * as a pair before a software method and reads them back from these
         * registers: a register to write and its value, or a callback and
         * its argument. */
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x40186C);
        g_gpu.clear_color = param;
        if (r)
            *r = param;
        break;
    }
    case NV097_SET_BLEND_ENABLE:
        g_gpu.blend_enable = param;
        break;
    case NV097_SET_BLEND_EQUATION:
        g_gpu.blend_equation = param;
        break;
    case 0x0358:                                  /* SET_COLOR_MASK */
        g_gpu.color_mask = param;
        break;

    /* Register combiners. */
    case 0x0288: g_gpu.rc.final0 = param; break;  /* SPECULAR_FOG_CW0 */
    case 0x028C: g_gpu.rc.final1 = param; break;  /* SPECULAR_FOG_CW1 */
    case 0x1E20: g_gpu.rc.final_c0 = param; break;/* SPECULAR_FOG_FACTOR */
    case 0x1E24: g_gpu.rc.final_c1 = param; break;
    case 0x1E60:                                  /* COMBINER_CONTROL */
        g_gpu.rc.control = param;
        g_gpu.rc_seen = 1;
        break;
    case 0x1E70: g_gpu.rc.stage_program = param; break;
    case 0x17F8: g_gpu.clip_plane_mode = param; break;

    /* Alpha test and fog. */
    case 0x0300: g_gpu.alpha_test = param; break;
    case 0x033C: g_gpu.alpha_func = param; break;
    case 0x0340: g_gpu.alpha_ref = param; break;
    case 0x02A4: g_gpu.fog_enable = param; break;
    case 0x02A8: g_gpu.fog_color = param; break;  /* R in bits 0-7 */
    case 0x029C: g_gpu.fog_mode = param; break;
    case 0x09C0: memcpy(&g_gpu.fog_param[0], &param, 4); break;
    case 0x09C4: memcpy(&g_gpu.fog_param[1], &param, 4); break;
    case 0x17C8:                                  /* CLEAR_REPORT_VALUE */
        g_gpu.zpass_count = 0;
        s_be->report_clear();
        break;
    case 0x17CC:                                  /* SET_ZPASS_PIXEL_COUNT_ENABLE */
        g_gpu.zpass_enable = param;
        break;
    case 0x17D0: {                                /* GET_REPORT */
        /* The GPU's answer to a visibility test: 16 bytes at the report
         * DMA offset (nv2a_batch_report). Never written, a title polling it (D3D's GetVisibilityTestResult
         * starts the slot at 0xFFFFFFFF) sees every test incomplete. Burnout
         * 3 culls its world with these, so the race's main view drew only
         * the sky while the cube-map passes, which do not test, drew it all.
         * The report DMA object starts at physical 0 here, as D3D sets it. */
        Nv2aReport r;
        r.va = nv2a_dma_resolve(param & 0x00FFFFFFu);
        r.time = (uint64_t)g_gpu.reports++ * 1000u;
        r.pixels = g_gpu.zpass_count;
        if (s_be->report(&r))
            s_report_taken = 1;
        else
            nv2a_batch_report((uint8_t *)xbox_GetMemoryOffset() + r.va, r.time, r.pixels);
        break;
    }
    case NV097_SET_BLEND_COLOR:
        g_gpu.blend_color = param;
        break;
    case NV097_SET_BLEND_FUNC_SFACTOR:
        g_gpu.blend_sfactor = param;
        break;
    case NV097_SET_BLEND_FUNC_DFACTOR:
        g_gpu.blend_dfactor = param;
        break;
    case NV097_CLEAR_SURFACE:
        if (s_capture) {
            Nv2aTarget target;
            current_target(&target);
            s_capture->clear(&target);
        }
        backend_clear(param);
        break;

    case NV097_SET_BEGIN_END:
        if (param) {
            g_gpu.prim = param;
            g_gpu.idx_count = 0;
            g_gpu.batch_cut = 0;
            g_gpu.inline_count = 0;
            g_gpu.imm_count = 0;
            g_gpu.imm_used = 0;
        } else {
            /* Three ways a batch can have arrived, and only one is in use at
             * a time: vertices completed by SET_VERTEX4F, a payload written
             * with INLINE_ARRAY, or indices into the title's own arrays. */
            if (capturing() && g_gpu.prim
                    && (g_gpu.imm_count || g_gpu.inline_count || g_gpu.idx_count)) {
                RawBatch r;
                fill_raw_batch(&r, g_gpu.imm_count || g_gpu.inline_count);
                s_capture->batch(&r.b);
            }
            if (g_gpu.batch_cut)
                batch_cut_report();
            if (g_gpu.imm_count)
                draw_immediate();
            else if (g_gpu.inline_count)
                draw_inline_array();
            else {
                draw_primitive();
                nv2a_keep_last_values();
            }
            g_gpu.prim = 0;
            g_gpu.inline_count = 0;
            g_gpu.imm_count = 0;
        }
        break;

    case NV097_INLINE_ARRAY:
        /* Vertex data, not a pointer to it. Buffered rather than decoded here
         * because the format is only fully known at END. */
        if (!g_gpu.prim)
            break;
        if (g_gpu.inline_count < NV_MAX_INLINE)
            g_gpu.inline_buf[g_gpu.inline_count++] = param;
        else
            g_gpu.batch_cut = 1;
        break;

    case NV097_DRAW_ARRAYS: {
        /* The method this title actually draws with, and the reason the
         * executor reported zero draws while geometry was being submitted the
         * whole time: BEGIN_END arrived, END arrived, and in between came a
         * run description rather than the index list the draw path wanted, so
         * every batch ended with idx_count == 0 and was dropped in silence.
         *
         * Expanded into indices because that is what the rasteriser consumes,
         * and an implicit run is just the indices start..start+count-1. */
        uint32_t start = param & 0x00FFFFFFu;
        uint32_t count = ((param >> 24) & 0xFFu) + 1u;
        uint32_t i;

        if (!g_gpu.prim)
            break;
        for (i = 0; i < count && g_gpu.idx_count < NV_MAX_INDICES; i++)
            g_gpu.idx[g_gpu.idx_count++] = start + i;
        if (i < count)
            g_gpu.batch_cut = 1;
        break;
    }

    case NV097_ARRAY_ELEMENT16:
        /* Two 16-bit indices per parameter word. */
        if (!g_gpu.prim)
            break;
        if (g_gpu.idx_count + 2 <= NV_MAX_INDICES) {
            g_gpu.idx[g_gpu.idx_count++] = (uint16_t)(param & 0xFFFF);
            g_gpu.idx[g_gpu.idx_count++] = (uint16_t)(param >> 16);
        } else
            g_gpu.batch_cut = 1;
        break;

    case 0x1808:                            /* ARRAY_ELEMENT32: one index */
        if (!g_gpu.prim)
            break;
        if (g_gpu.idx_count < NV_MAX_INDICES)
            g_gpu.idx[g_gpu.idx_count++] = param;
        else
            g_gpu.batch_cut = 1;
        break;
    case NV097_NO_OPERATION:
        /* Non-zero, it is one of D3D's software methods, which the GPU traps
         * to D3D's interrupt handler on the console. Here the swap names
         * the frame buffer; the rest stay no-ops.
         *
         * The GPU traps it as the console does:
         * the method and value are latched, the graphics interrupt raised,
         * and this thread stops until the title's handler lets it go on.
         * XDK 3925 needs it: its flips are queued by that handler. */
        param = nv2a_swap_force_interval(param, s_interval_forced);
        if (param && xbox_Nv2aPgraphRaise((subch << 16) | method, param))
            xbox_Nv2aPgraphTrapWait();
        if ((param & 0x1Fu) == 1u) {
            /* The swap: its payload is the frame buffer's address over the
             * interval's four bits. */
            g_gpu.swap_fb = (param >> 5) & 0x07FFFFF0u;
            g_gpu.swap_named = 1;
        }
        if (!imm_vertex_method(method, param))
            note_unhandled(subch, method, param);
        break;

    case NV097_SET_FLIP_READ:
        xbox_Nv2aFlipMethod(method, param);
        return;

    case NV097_SET_FLIP_WRITE:
        xbox_Nv2aFlipMethod(method, param);
        return;

    case NV097_SET_FLIP_MODULO:
        xbox_Nv2aFlipMethod(method, param);
        return;

    case NV097_FLIP_INCREMENT_WRITE:
        g_gpu.flips++;
        xbox_Nv2aFlipMethod(method, param);
        return;

    case NV097_FLIP_STALL: {
        uint64_t stall_ns;
        flip_pick_drawn();
        flip_hand_over();
        flip_dump();
        g_gpu.drawn_stale = 1;
        nv2a_perf_frame();

        /* The GPU waits here while the flip indices are equal, until the
         * title's vblank interrupt completes a flip (xbox_Nv2aFlipStall).
         * Both walks stop with it, so a second swap in the segment reaches
         * the title's handler only after the first flip is done. */
        stall_ns = xbox_HostNowNs();
        if (xbox_Nv2aFlipStall() > 0) {
            s_stall_waits++;
            s_stall_ns += xbox_HostNowNs() - stall_ns;
        }
        nv2a_late_beat();
        if (s_capture)
            s_capture->flip();
        return;
    }

    /* Vertex programs and their constants: forwarded as they arrive. */
    case 0x1E80: case 0x1E84: case 0x1E88: case 0x1E8C:   /* SET_TRANSFORM_DATA */
        break;                                    /* kept in g_gpu_reg */
    case 0x1E90: {                                /* LAUNCH_TRANSFORM_PROGRAM */
        float data[4];
        memcpy(data, &g_gpu_reg[0x1E80 / 4], sizeof data);
        nv2a_vsh_launch(param, data);
        break;
    }
    case 0x1E94:                                  /* TRANSFORM_EXECUTION_MODE */
        g_gpu.xf_mode = param;
        break;
    case 0x1E98:                                  /* _PROGRAM_CXT_WRITE_EN */
        nv2a_vsh_set_cxt_write(param);
        break;
    case 0x1E9C:                                  /* _PROGRAM_LOAD */
        nv2a_vsh_set_load_slot(param);
        break;
    case 0x1EA0:                                  /* _PROGRAM_START */
        nv2a_vsh_set_start_slot(param);
        break;
    case 0x1EA4:                                  /* _CONSTANT_LOAD */
        nv2a_vsh_set_constant_load(param);
        break;

    /* Fixed-function transform: the composite matrix, 16 floats. The viewport
     * offset arrives in the constant file, above. */
    case 0x0680: case 0x0684: case 0x0688: case 0x068C:
    case 0x0690: case 0x0694: case 0x0698: case 0x069C:
    case 0x06A0: case 0x06A4: case 0x06A8: case 0x06AC:
    case 0x06B0: case 0x06B4: case 0x06B8: case 0x06BC:
        memcpy(&g_gpu.composite[(method - 0x0680) / 4], &param, 4);
        g_gpu.composite_set = 1;
        break;

    /* Depth. */
    case 0x030C: g_gpu.depth_test = param; break; /* DEPTH_TEST_ENABLE */
    case 0x0354: g_gpu.depth_func = param; break; /* DEPTH_FUNC */
    case 0x035C: g_gpu.depth_mask = param; break; /* DEPTH_MASK */
    case 0x0214: g_gpu.zeta_offset = param; break;/* SURFACE_ZETA_OFFSET */
    case 0x1D8C: {                        /* ZSTENCIL_CLEAR_VALUE */
        /* Latched in PGRAPH 0x401A88, where D3D's software-method handler
         * reads the buffer to flip to (XDK 3925), the register a method
         * writes or the callback to call (see COLOR_CLEAR_VALUE). */
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x401A88);
        g_gpu.zstencil_clear = param;
        if (r)
            *r = param;
        break;
    }

    default:
        if (method >= 0x0260 && method < 0x0280) {         /* ALPHA_ICW(i) */
            g_gpu.rc.alpha_icw[(method - 0x0260) / 4] = param;
            break;
        }
        if (method >= 0x0AC0 && method < 0x0AE0) {         /* COLOR_ICW(i) */
            g_gpu.rc.color_icw[(method - 0x0AC0) / 4] = param;
            break;
        }
        if (method >= 0x1E40 && method < 0x1E60) {         /* COLOR_OCW(i) */
            g_gpu.rc.color_ocw[(method - 0x1E40) / 4] = param;
            break;
        }
        if (method >= 0x0AA0 && method < 0x0AC0) {         /* ALPHA_OCW(i) */
            g_gpu.rc.alpha_ocw[(method - 0x0AA0) / 4] = param;
            break;
        }
        if (method >= 0x0A60 && method < 0x0A80) {         /* FACTOR0(i) */
            g_gpu.rc.factor0[(method - 0x0A60) / 4] = param;
            break;
        }
        if (method >= 0x0A80 && method < 0x0AA0) {         /* FACTOR1(i) */
            g_gpu.rc.factor1[(method - 0x0A80) / 4] = param;
            break;
        }
        /* SET_VIEWPORT_OFFSET / _SCALE. The GPU keeps these in the constant
         * file, at c[59] and c[58] -- exactly where the D3D epilogue reads
         * them -- so they are constants that happen to arrive by method.
         * Dropped, every vertex program put its whole batch at the origin:
         * no 3D anywhere, and a black car on the garage screen. */
        if (method >= 0x0A20 && method < 0x0A30) {
            nv2a_vsh_constant_component(59, (method - 0x0A20) / 4, param);
            break;
        }
        if (method >= 0x0AF0 && method < 0x0B00) {
            nv2a_vsh_constant_component(58, (method - 0x0AF0) / 4, param);
            break;
        }
        /* The rest of the transform context that shares the constant file:
         * SET_FOG_PLANE is c[57] and SET_EYE_POSITION c[56]. Vertex programs
         * read them like any constant -- SSX 3's shadow-caster program takes
         * its colour from c[57] -- and dropped, they read whatever an earlier
         * constant upload left there: half its shadow maps came out opaque. */
        if (method >= 0x09D0 && method < 0x09E0) {         /* SET_FOG_PLANE */
            nv2a_vsh_constant_component(57, (method - 0x09D0) / 4, param);
            break;
        }
        if (method >= 0x0A50 && method < 0x0A60) {         /* SET_EYE_POSITION */
            nv2a_vsh_constant_component(56, (method - 0x0A50) / 4, param);
            break;
        }
        if (method >= 0x0B00 && method < 0x0B80) {    /* TRANSFORM_PROGRAM(i) */
            nv2a_vsh_program_word(param);
            break;
        }
        if (method >= 0x0B80 && method < 0x0C00) {    /* TRANSFORM_CONSTANT(i) */
            nv2a_vsh_constant_word(param);
            break;
        }
        if (method >= NV097_SET_VERTEX_DATA_ARRAY_OFFSET
                && method < NV097_SET_VERTEX_DATA_ARRAY_OFFSET + NV_VERTEX_ATTRS * 4) {
            /* Resolved here, once, so every consumer -- the rasteriser's
             * attribute reads and the diagnostics alike -- sees the same
             * address. A vertex array offset is a DMA-object offset exactly
             * like a surface offset: physical, and addressable only through
             * the window when it names contiguous memory. */
            g_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4].offset =
                nv2a_dma_resolve(param);
        } else if (method >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT
                && method < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + NV_VERTEX_ATTRS * 4) {
            VertexAttr *a = &g_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4];
            a->type   =  param        & 0x0F;
            a->size   = (param >> 4)  & 0x0F;
            if (a->size == 7)                   /* SIZE_3W */
                a->size = 3;
            a->stride = (param >> 8)  & 0xFF;
        } else if (!imm_vertex_method(method, param)) {
            note_unhandled(subch, method, param);
        }
        break;
    }
}

/* What the title sends that nothing here uses: methods the executor does not
 * handle, less these, which a back end, the transform or a shader reads from
 * the register file, or which ask for nothing (NO_OPERATION, WAIT_FOR_IDLE,
 * the vertex cache's invalidation). */
static const struct { uint16_t first, last; } s_used[] = {
    { 0x0000, 0x0000 }, { 0x0100, 0x0100 }, { 0x0110, 0x0110 }, { 0x0290, 0x02A0 },
    { 0x02B4, 0x02B4 }, { 0x02C0, 0x02FC }, { 0x0308, 0x0308 }, { 0x0310, 0x0320 },
    { 0x0328, 0x0338 }, { 0x0360, 0x03FC }, { 0x0420, 0x042C }, { 0x043C, 0x043C },
    { 0x0480, 0x07BC }, { 0x09FC, 0x09FC }, { 0x0A10, 0x0A18 }, { 0x0C00, 0x0DFC },
    { 0x1000, 0x13FC }, { 0x1710, 0x1710 }, { 0x17A0, 0x17C4 }, { 0x181C, 0x1824 },
    { 0x1D78, 0x1D7C }, { 0x1E6C, 0x1E6C }, { 0x1E74, 0x1E78 },
};

static int unhandled_used(const PbUnhandled *u)
{
    size_t i;

    if (u->subch)
        return 0;
    for (i = 0; i < sizeof s_used / sizeof s_used[0]; i++)
        if (u->method >= s_used[i].first && u->method <= s_used[i].last)
            return 1;
    return 0;
}

/* The executor's part of the report: the methods first seen since the last
 * one, each with a value, which tells a coordinate from a colour. */
static void bringup_report(void)
{
    static uint32_t flips, draws, clears;
    static uint64_t last_ns;
    static int said;
    uint64_t now = xbox_HostNowNs();

    if (last_ns)
        xbox_HostLog("[GPU] %.1f fps; %u flips, %u draws, %u clears; drawing to 0x%08X,"
                     " pitch %u, %ux%u+%u+%u\n",
                     (g_gpu.flips - flips) * 1e9 / (double)(now - last_ns),
                     g_gpu.flips - flips, g_gpu.draws - draws, g_gpu.clears - clears,
                     g_gpu.color_offset, g_gpu.pitch, g_gpu.clip_w, g_gpu.clip_h,
                     g_gpu.clip_x, g_gpu.clip_y);
    last_ns = now;
    flips = g_gpu.flips;
    draws = g_gpu.draws;
    clears = g_gpu.clears;
    flip_stall_report();
    while (said < s_unhandled_count) {
        const PbUnhandled *u = &s_unhandled[said++];
        uint32_t last = u->method;
        float f;

        if (unhandled_used(u))
            continue;
        /* A block of registers sent in order is one line. */
        for (; said < s_unhandled_count && s_unhandled[said].subch == u->subch
               && s_unhandled[said].method == last + 4
               && !unhandled_used(&s_unhandled[said]); said++)
            last += 4;
        memcpy(&f, &u->last_param, 4);
        if (last != u->method)
            xbox_HostLog("[GPU]   not used: subch %u methods 0x%04X to 0x%04X, x%u\n",
                         u->subch, u->method, last, u->count);
        else
            xbox_HostLog("[GPU]   not used: subch %u method 0x%04X, x%u, last 0x%08X (%g)\n",
                         u->subch, u->method, u->count, u->last_param, f);
    }
}

/* Every report interval: RECOMP_BRINGUP's lines, RECOMP_FB_DUMP's picture. */
void nv2a_pb_exec_report(void)
{
    if (xbox_BringupMs())
        bringup_report();
    if (!g_flip_dumping)
        nv2a_dump_surface_bmp();
}
