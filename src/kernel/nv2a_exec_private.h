/*
 * What the files of the pushbuffer executor share with each other and with
 * nothing else: nv2a_pb_exec.c decodes the title's commands into the state
 * below, nv2a_transform.c transforms a batch's vertices on the CPU, and
 * nv2a_soft.c, the software back end, draws from that state. Another back end
 * has nv2a_backend.h and nv2a_backend_services.h.
 */
#ifndef NV2A_EXEC_PRIVATE_H
#define NV2A_EXEC_PRIVATE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nv2a_backend.h"
#include "nv2a_backend_services.h"

/* ---- nv2a_pb_exec.c: the state ---- */

#define NV097_CLEAR_COLOR_MASK            0xF0   /* R,G,B,A bits */

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
#define NV_MAX_INDICES  65536
#define NV_MAX_INLINE   65536           /* dwords of INLINE_ARRAY per batch */
#define NV_FRAME_SURFACES 8             /* colour surfaces remembered per frame */

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* guest address of texel (0,0)  */
    uint32_t width, height;             /* from IMAGE_RECT               */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t addr_u, addr_v;            /* wrap mode per axis            */
    uint32_t palette;                   /* guest address of the CLUT, P8 */
    uint32_t levels;                    /* mip levels, from FORMAT       */
    uint32_t filter;                    /* SET_TEXTURE_FILTER            */
    uint32_t border;                    /* SET_TEXTURE_BORDER_COLOR      */
    int      border_color;              /* FORMAT: BORDER reads `border` */
    int      cube;                      /* FORMAT: six faces, not one    */
    int      valid;
} Texture;

typedef struct {
    VertexAttr attr[NV_VERTEX_ATTRS];
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint32_t   idx[NV_MAX_INDICES];     /* DRAW_ARRAYS starts are 24-bit */
    uint32_t   idx_count;
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
    uint32_t   inline_count;
    /* Current values of the immediate-mode attributes, and how many complete
     * vertices they have produced in this batch. */
    /* Immediate mode: every attribute's current value, as the SET_VERTEX
     * methods leave it. Writing attribute 0 (position) emits a vertex. */
    float      imm_attr[NV_VERTEX_ATTRS][4];
    uint16_t   imm_used;                /* attributes written since BEGIN */
    uint16_t   imm_lay;                 /* those each vertex carries (imm_emit_vertex) */
    uint8_t    imm_list[NV_VERTEX_ATTRS];   /* imm_lay's attributes, in order */
    uint32_t   imm_stride;              /* its dwords, 4 an attribute */
    int        imm_compact;             /* only those, not all 16 */
    int        imm_drawing;             /* draw_immediate's batch is handed over */
    uint32_t   imm_count;
    int        inline_active;
    int        batch_cut;               /* this batch ran into a limit above */
    uint32_t   draws, verts, nonzero_draws;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    /* The surface the last batch actually drew into. A double-buffered title
     * has already pointed color_offset at the next buffer and cleared it by
     * the time the flip arrives, so dumping the current one dumps the frame
     * that has not been drawn yet -- which is how a correctly rendered
     * sequence came out as 12 black BMPs. */
    uint32_t drawn_offset;
    /* ...and the shape of that surface. A title also draws into small
     * render targets (Burnout 3: 128x128 shadow/reflection maps, pitch 512),
     * often after the main scene, so "last surface drawn" alone picked one of
     * those and read it with the framebuffer's pitch: horizontal noise. The
     * biggest surface drawn since the last flip is the one being presented. */
    uint32_t drawn_pitch, drawn_x, drawn_y, drawn_w, drawn_h, drawn_bpp;
    uint32_t drawn_format;              /* its SET_SURFACE_FORMAT colour field */
    int drawn_stale;      /* set at a flip: the next draw starts a new frame */
    /* The colour surfaces drawn into since the last flip, each at its largest
     * clip: a swap that names its frame buffer picks its own among them. */
    struct {
        uint32_t offset, pitch, x, y, w, h, bpp, format;
    } frame_surf[NV_FRAME_SURFACES];
    uint32_t frame_surfs;
    uint32_t swap_fb;     /* the frame buffer D3D's swap method named */
    int swap_named;       /* ...since the last flip */
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;       /* real (anti-aliased) pixels */
    uint32_t clip_raw_h, clip_raw_v;    /* SET_SURFACE_CLIP_* as sent: logical */
    float    aa_sx, aa_sy;              /* anti-aliasing scale of the surface */
    uint32_t clear_color;
    uint32_t clears, unhandled_total;
    uint32_t flips;         /* FLIP_INCREMENT_WRITEs seen: frames, for the reports */
    uint32_t tris_drawn, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    uint32_t blend_equation, blend_color;
    uint32_t color_mask;        /* SET_COLOR_MASK: A<<24 R<<16 G<<8 B */
    /* Visibility tests (D3D's Begin/EndVisibilityTest): pixels that pass the
     * depth test while counting is on, reported by GET_REPORT. */
    uint32_t zpass_enable, zpass_count, reports;
    uint32_t blend_pairs[16];   /* sfactor<<16 | dfactor seen, for the report */
    int blend_npairs;
    Texture  texs[4];                   /* one per texture stage */
    /* Register combiners and the per-pixel state around them. rc_seen: the
     * title has programmed the combiners, so they decide every pixel's
     * colour; until then the old "stage 0 texel * diffuse" stands in. */
    Nv2aCombiner rc;
    int      rc_seen;
    uint32_t clip_plane_mode;           /* SET_SHADER_CLIP_PLANE_MODE */
    uint32_t alpha_test, alpha_func, alpha_ref;
    uint32_t fog_enable, fog_mode, fog_color;
    float    fog_param[2];
    /* Vertex programs (nv2a_vsh_interp.c) and the depth buffer, which
     * together are what a 3D scene needs and a 2D one never used. */
    uint32_t xf_mode;                   /* TRANSFORM_EXECUTION_MODE: 2 = program */
    uint32_t batches_program, verts_program, tris_behind;
    /* Where program-path triangles go, so "nothing drew" has a reason. */
    uint32_t xf_degenerate, xf_offscreen, xf_drawn;
    uint64_t xf_depth_fail, xf_pixels;
    float xf_min[3], xf_max[3];
    uint32_t xf_fmt[16];  /* attribute formats seen: type | size<<4 | slot<<8 */
    int xf_nfmt, xf_seeded;
    uint32_t depth_test, depth_func, depth_mask;
    uint32_t zeta_offset, zstencil_clear;
    /* SET_CLEAR_RECT_HORIZONTAL / _VERTICAL (x0 | x1 << 16, inclusive):
     * the area CLEAR_SURFACE covers on a swizzled surface (soft_clear).
     * clear_rect_set: bit 0 horizontal, bit 1 vertical sent; the rect
     * applies once both have been. */
    uint32_t clear_rect_h, clear_rect_v;
    int clear_rect_set;
    /* Fixed-function transform: the composite matrix (world * view *
     * projection * viewport, as D3D uploads it) and whether the title has
     * sent one. The viewport offset is the constant-file entry c[59]. */
    float    composite[16];
    int      composite_set;
    uint32_t batches_ffp;
} Nv2aExec;
extern Nv2aExec g_gpu;

/* The last value written to every Kelvin method, as the GPU's register file
 * would hold it. State the executor does not model explicitly (lights,
 * material colours, cull and clip state handed to a back end) is read from
 * here. */
extern uint32_t g_gpu_reg[0x2000 / 4];
static inline float reg_f(uint32_t method)
{
    float f;
    memcpy(&f, &g_gpu_reg[method / 4], 4);
    return f;
}

/* Formats whose dimensions come from the format word and whose coordinates
 * arrive normalised, rather than from a pitch and SET_TEXTURE_IMAGE_RECT with
 * coordinates in texels. Swizzled and block-compressed are both in this group,
 * and every place that used to test only for swizzled needs the pair. */
static inline int tex_size_from_format(uint32_t fmt)
{
    return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
}

/* NV097 primitive types.
 *
 * These are the operand of SET_BEGIN_END, where 0 is END and the list starts
 * at 1. They were each one too low, so every title's geometry was decomposed
 * as the primitive below the one it asked for -- a strip as a fan, a fan as
 * quads, and TRIANGLES, the one case whose vertex count must be a multiple
 * of three, as a strip.
 *
 * The vertex order says which numbering is right without taking a table on
 * trust: a strip arrives in Z order and a fan in cyclic order, and they only
 * line up with the primitive under this one. */
#define NV_PRIM_POINTS         1
#define NV_PRIM_LINES          2
#define NV_PRIM_LINE_LOOP      3
#define NV_PRIM_LINE_STRIP     4
#define NV_PRIM_TRIANGLES      5
#define NV_PRIM_TRIANGLE_STRIP 6
#define NV_PRIM_TRIANGLE_FAN   7
#define NV_PRIM_QUADS          8
#define NV_PRIM_QUAD_STRIP     9
#define NV_PRIM_POLYGON        10

/* Every distinct texture a batch was drawn with, and how many batches used it.
 *
 * The per-draw verbose print shows the first few draws of the first frame,
 * which is enough to see that texturing works at all and not enough to answer
 * "is a font page ever bound". This is the same shape as the unhandled-method
 * table below it: a small set, ranked, printed with the rest of the report. */
#define PB_EXEC_MAX_TEXTURES 64
typedef struct {
    uint32_t offset, color, width, height, batches;
} PbTexUse;
extern PbTexUse g_tex_use[PB_EXEC_MAX_TEXTURES];
extern int g_tex_use_count;

/* Swizzled colour surfaces (SURFACE_FORMAT type 2, log2 width/height in bits
 * 16-19/24-27): render-to-texture. The pixel at (x, y) lives at the same
 * Morton offset a swizzled texture of that size uses, so the texture sampler
 * reads back what was drawn. Written row-major instead, every render target a
 * title samples later comes back scrambled -- SSX 3 draws six 128x128 rider
 * shadow maps per frame and projects them onto the snow. g_swz_* are set with
 * the surface, before the batch's pixels. RECOMP_SWIZZLED_RT=0 writes
 * row-major. */
extern int g_swz_on;
extern uint32_t g_swz_mx, g_swz_my;
void nv2a_surface_swizzle_update(void);

/* Only while a batch is being handed over: outside it the index list and the
 * attribute table are not that batch's. */
extern int g_batch_handing_over;
extern int g_ftrace;            /* frame trace: 0 idle, 2 tracing, 3 done */
extern int g_flip_dumping;      /* every flip is dumped (RECOMP_FB_DUMP_FLIPS) */

/* ---- nv2a_pb_exec.c: guest memory and the surface drawn into ---- */

/* Is [addr, addr + bytes) guest memory? */
int nv2a_guest_span_ok(uint64_t addr, uint32_t bytes);
/* The guest address of an offset in a DMA object. */
uint32_t nv2a_dma_resolve(uint32_t offset);
/* Would writing [va, va + bytes) land on the title's image or a stack, or
 * outside guest memory? nv2a_surface_write_refused says so in the log, too:
 * `what` is what was not done. */
int nv2a_surface_hits_image(uint32_t va, uint32_t bytes);
int nv2a_surface_write_refused(uint32_t va, uint32_t bytes, const char *what);
/* The colour surface's bytes a pixel, 0 for a format not known. */
uint32_t nv2a_surface_bpp(void);
/* A 16-bit colour surface's pixel as 0x00RRGGBB, each part's low bits zero. */
static inline uint32_t unpack16(uint32_t t, uint32_t format)
{
    if (format == 1 || format == 2)
        return ((t & 0x7C00u) << 9) | ((t & 0x03E0u) << 6) | ((t & 0x001Fu) << 3);
    return ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5) | ((t & 0x001Fu) << 3);
}
/* The surface was drawn into: a flip shows the largest one. */
void nv2a_note_drawn(void);
/* RECOMP_FB_DUMP: the surface as a picture file. */
void nv2a_dump_surface_bmp(void);

/* ---- nv2a_transform.c ---- */

uint32_t nv2a_attr_elem_bytes(const VertexAttr *a);
/* Attribute `a` of vertex `index`, as floats; 0 if it cannot be read. */
int nv2a_fetch_attr(const VertexAttr *a, uint32_t index, float out[4]);
const VertexAttr *nv2a_color_attr(void);
const VertexAttr *nv2a_texcoord_attr(void);
int nv2a_fetch_texcoord(uint32_t index, float out[2]);
void nv2a_keep_last_values(void);
float nv2a_aa_scale_x(void);
float nv2a_aa_scale_y(void);
/* How the batch's vertices are transformed. */
int nv2a_batch_uses_program(void);
int nv2a_batch_is_ffp(void);
Nv2aTransform nv2a_batch_transform_kind(void);
/* Vertex `index` transformed; 0 if it cannot be. */
int nv2a_transform_vertex(uint32_t index, Nv2aVshOutput *out);

#endif /* NV2A_EXEC_PRIVATE_H */
