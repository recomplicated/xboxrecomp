/*
 * The Vulkan rasteriser through the executor: methods in, guest memory out.
 * Each check is a picture worked out by hand, except the combiners' and the
 * vertex programs', which are compared with the CPU's (nv2a_combiner.h,
 * nv2a_vsh_interp.h) over random programs.
 * Exit 77: no Vulkan here.
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nv2a_backend_services.h"
#include "nv2a_perf.h"
#include "guest_guard.h"
#include "nv2a_vk.h"
#include "nv2a_vk_api.h"
#include "nv2a_vk_pipeline_cache.h"
#include "nv2a_vk_pipelines.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_record.h"
#include "nv2a_vk_settings.h"
#include "nv2a_vk_smooth.h"
#include "nv2a_vk_tex.h"
#include "../../tools/texture_upscale/set.h"
#include "platform/host_log.h"
#include "platform/recomp_exit_hook.h"
#include "../d3d/d3d8_swizzle.h"
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <vulkan/vulkan_win32.h>
#if defined(XBOXRECOMP_IMGUI)
#include "nv2a_vk_panel.h"
#include "nv2a_late.h"
#include "nv2a_vk_menu.h"
#include "../../src/input/xinput_xbox.h"
#endif
#else
#include <sys/mman.h>
#include <unistd.h>
#define Sleep(ms) usleep((ms) * 1000)
#endif

#define MEM_BYTES 0x200000u
#define COLOR_AT  0x10000u
#define ZETA_AT   0x20000u
#define SMALL_AT  0x30000u
#define TEX_AT    0x40000u
#define POS_AT    0x50000u
#define UV_AT     0x51000u
#define BIG_AT    0xF0000u
#define PB_FMT_F(n, stride) (2u | (n) << 4 | (stride) << 8)
#define W 64
#define H 32

/* The GPU's addresses: the window's below MEM_BYTES, low memory's at LOW_AT. */
#define WINDOW_BYTES 0x4000000u
#define LOW_AT    0x200000u
#define LOW_BYTES 0x10000u
#define GUEST(at) (0x80000000u + (at))

static uint8_t *s_base, *s_mem;                 /* guest address 0; the window */
static void *s_tiled, *s_spare;
static int s_touch;                             /* all tests with TOUCH */
static int s_fail;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

#define NV2A_STUBS_MEM s_base
#define NV2A_STUBS_OWN_PHYS
#define NV2A_STUBS_OWN_HOST_FRAME
#define NV2A_STUBS_OWN_CLOCK
#define NV2A_STUBS_OWN_REGS
#include "../common/nv2a_exec_stubs.h"
int xbox_mem2_phys_to_guest(uint32_t pa, uint32_t *va)
{
    if (!pa || pa >= MEM_BYTES)
        return 0;
    *va = GUEST(pa);
    return 1;
}
int xbox_ContiguousViews(void **window, void **tiled, size_t *tiled_bytes,
                         void **spare, size_t *bytes)
{
    *window = s_mem;
    *tiled = s_tiled;
    *spare = s_spare;
    *tiled_bytes = *bytes = WINDOW_BYTES;
    return s_spare != NULL;
}
static unsigned s_windowed;                      /* from guest memory */
static int s_external = -1;
/* As host_window.c: the host's window takes a frame unless a renderer owns it. */
void xbox_HostFrameDone(const HostFrame *f)
{
    if (f->va && !(s_external & 1))
        s_windowed++;
}
void xbox_HostFrameDrawing(const HostFrame *f) { (void)f; }
static volatile unsigned s_vblanks;
uint32_t xbox_VblankCount(void) { return s_vblanks; }
static int s_wide;
int xbox_DisplayIsWide(void) { return s_wide; }
static int s_console_wide = -1, s_full;
void xbox_SetVideoWidescreen(int on) { s_console_wide = on; }
int xbox_FramebufferWindowFullscreen(int on)
{
    if (on >= 0)
        s_full = on;
    return s_full;
}
void xbox_HostSleepNs(uint64_t ns) { (void)ns; Sleep(1); }
static void *s_window;
void *xbox_FramebufferWindowHandle(void) { return s_window; }
#if defined(__ANDROID__)
struct ANativeWindow *xbox_AndroidWindowAcquire(void) { return NULL; }
int xbox_AndroidWindowIs(struct ANativeWindow *w) { (void)w; return 0; }
#endif
void xbox_FramebufferWindowSetExternal(int on) { s_external = on; }
/* As host_window.c: at once when the window is open, else when it opens. */
static void (*volatile s_on_open)(void *hwnd);
void xbox_FramebufferWindowOnOpen(void (*fn)(void *hwnd))
{
    s_on_open = fn;
    if (fn && s_window)
        fn(s_window);
}
static int (*s_on_key)(unsigned key);
void xbox_FramebufferWindowOnKey(int (*fn)(unsigned key)) { s_on_key = fn; }
static int (*s_on_input)(unsigned message, uintptr_t w, intptr_t l);
void xbox_FramebufferWindowOnInput(int (*fn)(unsigned message, uintptr_t w, intptr_t l))
{
    s_on_input = fn;
}
static int s_input_overlay = -1, s_keys_cleared;
void xbox_InputSetOverlay(int on) { s_input_overlay = on; }
void xbox_InputKeysClear(void) { s_keys_cleared++; }
/* The menu's pad: the buttons held, in bAnalogButtons' order, then the D-pad's. */
static volatile unsigned s_pad, s_pad_shut;
#if defined(XBOXRECOMP_IMGUI)
int xbox_InputMenuPad(XBOX_GAMEPAD *out, int shut)
{
    int i;

    memset(out, 0, sizeof *out);
    s_pad_shut += shut != 0;
    if (shut)
        return 1;
    for (i = 0; i < 8; i++)
        out->bAnalogButtons[i] = s_pad >> i & 1 ? 255 : 0;
    out->wButtons = (WORD)(s_pad >> 8);
    return 1;
}
#endif
static int (*s_pad_menu)(void);
void xbox_PadMenuHandler(int (*menu)(void)) { s_pad_menu = menu; }
static volatile int s_pad_used;
int xbox_InputPadUsed(void) { return s_pad_used; }
static volatile int s_focused = 1, s_pad_ignored;
int xbox_InputFocused(void) { return s_focused; }
int xbox_InputPadIgnored(void) { return s_pad_ignored; }
int xbox_PadMenuOn(void) { return 1; }
/* The video overlay: a rectangle over what has the key's colour. */
static volatile int s_overlay;
static volatile unsigned s_overlaid;
static volatile long s_seen_count, s_overlaid_seen;  /* pictures in the window; then */
static uint32_t s_under[640 * 480], s_over_color;
int xbox_FramebufferOverlayState(void) { return s_overlay == 3 ? 2 : s_overlay; }
void xbox_FramebufferOverlay(uint32_t *rgb)
{
    uint32_t x, y;

    memcpy(s_under, rgb, sizeof s_under);
    if (s_overlay == 2 || s_overlay == 1)
        for (y = 8; y < 300; y++)
            for (x = 16; x < 320; x++)
                if ((rgb[y * 640 + x] & 0xFFFFFFu) != 0x102030)
                    rgb[y * 640 + x] = s_over_color;
    s_overlay = s_overlay == 3 ? 0 : 1;         /* 3: it ends; else as it was */
    s_overlaid_seen = s_seen_count;
    s_overlaid++;
}
/* The display palette (nv2a_mmio_hook.h): entries written, 0 for none. */
static uint8_t s_palette[256 * 3];
static volatile uint32_t s_palette_written;
uint32_t nv2a_hook_palette_snapshot(uint8_t rgb[256 * 3])
{
    memcpy(rgb, s_palette, sizeof s_palette);
    return s_palette_written;
}
static uint64_t s_clock;
uint64_t xbox_HostNowNs(void) { return s_clock += 1000; }
/* PFIFO's hash table register (0: at RAMIN, 4 KB) and RAMIN, for test_blits's
 * objects. */
#define RAMIN 0x700000u
static uint32_t s_ramht_reg, s_ramin[0x2000 / 4];
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    if (offset == 0x002210)
        return &s_ramht_reg;
    if (offset >= RAMIN && offset - RAMIN < sizeof s_ramin)
        return &s_ramin[(offset - RAMIN) / 4];
    return NULL;
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n);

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

static uint32_t word(uint32_t at)
{
    uint32_t v;
    memcpy(&v, s_mem + at, 4);
    return v;
}

static uint32_t pixel(uint32_t x, uint32_t y) { return word(COLOR_AT + y * W * 4 + x * 4); }

/* Each channel within `by`. */
static int close_to(uint32_t a, uint32_t b, int by)
{
    unsigned i;

    for (i = 0; i < 32; i += 8)
        if (abs((int)((a >> i) & 0xFF) - (int)((b >> i) & 0xFF)) > by)
            return 0;
    return 1;
}

static void surface(uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format)
{
    method(0x0200, w << 16);
    method(0x0204, h << 16);
    method(0x0208, format);
    method(0x020C, pitch | pitch << 16);
    method(0x0210, offset);
    method(0x0214, ZETA_AT);
}

static void main_surface(void)
{
    surface(COLOR_AT, W, H, W * 4, 0x0128);      /* A8R8G8B8, Z24S8, pitch */
}

static void clear(uint32_t argb)
{
    method(0x1D90, argb);
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 0xF3);
}

static void flip(void) { method(0x0130, 0); }

/* A rectangle in surface pixels, corners in D3D's clockwise order. */
static float s_quad_w = 1.0f;

static void quad(float x0, float y0, float x1, float y1, float z, float u1, float v1)
{
    const float w = s_quad_w;
    const float p[16] = { x0, y0, z, w,  x1, y0, z, w,  x1, y1, z, w,  x0, y1, z, w };
    const float t[8]  = { 0, 0,  u1, 0,  u1, v1,  0, v1 };
    unsigned i;

    for (i = 0; i < 16; i++)
        put_float(POS_AT + 4 * i, p[i]);
    for (i = 0; i < 8; i++)
        put_float(UV_AT + 4 * i, t[i]);
    method(0x17FC, 8);
    method(0x1810, 3u << 24);
    method(0x17FC, 0);
}

static void diffuse(uint32_t argb)
{
    unsigned i;

    for (i = 0; i < 4; i++)
        method_float(0x1A00 + 16 * 3 + 4 * i,
                     (float)((argb >> (i == 3 ? 24 : 16 - 8 * i)) & 0xFF) / 255.0f);
}

static void rect(float x0, float y0, float x1, float y1, uint32_t argb)
{
    diffuse(argb);
    quad(x0, y0, x1, y1, 0, 1, 1);
}

/* The final combiner alone: the primary colour, or texture 0. */
static void pass(uint32_t reg)
{
    method(0x1E60, 1);
    method(0x0260, 0);                           /* ALPHA_ICW 0 */
    method(0x0AC0, 0);
    method(0x0AA0, 0);
    method(0x1E40, 0);
    method(0x0288, reg);                         /* D: the register's RGB */
    method(0x028C, (reg | 0x10u) << 8);          /* G: its alpha */
}

static void setup(void)
{
    static const uint32_t attr[4] = { 0, 3, 4, 9 };
    unsigned i;

    main_surface();
    /* A vertex program that hands every attribute on: positions are surface
     * pixels. (The executor's fixed function has no secondary colour.) */
    method(0x1E94, 2);
    method(0x1E9C, 0);
    for (i = 0; i < 4; i++) {
        method(0x0B00, 0);
        method(0x0B04, 1u << 21 | 0x1Bu | attr[i] << 9);     /* MOV o[], v[] */
        method(0x0B08, 2u << 26);
        method(0x0B0C, 0xFu << 12 | 1u << 11 | attr[i] << 3 | (i == 3));
    }
    method(0x1EA0, 0);
    method_float(0x0394, 0.0f);
    method_float(0x0398, 16777215.0f);
    method(0x1720, POS_AT);
    method(0x1760, PB_FMT_F(4u, 16u));
    method(0x1720 + 4 * 9, UV_AT);
    method(0x1760 + 4 * 9, PB_FMT_F(2u, 8u));
    method(0x0358, 0x01010101u);
    method(0x0344, 1);
    method(0x0348, 0);
    method(0x0350, 0x8006);
    method(0x0354, 0x207);
    method(0x1E70, 0);
    method(0x03B8, 1);                           /* specular colours, alpha and all */
    method(0x0294, 0x20001u);
    pass(4);
}

static void test_clear(void)
{
    clear(0xFF102030u);
    flip();
    CHECK(pixel(0, 0) == 0xFF102030u && pixel(W - 1, H - 1) == 0xFF102030u);
    method(0x1D90, 0x80FFEEDDu);
    method(0x1D94, 0x20);                        /* green alone */
    flip();
    CHECK(pixel(5, 5) == 0xFF10EE30u);
    method(0x1D98, 8u | 15u << 16);              /* columns 8-15, rows 4-5 */
    method(0x1D9C, 4u | 5u << 16);
    method(0x1D90, 0x01020304u);
    method(0x1D94, 0xF0);
    method(0x1D98, (W - 1u) << 16);
    method(0x1D9C, (H - 1u) << 16);
    flip();
    CHECK(pixel(8, 4) == 0x01020304u && pixel(15, 5) == 0x01020304u);
    CHECK(pixel(7, 4) == 0xFF10EE30u && pixel(16, 5) == 0xFF10EE30u);
    CHECK(pixel(8, 3) == 0xFF10EE30u && pixel(8, 6) == 0xFF10EE30u);
}

/* Exactly the pixels whose centres are inside. */
static void test_coverage(void)
{
    uint32_t x, y, wrong = 0;

    clear(0xFF000000u);
    rect(4, 3, 12, 9, 0xFFFF8000u);
    rect(20.4f, 3, 24.6f, 9, 0xFF00FF00u);       /* centres 20.5 .. 24.5 */
    flip();
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t want = y >= 3 && y < 9 ? x >= 4 && x < 12 ? 0xFFFF8000u
                          : x >= 20 && x < 25 ? 0xFF00FF00u : 0xFF000000u : 0xFF000000u;
            wrong += pixel(x, y) != want;
        }
    CHECK(wrong == 0);
}

/* No depth buffer and a 16-bit depth format, with the clip range at 24 bits:
 * a depth past 65535 but within the range is drawn, one past the range cut. */
static void test_depth_past_format(void)
{
    flip();
    clear(0xFF000000u);
    surface(COLOR_AT, W, H, W * 4, 0x0118);      /* A8R8G8B8, Z16, pitch */
    method(0x0214, 0);                           /* no depth buffer */
    method(0x030C, 0);
    diffuse(0xFF00FF00u);
    quad(0, 0, 4, 4, 8388608.0f, 1, 1);          /* 2^23 */
    diffuse(0xFFFF0000u);
    quad(4, 0, 8, 4, 20000000.0f, 1, 1);         /* past SET_CLIP_MAX */
    flip();
    CHECK(pixel(1, 1) == 0xFF00FF00u && pixel(5, 1) == 0xFF000000u);
    main_surface();
    flip();
}

static void test_depth(void)
{
    clear(0xFF000000u);
    method(0x030C, 1);
    method(0x0354, 0x201);                       /* less */
    method(0x035C, 1);
    diffuse(0xFFFF0000u);
    quad(0, 0, 8, 8, 8000000.0f, 1, 1);
    diffuse(0xFF00FF00u);
    quad(4, 0, 12, 8, 9000000.0f, 1, 1);         /* behind */
    diffuse(0xFF0000FFu);
    quad(0, 4, 8, 12, 7000000.0f, 1, 1);         /* in front */
    method(0x035C, 0);
    diffuse(0xFFFFFFFFu);
    quad(30, 0, 34, 4, 10.0f, 1, 1);             /* drawn, not written */
    diffuse(0xFF00FFFFu);
    quad(30, 0, 34, 4, 20.0f, 1, 1);
    method(0x030C, 0);
    flip();
    CHECK(pixel(2, 2) == 0xFFFF0000u && pixel(6, 2) == 0xFFFF0000u);
    CHECK(pixel(10, 2) == 0xFF00FF00u);
    CHECK(pixel(2, 6) == 0xFF0000FFu && pixel(2, 10) == 0xFF0000FFu);
    CHECK(pixel(31, 1) == 0xFF00FFFFu);
    method(0x0354, 0x207);
}

/* Z24 and Z16 as floating point (SET_CONTROL0): what is nearer, and the clear
 * value's meaning. */
static void test_float_depth(void)
{
    static const struct { uint32_t format, clear; float near_to, far_from; } k[] = {
        /* 2^100 and 1.5 * 2^64 as 8 and 16 bits; 2 + 2 * 0x555 / 0x1000 as 4 and 12. */
        { 0x0128, 0xE30000FFu, 1.2e30f, 1.3e30f },
        { 0x0128, 0xBF8000FFu, 2.74e19f, 2.79e19f },
        { 0x0118, 0x8555,      2.66f,   2.67f },
        { 0x0118, 0xFFFF,      511.9f,  512.0f },
    };
    unsigned i;

    method(0x0290, 0x1000);
    method(0x0354, 0x201);                       /* less */
    method(0x035C, 1);
    method(0x030C, 1);
    for (i = 0; i < 4; i++) {
        surface(COLOR_AT, W, H, W * 4, k[i].format);
        method(0x1D90, 0xFF000000u);
        method(0x1D8C, k[i].clear);
        method(0x1D94, 0xF3);
        diffuse(0xFFFF0000u);
        quad(0, 0, 8, 8, k[i].near_to, 1, 1);
        diffuse(0xFF00FF00u);
        quad(10, 0, 18, 8, k[i].far_from, 1, 1);
        diffuse(0xFF0000FFu);
        quad(4, 0, 8, 8, k[i].near_to * 0.5f, 1, 1);
        diffuse(0xFFFFFFFFu);
        quad(0, 0, 8, 8, k[i].near_to * 0.75f, 1, 1);
        flip();
        CHECK(pixel(2, 2) == 0xFFFFFFFFu && pixel(6, 2) == 0xFF0000FFu);
        CHECK(pixel(12, 2) == 0xFF000000u);
    }
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
    method(0x0290, 0);
    main_surface();
}

static void test_stencil(void)
{
    clear(0xFF000000u);
    method(0x032C, 1);
    method(0x0360, 0xFF);
    method(0x0364, 0x207);                       /* always, replace by 5 */
    method(0x0368, 5);
    method(0x036C, 0xFF);
    method(0x0370, 0x1E00);
    method(0x0374, 0x1E00);
    method(0x0378, 0x1E01);
    method(0x0358, 0);                           /* no colour */
    rect(0, 0, 8, 8, 0xFFFFFFFFu);
    method(0x0358, 0x01010101u);
    method(0x0364, 0x202);                       /* equal */
    method(0x0378, 0x1E00);
    rect(4, 0, 12, 8, 0xFFFF0000u);
    method(0x0368, 0x15);
    method(0x036C, 0x0F);                        /* 5 and 0x15 agree here */
    rect(0, 4, 4, 8, 0xFF00FF00u);
    method(0x032C, 0);
    flip();
    CHECK(pixel(2, 2) == 0xFF000000u && pixel(6, 2) == 0xFFFF0000u);
    CHECK(pixel(10, 2) == 0xFF000000u && pixel(2, 6) == 0xFF00FF00u);
}

static void triangle(int clockwise, float x)
{
    const float p[3][2] = { { x, 0 }, { x + 8, 0 }, { x, 8 } };
    unsigned i;

    for (i = 0; i < 3; i++) {
        const float *v = p[clockwise ? i : 2 - i];
        put_float(POS_AT + 16 * i, v[0]);
        put_float(POS_AT + 16 * i + 4, v[1]);
        put_float(POS_AT + 16 * i + 8, 0);
        put_float(POS_AT + 16 * i + 12, 1);
    }
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
}

/* Clockwise on screen (y down) is GL_CW. */
static void test_cull(void)
{
    diffuse(0xFFFFFFFFu);
    clear(0xFF000000u);
    method(0x0308, 1);
    method(0x039C, 0x405);                       /* back */
    method(0x03A0, 0x900);                       /* clockwise is front */
    triangle(1, 0);
    triangle(0, 10);
    method(0x03A0, 0x901);
    triangle(1, 20);
    triangle(0, 30);
    method(0x039C, 0x404);                       /* front */
    triangle(1, 40);
    triangle(0, 50);
    method(0x0308, 0);
    flip();
    CHECK(pixel(1, 1) == 0xFFFFFFFFu && pixel(11, 1) == 0xFF000000u);
    CHECK(pixel(21, 1) == 0xFF000000u && pixel(31, 1) == 0xFFFFFFFFu);
    CHECK(pixel(41, 1) == 0xFFFFFFFFu && pixel(51, 1) == 0xFF000000u);

    clear(0xFF000000u);                          /* still so as the offset goes on and off */
    method(0x0308, 1);
    method(0x039C, 0x405);
    method(0x03A0, 0x900);
    triangle(1, 0);
    method(0x0338, 1);
    triangle(0, 10);
    triangle(1, 20);
    method(0x0338, 0);
    triangle(0, 30);
    triangle(1, 40);
    method(0x0308, 0);
    flip();
    CHECK(pixel(1, 1) == 0xFFFFFFFFu && pixel(11, 1) == 0xFF000000u);
    CHECK(pixel(21, 1) == 0xFFFFFFFFu && pixel(31, 1) == 0xFF000000u);
    CHECK(pixel(41, 1) == 0xFFFFFFFFu);
}

static void test_blend(void)
{
    clear(0xFF204060u);
    method(0x0304, 1);
    method(0x0344, 0x302);                       /* src alpha, 1 - src alpha */
    method(0x0348, 0x303);
    rect(0, 0, 8, 8, 0x80FF0000u);
    method(0x0344, 1);                           /* one, one */
    method(0x0348, 1);
    rect(10, 0, 18, 8, 0x00102030u);
    method(0x0350, 0x800B);                      /* dst - src */
    rect(20, 0, 28, 8, 0x00102030u);
    method(0x0350, 0x8006);
    method(0x0344, 0x8001);                      /* constant colour, zero */
    method(0x0348, 0);
    method(0x034C, 0xFF804020u);
    rect(30, 0, 38, 8, 0xFFFFFFFFu);
    method(0x0304, 0);
    method(0x0358, 0x00010000u);                 /* red alone */
    rect(40, 0, 48, 8, 0x00FFFFFFu);
    method(0x0358, 0x01010101u);
    method(0x0344, 1);
    flip();
    CHECK(close_to(pixel(2, 2), 0xBF90202Fu, 2));
    CHECK(close_to(pixel(12, 2), 0xFF306090u, 1));
    CHECK(close_to(pixel(22, 2), 0xFF102030u, 1));
    CHECK(close_to(pixel(32, 2), 0xFF804020u, 1));
    CHECK(pixel(42, 2) == 0xFFFF4060u);
}

/* SET_LOGIC_OP: all sixteen, of 0xC and 0xA in every digit; what is blended
 * does not count. */
static void test_logic(void)
{
    /* From CLEAR: clear, and, and reverse, copy, and inverted, noop, xor, or,
     * nor, equiv, invert, or reverse, copy inverted, or inverted, nand, set. */
    static const uint32_t want[16] = { 0x0, 0x8, 0x4, 0xC, 0x2, 0xA, 0x6, 0xE,
                                       0x1, 0x9, 0x5, 0xD, 0x3, 0xB, 0x7, 0xF };
    unsigned i;

    for (i = 0; i < 16; i++) {
        clear(0xAAAAAAAAu);
        method(0x0304, 1);
        method(0x0344, 0);
        method(0x0348, 1);
        method(0x17BC, 1);
        method(0x17C0, 0x1500 + i);
        rect(0, 0, 8, 8, 0xCCCCCCCCu);
        method(0x17BC, 0);
        method(0x0304, 0);
        method(0x0344, 1);
        method(0x0348, 0);
        rect(10, 0, 18, 8, 0xCCCCCCCCu);
        flip();
        CHECK(pixel(2, 2) == want[i] * 0x11111111u && pixel(12, 2) == 0xCCCCCCCCu);
    }
}

static void test_alpha(void)
{
    unsigned i;

    clear(0xFF000000u);
    method(0x0300, 1);
    method(0x033C, 0x204);                       /* greater than 0x80 */
    method(0x0340, 0x80);
    rect(0, 0, 8, 8, 0x80FFFFFFu);
    rect(10, 0, 18, 8, 0x81FFFFFFu);
    method(0x0300, 0);
    flip();
    CHECK(pixel(2, 2) == 0xFF000000u && pixel(12, 2) == 0x81FFFFFFu);

    /* With no colour written, blending on or a logic op: the depth is, where it passes. */
    for (i = 0; i < 3; i++) {
        clear(0xFF102030u);
        method(0x0300, 1);
        method(0x030C, 1);
        method(0x035C, 1);
        method(0x0354, 0x201);
        method(0x0358, 0);
        method(0x0304, i == 1);
        method(0x0344, 1);
        method(0x0348, 1);
        method(0x17BC, i == 2);
        method(0x17C0, 0x1503);                  /* copy */
        rect(0, 0, 8, 8, 0x80FFFFFFu);
        rect(10, 0, 18, 8, 0x81FFFFFFu);
        flip();
        CHECK(pixel(2, 2) == 0xFF102030u && pixel(12, 2) == 0xFF102030u);
        method(0x0300, 0);
        method(0x0304, 0);
        method(0x17BC, 0);
        method(0x0358, 0x01010101u);
        rect(0, 0, 18, 8, 0xFF00FF00u);          /* as near: not where there is a depth */
        flip();
        CHECK(pixel(2, 2) == 0xFF00FF00u && pixel(12, 2) == 0xFF102030u);
    }
    method(0x030C, 0);
    method(0x035C, 0);
    setup();
}

/* ---- visibility tests ---- */

#define REPORT_AT 0x60000u

extern void nv2a_pb_exec_idle(void);
extern void nv2a_pb_exec_memory_freed(uint32_t va, uint32_t bytes);

static void count_on(void)
{
    method(0x17C8, 1);
    method(0x17CC, 1);
}

static void ask(uint32_t n)
{
    memset(s_mem + REPORT_AT + 16 * n, 0xFF, 16);
    method(0x17CC, 0);
    method(0x17D0, 1u << 24 | (REPORT_AT + 16 * n));
}

static int answered(uint32_t n) { return word(REPORT_AT + 16 * n + 12) == 0; }

/* As a title waits for it: what it asked is all that was sent. */
static uint32_t answer(uint32_t n)
{
    unsigned ms;

    nv2a_pb_exec_idle();
    for (ms = 0; ms < 2000 && !answered(n); ms++)
        Sleep(1);
    CHECK(answered(n));
    return word(REPORT_AT + 16 * n + 8);
}

/* ---- when the back end submits (docs/technical/nv2a-vulkan-submits.md) ----
 * Each needs a switch read at start: main() sets it when the test runs on its
 * own, and it does nothing otherwise. */

extern void nv2a_pb_exec_idle_poll(void);

/* The executor's idle passes, until the answer is in. */
static int answered_polling(uint32_t n)
{
    unsigned ms;

    for (ms = 0; ms < 2000 && !answered(n); ms++) {
        nv2a_pb_exec_idle_poll();
        Sleep(1);
    }
    return answered(n);
}

/* A submit switch is on: unset (its default) when it has one, or above 0. */
static int switch_on(const char *name, int has_default)
{
    const char *e = getenv(name);

    return e ? atoi(e) > 0 : has_default;
}

/* RECOMP_NV2A_REPORT_QUIET_US, by default: not when the walk catches up, once
 * it is quiet. */
static void test_report_quiet(void)
{
    Nv2aVkStats was, st;

    if (!switch_on("RECOMP_NV2A_REPORT_QUIET_US", 1))
        return;
    flip();
    clear(0xFF000000u);
    nv2a_vk_stats(&was);
    count_on();
    rect(0, 0, 10, 10, 0xFFFFFFFFu);
    ask(0);
    nv2a_pb_exec_idle();
    nv2a_vk_stats(&st);
    CHECK(st.early == was.early);                /* not yet */
    CHECK(answered_polling(0) && word(REPORT_AT + 8) == 100);
    nv2a_vk_stats(&st);
    CHECK(st.early == was.early + 1 && st.flushes == was.flushes);
    flip();
}

/* RECOMP_NV2A_SUBMIT_AGE_US: an answer nobody waits for still comes. */
static void test_rhythm_age(void)
{
    Nv2aVkStats was, st;

    if (!switch_on("RECOMP_NV2A_SUBMIT_AGE_US", 0) || switch_on("RECOMP_NV2A_REPORT_QUIET_US", 1))
        return;
    flip();
    clear(0xFF000000u);
    nv2a_vk_stats(&was);
    count_on();
    rect(0, 0, 10, 10, 0xFFFFFFFFu);
    ask(0);
    CHECK(answered_polling(0) && word(REPORT_AT + 8) == 100);
    nv2a_vk_stats(&st);
    CHECK(st.rhythm_age >= was.rhythm_age + 1 && st.early == was.early);
    flip();
}

/* RECOMP_NV2A_SUBMIT_DRAWS=4: a submission every 4 draws, until the frame's
 * slots for it are used; never a wait, and the picture as drawn. */
static void test_rhythm_draws(void)
{
    Nv2aVkStats was, st;
    uint32_t i;

    if (!switch_on("RECOMP_NV2A_SUBMIT_DRAWS", 0))
        return;
    flip();
    nv2a_vk_stats(&was);
    for (i = 0; i < 4; i++)
        rect(0, 0, 4, 4, 0xFF000000u | i);
    nv2a_vk_stats(&st);
    CHECK(st.rhythm_draws == was.rhythm_draws + 1);
    for (i = 0; i < 80; i++)
        rect((float)(i % 8), 0, (float)(i % 8) + 1, 1, 0xFF000000u | i);
    nv2a_vk_stats(&st);
    CHECK(st.rhythm_draws == was.rhythm_draws + 11);    /* 16 slots, 4 kept */
    CHECK(st.rhythm_capped == was.rhythm_capped + 1);
    CHECK(st.flushes == was.flushes);
    count_on();                                  /* a report still has room */
    rect(10, 10, 12, 12, 0xFFFFFFFFu);
    ask(0);
    CHECK(answer(0) == 4);
    flip();
    CHECK(pixel(7, 0) == (0xFF000000u | 79) && pixel(0, 0) == (0xFF000000u | 72));
}

static void test_reports(void)
{
    Nv2aVkStats was, st;
    uint32_t i, wrong = 0;

    flip();
    clear(0xFF000000u);
    nv2a_vk_stats(&was);
    count_on();
    rect(0, 0, 10, 10, 0xFFFFFFFFu);
    ask(0);
    CHECK(!answered(0));                         /* nothing was submitted */
    nv2a_pb_exec_idle();
    nv2a_pb_exec_idle();                         /* told once */
    CHECK(answer(0) == 100);
    nv2a_vk_stats(&st);
    CHECK(st.reports == was.reports + 1 && st.early == was.early + 1);
    CHECK(st.flushes == was.flushes);

    /* The frame goes on, and its picture has both halves. */
    rect(20, 0, 24, 4, 0xFF00FF00u);             /* not counted */
    count_on();
    rect(30, 0, 34, 4, 0xFF0000FFu);
    rect(30, 8, 34, 10, 0xFF0000FFu);
    ask(1);
    method(0x17CC, 1);                           /* on, without a clear */
    rect(30, 12, 31, 13, 0xFF0000FFu);
    ask(2);
    CHECK(answer(2) == 25 && answer(1) == 24);
    CHECK(word(REPORT_AT + 16) < word(REPORT_AT + 32));  /* the times */
    count_on();
    ask(3);
    CHECK(answer(3) == 0);
    flip();
    CHECK(pixel(5, 5) == 0xFFFFFFFFu && pixel(22, 2) == 0xFF00FF00u);
    CHECK(pixel(32, 2) == 0xFF0000FFu && pixel(32, 9) == 0xFF0000FFu);

    /* Pixels that fail a test do not count, nor do clears; ones with no
     * colour written do. */
    clear(0xFF000000u);
    method(0x030C, 1);
    method(0x0354, 0x201);                       /* less */
    method(0x035C, 1);
    quad(0, 0, 8, 8, 8000000.0f, 1, 1);
    method(0x0358, 0);
    count_on();
    quad(4, 0, 12, 8, 9000000.0f, 1, 1);         /* half of it behind */
    ask(0);
    method(0x0358, 0x01010101u);
    method(0x030C, 0);
    method(0x0354, 0x207);
    count_on();
    method(0x0300, 1);
    method(0x033C, 0x204);
    method(0x0340, 0x80);
    rect(0, 16, 8, 24, 0x80FFFFFFu);             /* killed */
    rect(10, 16, 13, 24, 0x81FFFFFFu);
    method(0x0300, 0);
    method(0x1D90, 0x11223344u);
    method(0x1D94, 0x20);                        /* green alone: drawn */
    method(0x1D94, 0xF0);
    ask(1);
    CHECK(answer(1) == 24 && answer(0) == 32);

    /* Over a change of target, and over a flip. */
    count_on();
    rect(0, 0, 3, 3, 0xFFFFFFFFu);
    surface(SMALL_AT, 16, 16, 64, 0x0128);
    rect(0, 0, 4, 4, 0xFFFFFFFFu);
    main_surface();
    rect(0, 0, 5, 5, 0xFFFFFFFFu);
    flip();
    rect(0, 0, 6, 6, 0xFFFFFFFFu);
    ask(0);
    CHECK(answer(0) == 9 + 16 + 25 + 36);

    /* Turned off and on again, and cleared while on. */
    count_on();
    rect(0, 0, 3, 1, 0xFFFFFFFFu);
    method(0x17CC, 0);
    rect(0, 0, 9, 1, 0xFFFFFFFFu);
    method(0x17CC, 1);
    rect(0, 0, 4, 1, 0xFFFFFFFFu);
    ask(0);
    count_on();
    rect(0, 0, 9, 1, 0xFFFFFFFFu);
    method(0x17C8, 1);
    rect(0, 0, 5, 1, 0xFFFFFFFFu);
    ask(1);
    CHECK(answer(1) == 5 && answer(0) == 7);

    /* Not waited for: the frame goes on while the GPU has its first parts. */
    clear(0xFF000000u);
    for (i = 0; i < 8; i++) {
        count_on();
        rect(0, (float)i, (float)(i + 1), (float)(i + 1), 0xFFFFFFFFu);
        ask(i);
        nv2a_pb_exec_idle();
    }
    flip();
    for (i = 0; i < 8; i++)
        CHECK(answer(i) == i + 1 && pixel(i, i) == 0xFFFFFFFFu && pixel(i + 1, i) == 0xFF000000u);

    /* Many, each waited for in one frame: more than it has submissions. */
    for (i = 0; i < 40; i++) {
        count_on();
        rect(0, 0, (float)(i + 1), 2, 0xFFFFFFFFu);
        ask(0);
        wrong += answer(0) != 2 * (i + 1);
    }
    flip();
    /* Many at once: more than are kept track of, and more queries. */
    for (i = 0; i < 3000; i++) {
        count_on();
        rect(0, 0, 1 + (float)(i % 60), 1, 0xFFFFFFFFu);
        ask(i);
        if (i % 700 == 0)
            flip();
    }
    for (i = 0; i < 3000; i++)
        wrong += answer(i) != 1 + i % 60;
    count_on();
    for (i = 0; i < 5000; i++) {
        surface(i & 1 ? SMALL_AT : COLOR_AT, 16, 16, 64, 0x0128);
        rect(0, 0, i < 4096 ? 1.0f : 2.0f, 1, 0xFFFFFFFFu);
    }
    main_surface();
    ask(0);
    CHECK(answer(0) == 4096 + 904 * 2);
    CHECK(wrong == 0);

    /* Asked, and the memory freed before the answer. */
    count_on();
    rect(0, 0, 1, 1, 0xFFFFFFFFu);
    ask(0);
    ask(1);
    nv2a_pb_exec_memory_freed(GUEST(REPORT_AT), 16);
    CHECK(answer(1) == 1 && !answered(0));
    flip();
    memset(s_mem + REPORT_AT, 0, 16 * 3000);
}

/* Other layouts of the colour surface, and what reading them back gives. */
static void test_formats(void)
{
    uint32_t mx, my;
    uint16_t v;

    surface(SMALL_AT, 16, 16, 32, 0x0123);       /* R5G6B5 */
    clear(0xFF000000u);
    rect(2, 1, 4, 3, 0xFFFF8040u);
    flip();
    memcpy(&v, s_mem + SMALL_AT + 1 * 32 + 2 * 2, 2);
    CHECK(v == 0xFC08);
    memcpy(&v, s_mem + SMALL_AT + 1 * 32 + 4 * 2, 2);
    CHECK(v == 0);

    /* A8R8G8B8, swizzled, 16x16 */
    surface(SMALL_AT, 16, 16, 64, 0x0228u | 4u << 16 | 4u << 24);
    clear(0xFF000000u);
    rect(5, 9, 6, 10, 0xFF123456u);
    flip();
    xbox_swizzle_masks(16, 16, &mx, &my);
    CHECK(word(SMALL_AT + 4 * (swizzle_deposit(5, mx) | swizzle_deposit(9, my))) == 0xFF123456u);
    CHECK(word(SMALL_AT + 4 * (swizzle_deposit(9, mx) | swizzle_deposit(5, my))) == 0xFF000000u);
    main_surface();
}

/* One draw of one colour, dithered, into a surface of 2 bytes a pixel: each
 * channel of a 4x4 block has the two nearest values, as many of each as the
 * colour asks for. The channels' shifts and largest values are given. */
static void dithered(uint32_t format, const uint32_t shift[3], const uint32_t most[3])
{
    uint32_t level, c, x, y, wrong = 0, mixed = 0;

    surface(SMALL_AT, 16, 16, 32, format);
    for (level = 0; level < 256; level += 5) {
        rect(0, 0, 16, 16, 0xFF000000u | level * 0x010101u);
        flip();
        for (c = 0; c < 3; c++) {
            uint32_t low = level * most[c] / 255, total, sum = 0;

            for (y = 0; y < 8; y++)
                for (x = 0; x < 8; x++) {
                    uint16_t v, first;
                    uint32_t n;

                    memcpy(&v, s_mem + SMALL_AT + y * 32 + x * 2, 2);
                    memcpy(&first, s_mem + SMALL_AT + (y & 3) * 32 + (x & 3) * 2, 2);
                    n = (v >> shift[c]) & most[c];
                    wrong += n != low && n != low + 1;
                    wrong += v != first;
                    sum += n - low;
                }
            total = (level * most[c] % 255) * 64;       /* of 255 */
            wrong += abs((int)(sum * 255) - (int)total) > 2 * 255 + 2;
            wrong += total == 0 && sum != 0;
            mixed += sum != 0 && sum != 64;
        }
    }
    CHECK(wrong == 0 && mixed > 100);
    main_surface();
}

static void test_dither(void)
{
    static const uint32_t s565[3] = { 11, 5, 0 }, m565[3] = { 31, 63, 31 };
    static const uint32_t s555[3] = { 10, 5, 0 }, m555[3] = { 31, 31, 31 };
    uint32_t x, wrong = 0, v;

    method(0x0310, 1);
    dithered(0x0123, s565, m565);
    dithered(0x0121, s555, m555);

    /* Added to what is there: the sum is what is dithered. */
    surface(SMALL_AT, 16, 16, 32, 0x0123);
    clear(0xFF808080u);                          /* 16, 32, 16 */
    method(0x0304, 1);
    method(0x0344, 1);
    method(0x0348, 1);
    rect(0, 0, 16, 16, 0xFF040404u);             /* 0.486 of a step of blue */
    method(0x0304, 0);
    flip();
    for (x = 0, v = 0; x < 16; x++) {
        uint16_t p;

        memcpy(&p, s_mem + SMALL_AT + (x >> 2) * 32 + (x & 3) * 2, 2);
        wrong += (p & 31u) != 16 && (p & 31u) != 17;
        v += (p & 31u) - 16;
    }
    CHECK(wrong == 0 && v >= 7 && v <= 9);

    /* Eight bits have nothing to dither; off, one value. */
    main_surface();
    clear(0xFF000000u);
    rect(0, 0, 16, 16, 0xFF818283u);
    method(0x0310, 0);
    surface(SMALL_AT, 16, 16, 32, 0x0123);
    rect(0, 0, 16, 16, 0xFF141414u);             /* 2.43, 4.94, 2.43 */
    main_surface();
    flip();
    for (x = 0, wrong = 0; x < 16; x++) {
        uint16_t p;

        memcpy(&p, s_mem + SMALL_AT + (x >> 2) * 32 + (x & 3) * 2, 2);
        wrong += p != (2u << 11 | 5u << 5 | 2u);
        wrong += pixel(x & 3, x >> 2) != 0xFF818283u;
    }
    CHECK(wrong == 0);
}

/* A surface of 16 bits faded by a constant with a grey added, as the console rounds
 * it (a conformance title's results there). */
static uint32_t fade_level(uint32_t level, uint32_t bits, uint32_t by, uint32_t grey)
{
    uint32_t cut = 8 - bits, sum = (((level << cut) * by + 127) / 255 >> cut) + (grey >> cut);

    return sum < 1u << bits ? sum : (1u << bits) - 1;
}

static void fade_rows(uint32_t format)
{
    static const uint32_t bys[4] = { 0x86, 0x01, 0x80, 0xFE }, greys[3] = { 0, 7, 100 };
    int six = (format & 0xF) == 3;
    uint32_t x, i, j, n, wrong = 0;

    for (i = 0; i < 4; i++)
        for (j = 0; j < 3; j++) {
            uint32_t rb[64], gr[64];

            surface(SMALL_AT, 64, 2, 128, format);
            method(0x0304, 0);
            for (x = 0; x < 64; x++) {
                uint32_t five = x >> 1, r8 = five << 3 | five >> 2;
                uint32_t g8 = six ? x << 2 | x >> 4 : r8;

                rb[x] = five;
                gr[x] = six ? x : five;
                rect((float)x, 0, (float)x + 1, 2, 0xFF000000u | r8 << 16 | g8 << 8 | r8);
            }
            method(0x0304, 1);
            method(0x0344, 1);
            method(0x0348, 0x8003);
            method(0x034C, bys[i] << 24);
            for (n = 0; n < (j ? 1u : 12u); n++) {      /* again and again, to black */
                rect(0, 0, 64, 2, 0xFF000000u | greys[j] * 0x010101u);
                for (x = 0; x < 64; x++) {
                    rb[x] = fade_level(rb[x], 5, bys[i], greys[j]);
                    gr[x] = fade_level(gr[x], six ? 6 : 5, bys[i], greys[j]);
                }
            }
            method(0x0304, 0);
            main_surface();
            flip();
            for (x = 0; x < 128; x++) {
                uint32_t at = x & 63, want = six ? rb[at] << 11 | gr[at] << 5 | rb[at]
                                                 : rb[at] << 10 | gr[at] << 5 | rb[at];
                uint16_t p;

                memcpy(&p, s_mem + SMALL_AT + x * 2, 2);
                wrong += (six ? p : p & 0x7FFFu) != want;
            }
            if (i == 0 && j == 0)
                wrong += rb[63] != 0 || gr[63] != 0;
        }
    if (wrong)
        printf("fade, format %04X: %u wrong\n", format, wrong);
    CHECK(wrong == 0);
}

static void test_fade(void)
{
    int was = nv2a_vk_fade(1);

    fade_rows(0x0123);
    fade_rows(0x0121);
    nv2a_vk_fade(was);
}

static void bind_texture(uint32_t at, uint32_t color, uint32_t w_log2, uint32_t h_log2)
{
    method(0x1B00, at);
    method(0x1B04, 0x28u | color << 8 | 1u << 16 | w_log2 << 20 | h_log2 << 24);
    method(0x1B08, 0x00030303u);                 /* clamp */
    method(0x1B0C, 0x4003FFC0u);
    method(0x1B14, 0x01012000u);                 /* nearest */
    method(0x1E70, 1);
}

/* ---- where the time goes ---- */

/* The GPU's ms for a frame in two submissions. */
static double two_submissions(int first, int second)
{
    Nv2aVkStats was, st;

    flip();
    nv2a_vk_wait();
    nv2a_vk_stats(&was);
    count_on();
    while (first--)
        rect(0, 0, W, H, 0xFFFFFFFFu);
    ask(0);
    nv2a_pb_exec_idle();
    while (second--)
        rect(0, 0, W, H, 0xFFFFFFFFu);
    flip();
    nv2a_vk_wait();
    nv2a_vk_stats(&st);
    CHECK(st.early == was.early + 1);
    return st.gpu_ms - was.gpu_ms;
}

static void test_perf(void)
{
    Nv2aVkStats was, st;
    Nv2aPerfStats s;
    double sum = 0.0, all;
    int k;

    nv2a_perf_phase(NV2A_PERF_WORK);
    nv2a_perf_set(1);
    rect(0, 0, 8, 8, 0xFFFFFFFFu);
    flip();                                      /* starts it; not one of them */
    nv2a_vk_wait();
    nv2a_vk_stats(&was);
    for (k = 0; k < 4; k++) {
        clear(0xFF000000u);
        count_on();
        rect(0, 0, 8, 8, 0xFFFFFFFFu);
        ask(0);
        nv2a_pb_exec_idle();                     /* a submission of its own */
        rect(8, 0, 16, 8, 0xFFFFFFFFu);
        if (k == 1) {                            /* used nowhere else */
            method(0x17BC, 1);
            method(0x17C0, 0x1509);
            rect(0, 0, 1, 1, 0xFFFFFFFFu);
            method(0x17BC, 0);
        }
        if (k == 2) {
            pass(8);
            bind_texture(TEX_AT + 0x4000, 0x06, 5, 2);
            rect(0, 0, 1, 1, 0xFFFFFFFFu);
            method(0x1E70, 0);
            pass(4);
        }
        flip();
    }
    nv2a_vk_wait();
    nv2a_vk_stats(&st);
    nv2a_perf_stats(1e9, &s);
    CHECK(s.frames == 4 && s.gpu_frames == 4 && st.early == was.early + 4);
    all = st.gpu_ms - was.gpu_ms;
    CHECK(all > 0.0 && s.gpu * 4 > all * 0.999 && s.gpu * 4 < all * 1.001);
    for (k = 0; k < NV2A_PERF_PHASES; k++)
        sum += s.phase[k];
    CHECK(sum > s.avg * 0.999 && sum < s.avg * 1.001);
    CHECK(s.phase[NV2A_PERF_WORK] > 0.0 && s.phase[NV2A_PERF_SUBMIT] > 0.0);
    CHECK(s.phase[NV2A_PERF_HOLD] == 0.0 && s.phase[NV2A_PERF_TITLE] == 0.0);
    if (!s_touch) {
        CHECK(s.phase[NV2A_PERF_PIPELINES] > 0.0 && s.phase[NV2A_PERF_NEW_TEXTURES] > 0.0);
        CHECK(s.phase[NV2A_PERF_BACK] > 0.0);
        CHECK(s.phase[NV2A_PERF_GPU] == 0.0);   /* all the waits are the copies' */
    } else {
        CHECK(s.phase[NV2A_PERF_PIPELINES] == 0.0);  /* the first time made it */
        CHECK(s.phase[NV2A_PERF_BACK] == 0.0 && s.phase[NV2A_PERF_GPU] > 0.0);
    }
    CHECK(nv2a_perf_phase_is == NV2A_PERF_WORK && nv2a_perf_part_is == NV2A_PERF_COMMANDS);
    nv2a_perf_set(0);
    flip();
    nv2a_perf_phase(NV2A_PERF_TITLE);
    (void)pixel(0, 0);

    for (k = 0; k < 5; k++) {                   /* others use the GPU too */
        all = two_submissions(2000, 1);
        sum = two_submissions(1, 2000);
        if (sum > all / 4 && all > sum / 4)
            break;
    }
    CHECK(k < 5);
}

/* Texel for pixel: swizzled, and a linear surface drawn just before. */
static void test_texture(void)
{
    uint32_t x, y, mx, my, wrong = 0;

    xbox_swizzle_masks(8, 8, &mx, &my);
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            uint32_t v = 0xFF000000u | x << 20 | y << 12 | 0x55u;
            memcpy(s_mem + TEX_AT + 4 * (swizzle_deposit(x, mx) | swizzle_deposit(y, my)), &v, 4);
        }
    clear(0xFF000000u);
    pass(8);
    bind_texture(TEX_AT, 0x06, 3, 3);
    quad(0, 0, 8, 8, 0, 1, 1);

    /* A small target, sampled in the same frame. */
    method(0x1E70, 0);
    pass(4);
    surface(SMALL_AT, 16, 16, 64, 0x0128);
    method(0x1D90, 0xFF00FF00u);
    method(0x1D94, 0xF0);
    rect(0, 0, 4, 16, 0xFF0000FFu);
    main_surface();
    pass(8);
    bind_texture(SMALL_AT, 0x12, 0, 0);
    method(0x1B10, 64u << 16);
    method(0x1B1C, 16u << 16 | 16u);
    quad(20, 0, 36, 16, 0, 16, 16);
    flip();
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            wrong += pixel(x, y) != (0xFF000000u | x << 20 | y << 12 | 0x55u);
    CHECK(wrong == 0);
    CHECK(pixel(21, 3) == 0xFF0000FFu && pixel(25, 3) == 0xFF00FF00u);
    CHECK(pixel(37, 3) == 0xFF000000u);

    /* The title rewrites the texture between two frames. */
    for (x = 0; x < 64; x++) {
        uint32_t v = 0xFFABCDEFu;
        memcpy(s_mem + TEX_AT + 4 * x, &v, 4);
    }
    bind_texture(TEX_AT, 0x06, 3, 3);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    CHECK(pixel(3, 3) == 0xFFABCDEFu);
    method(0x1E70, 0);
    pass(4);
}

/* What the title writes into a surface after a flip stays, under what is
 * drawn next. */
static void test_cpu_writes(void)
{
    uint32_t v = 0xFF777777u;

    clear(0xFF000000u);
    rect(0, 0, 8, 8, 0xFFFF0000u);
    flip();
    memcpy(s_mem + COLOR_AT + 20 * 4, &v, 4);
    rect(10, 0, 12, 8, 0xFF00FF00u);
    flip();
    CHECK(pixel(2, 2) == 0xFFFF0000u && pixel(11, 2) == 0xFF00FF00u);
    CHECK(pixel(20, 0) == v);
}

static void test_lines_and_points(void)
{
    uint32_t x, n = 0;

    clear(0xFF000000u);
    diffuse(0xFFFFFFFFu);
    put_float(POS_AT, 4.5f); put_float(POS_AT + 4, 6.5f);
    put_float(POS_AT + 16, 20.5f); put_float(POS_AT + 20, 6.5f);
    method(0x17FC, 2);
    method(0x1810, 1u << 24);
    method(0x17FC, 0);
    put_float(POS_AT, 40.5f); put_float(POS_AT + 4, 10.5f);
    method(0x17FC, 1);
    method(0x1810, 0);
    method(0x17FC, 0);
    flip();
    for (x = 0; x < W; x++)
        n += pixel(x, 6) == 0xFFFFFFFFu;
    CHECK(n >= 15 && n <= 17);
    CHECK(pixel(40, 10) == 0xFFFFFFFFu);
}

/* How many of w by h pixels from (x, y) are not `back`. */
static unsigned painted(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t back)
{
    uint32_t i, n = 0;

    for (i = 0; i < w * h; i++)
        n += pixel(x + i % w, y + i / w) != back;
    return n;
}

static void corner(unsigned i, float x, float y)
{
    put_float(POS_AT + 16 * i, x);
    put_float(POS_AT + 16 * i + 4, y);
    put_float(POS_AT + 16 * i + 8, 0.0f);
    put_float(POS_AT + 16 * i + 12, 1.0f);
}

static void drawn_as(uint32_t prim, unsigned n)
{
    method(0x17FC, prim);
    method(0x1810, (n - 1) << 24);
    method(0x17FC, 0);
}

static void point_at(float x, float y)
{
    corner(0, x, y);
    drawn_as(1, 1);
}

static void test_sizes(void)
{
    uint32_t x, y, wrong = 0;

    clear(0xFF000000u);
    diffuse(0xFFFFFFFFu);
    method(0x043C, 4 * 8);
    point_at(8, 8);
    method(0x043C, 0x2F0);                       /* too large to be a size */
    point_at(20, 8);
    method(0x0380, 4 * 8);                       /* lines */
    corner(0, 32, 16);
    corner(1, 48, 16);
    drawn_as(2, 2);
    method(0x0380, 8);
    flip();
    CHECK(painted(0, 0, 15, 20, 0xFF000000u) == 16);
    CHECK(pixel(6, 6) == 0xFFFFFFFFu && pixel(9, 9) == 0xFFFFFFFFu);
    CHECK(painted(15, 0, 10, 20, 0xFF000000u) == 1);
    for (y = 0; y < H; y++)
        wrong += pixel(40, y) != (y >= 14 && y < 18 ? 0xFFFFFFFFu : 0xFF000000u);
    CHECK(wrong == 0);

    /* Smooth: what covers a pixel in part is blended in part. */
    for (x = 0; x < 3; x++) {
        clear(0xFF000000u);
        method(0x0304, 1);
        method(0x0344, 0x302);
        method(0x0348, 0x303);
        method(0x0320, x != 0);
        method(0x1D7C, x == 2 ? 0xFFFF0001u : 0xFFFF0000u);
        corner(0, 2, 2);
        corner(1, 50, 20);
        drawn_as(2, 2);
        method(0x0304, 0);
        method(0x0344, 1);
        method(0x0348, 0);
        method(0x0320, 0);
        flip();
        for (wrong = 0, y = 0; y < W * H; y++)
            wrong += pixel(y % W, y / W) != 0xFF000000u && pixel(y % W, y / W) != 0xFFFFFFFFu;
        CHECK((wrong > 30) == (x == 1) && painted(0, 0, W, H, 0xFF000000u) > 40);
    }

    /* Sprites: stage 3 reads the place in the point. */
    xbox_swizzle_masks(4, 4, &x, &y);
    for (wrong = 0; wrong < 16; wrong++) {
        uint32_t v = 0xFF000000u | (wrong & 3) << 20 | (wrong >> 2) << 12 | 0x55u;
        memcpy(s_mem + TEX_AT + 4 * (swizzle_deposit(wrong & 3, x) | swizzle_deposit(wrong >> 2, y)),
               &v, 4);
    }
    clear(0xFF000000u);
    bind_texture(TEX_AT, 0x06, 2, 2);
    for (x = 0x00; x < 0x40; x += 4)
        if (x != 0x24 && x != 0x1C)
            method(0x1BC0 + x, x == 0 ? TEX_AT : x == 4 ? 0x28u | 6u << 8 | 1u << 16 | 2u << 20 | 2u << 24
                   : x == 8 ? 0x00030303u : x == 0xC ? 0x4003FFC0u : x == 0x14 ? 0x01012000u : 0);
    method(0x1E70, 1u << 15);
    pass(11);
    method(0x031C, 1);
    method(0x043C, 8 * 8);
    point_at(10, 10);
    method(0x031C, 0);
    point_at(30, 10);                            /* not a sprite: texel 0, 0 */
    flip();
    for (wrong = 0, y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            wrong += pixel(6 + x, 6 + y) != (0xFF000000u | (x / 2) << 20 | (y / 2) << 12 | 0x55u);
            wrong += pixel(26 + x, 6 + y) != 0xFF000055u;
        }
    CHECK(wrong == 0);
    method(0x1E70, 0);
    method(0x043C, 8);
    pass(4);
}

/* SET_FRONT_POLYGON_MODE and SET_BACK_POLYGON_MODE. */
static void test_fill_modes(void)
{
    const uint32_t black = 0xFF000000u, white = 0xFFFFFFFFu;
    unsigned cull;

    diffuse(white);
    method(0x03A0, 0x900);                       /* clockwise is front */
    for (cull = 0; cull < 2; cull++) {
        clear(black);
        method(0x0308, cull);
        method(0x039C, 0x405);
        method(0x038C, 0x1B01);
        method(0x0390, 0x1B01);
        quad(2.5f, 2.5f, 12.5f, 12.5f, 0, 1, 1);
        corner(0, 22.5f, 2.5f);
        corner(1, 32.5f, 2.5f);
        corner(2, 22.5f, 12.5f);
        corner(3, 32.5f, 12.5f);
        drawn_as(9, 4);
        corner(0, 42.5f, 2.5f);
        corner(1, 52.5f, 2.5f);
        corner(2, 47.5f, 12.5f);
        drawn_as(10, 3);
        flip();
        CHECK(pixel(7, 2) == white && pixel(2, 7) == white && pixel(12, 7) == white
              && pixel(7, 12) == white);
        CHECK((pixel(7, 7) == white) == (cull == 1));   /* the diagonal */
        CHECK(pixel(27, 2) == white && pixel(22, 7) == white && pixel(32, 7) == white
              && pixel(27, 12) == white);
        CHECK((pixel(27, 7) == white) == (cull == 1));
        CHECK(pixel(47, 2) == white && pixel(47, 7) == black);
    }
    /* Corners only. */
    clear(black);
    method(0x0308, 0);
    method(0x038C, 0x1B00);
    method(0x0390, 0x1B00);
    quad(2, 2, 12, 12, 0, 1, 1);
    flip();
    CHECK(painted(0, 0, 20, 20, black) >= 4 && painted(0, 0, 20, 20, black) <= 8);
    CHECK(painted(5, 0, 5, 20, black) == 0 && painted(0, 5, 20, 5, black) == 0);
    /* Front faces filled, back faces as lines, and the other way round. */
    clear(black);
    method(0x038C, 0x1B02);
    method(0x0390, 0x1B01);
    triangle(1, 0);
    triangle(0, 10);
    method(0x038C, 0x1B01);
    method(0x0390, 0x1B02);
    triangle(1, 20);
    triangle(0, 30);
    method(0x0308, 1);                           /* what is culled is not drawn */
    triangle(0, 40);
    method(0x0308, 0);
    flip();
    CHECK(pixel(2, 2) == white && pixel(12, 2) == black && painted(9, 0, 9, 8, black) > 10);
    CHECK(pixel(22, 2) == black && painted(19, 0, 9, 8, black) > 10 && pixel(32, 2) == white);
    CHECK(painted(40, 0, 20, 20, black) == 0);
    /* Lines have an offset of their own to turn on. */
    method(0x038C, 0x1B01);
    method(0x0390, 0x1B01);
    method(0x030C, 1);
    method(0x035C, 1);
    method(0x0354, 0x201);
    method(0x0384, 0);
    method_float(0x0388, -100.0f);
    for (cull = 0; cull < 3; cull++) {
        clear(black);
        method(0x1D8C, 0);                       /* depth 0: only less passes */
        method(0x0338, cull == 1);
        method(0x0334, cull == 2);
        method_float(0x0388, cull ? -100.0f : 0.0f);
        corner(0, 2.5f, 2.5f);
        corner(1, 12.5f, 2.5f);
        corner(2, 2.5f, 12.5f);
        method(0x1D8C, 0x00000A00u);
        method(0x1D94, 0x01);
        put_float(POS_AT + 8, 10.0f);
        put_float(POS_AT + 24, 10.0f);
        put_float(POS_AT + 40, 10.0f);
        drawn_as(5, 3);
        flip();
        CHECK((pixel(7, 2) == white) == (cull == 2));
    }
    method(0x030C, 0);
    method(0x0334, 0);
    method(0x0338, 0);
    method(0x0388, 0);
    method(0x0354, 0x207);
    method(0x038C, 0x1B02);
    method(0x0390, 0x1B02);
    method(0x03A0, 0x901);
}

/* A texture with border texels of its own: 4 of them around 4 by 4, in 16 by
 * 16. */
static void test_border(void)
{
    uint32_t x, y, mx, my, wrong = 0;

    xbox_swizzle_masks(16, 16, &mx, &my);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            uint32_t v = 0xFF000000u | x << 20 | y << 12 | 0x55u;
            memcpy(s_mem + TEX_AT + 4 * (swizzle_deposit(x, mx) | swizzle_deposit(y, my)), &v, 4);
        }
    clear(0xFF000000u);
    pass(8);
    bind_texture(TEX_AT, 0x06, 2, 2);
    method(0x1B04, 0x20u | 6u << 8 | 1u << 16 | 2u << 20 | 2u << 24);
    method(0x1B08, 0x00040404u);
    quad(0, 0, 12, 12, 0, 1, 1);
    {
        const float t[8] = { -1, -1,  2, -1,  2, 2,  -1, 2 };
        for (x = 0; x < 8; x++)
            put_float(UV_AT + 4 * x, t[x]);
        drawn_as(8, 4);
    }
    method(0x1B08, 0x00010101u);                 /* repeat: none of the border */
    quad(20, 0, 28, 8, 0, 2, 2);
    flip();
    for (y = 0; y < 12; y++)
        for (x = 0; x < 12; x++)
            wrong += pixel(x, y) != (0xFF000000u | x << 20 | y << 12 | 0x55u);
    CHECK(wrong == 0);
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            wrong += pixel(20 + x, y) != (0xFF000000u | (4 + x % 4) << 20 | (4 + y % 4) << 12 | 0x55u);
    CHECK(wrong == 0);
    method(0x1E70, 0);
    pass(4);
}

static uint32_t s_seed = 1;
static uint32_t rnd(void)
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed >> 8 ^ s_seed << 16;
}

/* An input word: registers that exist, any mapping and component. */
static uint32_t random_inputs(void)
{
    static const uint8_t reg[] = { 0, 1, 2, 4, 5, 12, 13 };
    uint32_t v = 0, i;

    for (i = 0; i < 4; i++)
        v = v << 8 | reg[rnd() % sizeof reg] | (rnd() & 0xF0u);
    return v;
}

/* Outputs to three different registers, or nowhere. */
static uint32_t random_outputs(int color)
{
    static const uint8_t reg[] = { 4, 5, 12, 13 };
    static const uint32_t scale[] = { 0, 0x8000, 0x10000, 0x18000, 0x20000, 0x30000 };
    uint32_t first = rnd() % 4, v;

    v = reg[first] << 8;
    if (rnd() & 1) v |= reg[(first + 1) % 4] << 4;
    if (rnd() & 1) v |= reg[(first + 2) % 4];
    v |= scale[rnd() % 6];
    if (color && (rnd() & 3) == 0) {             /* a dot product has no sum */
        v = (v & ~0xF00u) | 0x2000u;
        if (rnd() & 1) v |= 0x1000u;
    }
    return v;
}

/* The same random programs through the CPU evaluator. Inputs are constants and
 * vertex colours in whole bytes. */
static void test_combiners(void)
{
    unsigned round, i, k, bad = 0;

    for (round = 0; round < 100; round++) {
        Nv2aCombiner rc;
        uint32_t c0 = rnd(), c1 = rnd(), got, want;
        float v0[4], v1[4], fog[4] = { 0, 0, 0, 1 }, t[4][4] = { { 0 } }, out[4];

        memset(&rc, 0, sizeof rc);
        for (i = 0; i < 4; i++)
            t[i][3] = 1.0f;
        rc.control = (1 + rnd() % 4) | 0x11000u | (rnd() & 0x100u);
        for (i = 0; i < 8; i++) {
            rc.color_icw[i] = random_inputs();
            rc.alpha_icw[i] = random_inputs();
            rc.color_ocw[i] = random_outputs(1);
            rc.alpha_ocw[i] = random_outputs(0);
            rc.factor0[i] = rnd();
            rc.factor1[i] = rnd();
            method(0x0AC0 + 4 * i, rc.color_icw[i]);
            method(0x0260 + 4 * i, rc.alpha_icw[i]);
            method(0x1E40 + 4 * i, rc.color_ocw[i]);
            method(0x0AA0 + 4 * i, rc.alpha_ocw[i]);
            method(0x0A60 + 4 * i, rc.factor0[i]);
            method(0x0A80 + 4 * i, rc.factor1[i]);
        }
        rc.final0 = (random_inputs() & 0x1F1F1F1Fu) | 0x20000000u * (rnd() & 1);
        if (rnd() & 1)
            rc.final0 = (rc.final0 & ~0x1F00u) | 0x0F00u;    /* C: E * F */
        rc.final1 = (random_inputs() & 0x1F1F1F00u) | (rnd() & 0xE0u);
        rc.final_c0 = rnd();
        rc.final_c1 = rnd();
        method(0x1E60, rc.control);
        method(0x0288, rc.final0);
        method(0x028C, rc.final1);
        method(0x1E20, rc.final_c0);
        method(0x1E24, rc.final_c1);
        diffuse(c0);
        for (i = 0; i < 4; i++)
            method_float(0x1A00 + 16 * 4 + 4 * i,
                         (float)((c1 >> (i == 3 ? 24 : 16 - 8 * i)) & 0xFF) / 255.0f);
        clear(0);
        quad(0, 0, 8, 8, 0, 1, 1);
        flip();
        got = pixel(3, 3);
        nv2a_rc_unpack(c0, v0);
        nv2a_rc_unpack(c1, v1);
        nv2a_rc_eval(&rc, v0, v1, fog, (const float (*)[4])t, out);
        want = 0;
        for (i = 0; i < 4; i++)
            want |= (uint32_t)(out[i] * 255.0f + 0.5f) << (i == 3 ? 24 : 16 - 8 * i);
        if (!close_to(got, want, 2) && bad++ < 8) {
            fprintf(stderr, "FAIL combiners %u: %08X, the CPU says %08X (control %X, final"
                    " %08X %08X, v0 %08X v1 %08X)\n", round, got, want, rc.control,
                    rc.final0, rc.final1, c0, c1);
            for (k = 0; k < (rc.control & 15); k++)
                fprintf(stderr, "  %u: %08X %08X -> %08X %08X, %08X %08X\n", k, rc.color_icw[k],
                        rc.alpha_icw[k], rc.color_ocw[k], rc.alpha_ocw[k], rc.factor0[k],
                        rc.factor1[k]);
        }
    }
    if (bad) {
        fprintf(stderr, "%u of %u programs differ\n", bad, round);
        s_fail = 1;
    }
    for (i = 0; i < 4; i++)
        method_float(0x1A00 + 16 * 4 + 4 * i, 0);
    pass(4);
}

/* Register 14, spare0 plus secondary. NV_register_combiners maps both with
 * UNSIGNED_IDENTITY first, so a negative spare0 adds nothing (the CPU
 * evaluator adds it as it is, which is why the programs above leave it out). */
static void test_color_sum(void)
{
    unsigned i;

    pass(14);
    for (i = 0; i < 4; i++)
        method_float(0x1A00 + 16 * 4 + 4 * i, 64.0f / 255.0f);
    method(0x0A60, 0xFF000000u);
    diffuse(0xFF102030u);
    method(0x1E40, 12u << 4);                    /* spare0 = A * B */
    method(0x028C, 0x00001400u);
    clear(0);
    method(0x0AC0, 0x04200000u);                 /* diffuse * 1 */
    quad(0, 0, 8, 8, 0, 1, 1);
    method(0x0AC0, 0xE4200000u);                 /* -diffuse * 1 */
    quad(10, 0, 18, 8, 0, 1, 1);
    method(0x0AC0, 0x04200000u);
    method(0x028C, 0x00001440u);                 /* 1 - secondary */
    quad(20, 0, 28, 8, 0, 1, 1);
    method(0x028C, 0x00001480u);                 /* and a sum that clamps */
    method(0x1E40, 12u << 4 | 0x20000u);
    quad(30, 0, 38, 8, 0, 1, 1);
    flip();
    CHECK(close_to(pixel(3, 3), 0xFF506070u, 1));
    CHECK(close_to(pixel(13, 3), 0xFF404040u, 1));
    CHECK(close_to(pixel(23, 3), 0xFFCFDFEFu, 1));
    CHECK(close_to(pixel(33, 3), 0xFF80C0FFu, 1));
    for (i = 0; i < 4; i++)
        method_float(0x1A00 + 16 * 4 + 4 * i, 0);
    pass(4);
}

/* ---- vertex programs on the GPU ----------------------------------------- */

typedef struct { uint32_t mux, reg, swz, neg; } Src;     /* 1 R, 2 v, 3 c */

#define XYZW 0x1Bu
#define XXXX 0x00u
#define YYYY 0x55u

/* Instruction words, nv2a_vsh_interp.c's table. */
typedef struct {
    uint32_t mac, ilu, input, constant, relative, tdst, tmask, imask, oaddr, omask,
             from_ilu, to_c, final;
    Src a, b, c;
} Ins;

static void program_begin(void)
{
    method(0x1E9C, 0);
}

static void put_ins(const Ins *i)
{
    method(0x0B00, 0);
    method(0x0B04, i->ilu << 25 | i->mac << 21 | i->constant << 13 | i->input << 9
                 | i->a.neg << 8 | i->a.swz);
    method(0x0B08, i->a.reg << 28 | i->a.mux << 26 | i->b.neg << 25 | i->b.swz << 17
                 | i->b.reg << 13 | i->b.mux << 11 | i->c.neg << 10 | i->c.swz << 2
                 | i->c.reg >> 2);
    method(0x0B0C, (i->c.reg & 3) << 30 | i->c.mux << 28 | i->tmask << 24 | i->tdst << 20
                 | i->imask << 16 | i->omask << 12 | (i->to_c ? 0 : 1u << 11)
                 | i->oaddr << 3 | i->from_ilu << 2 | i->relative << 1 | i->final);
}

/* MOV o[to], v[from] */
static void pass_attribute(uint32_t to, uint32_t from, int final)
{
    Ins i = { 0 };

    i.mac = 1;
    i.input = from;
    i.a.mux = 2;
    i.a.swz = XYZW;
    i.oaddr = to;
    i.omask = 15;
    i.final = final != 0;
    put_ins(&i);
}

static void constant(uint32_t n, float x, float y, float z, float w)
{
    method(0x1EA4, n);
    method_float(0x0B80, x);
    method_float(0x0B84, y);
    method_float(0x0B88, z);
    method_float(0x0B8C, w);
}

static void current(uint32_t attr, float x, float y, float z, float w)
{
    method_float(0x1A00 + 16 * attr, x);
    method_float(0x1A04 + 16 * attr, y);
    method_float(0x1A08 + 16 * attr, z);
    method_float(0x1A0C + 16 * attr, w);
}

/* Colours of a back face, the specular switches and a program's point size. */
static void test_two_sided(void)
{
    unsigned i, flat;

    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(3, 3, 0);
    pass_attribute(4, 4, 0);
    pass_attribute(6, 6, 0);
    pass_attribute(7, 7, 0);
    pass_attribute(8, 8, 1);
    current(3, 1, 0, 0, 1);
    current(4, 0, 1, 0, 0.25f);
    current(7, 0, 0, 1, 1);
    current(8, 1, 1, 0, 0.25f);
    method(0x03A0, 0x900);                       /* clockwise is front */
    for (flat = 0; flat < 2; flat++) {
        method(0x037C, flat ? 0x1D00 : 0x1D01);
        clear(0xFF000000u);
        for (i = 0; i < 2; i++) {
            method(0x17C4, i);
            pass(4);
            triangle(1, 0.0f + 20.0f * (float)i);
            triangle(0, 10.0f + 20.0f * (float)i);
        }
        pass(5);
        triangle(1, 40);
        triangle(0, 50);
        flip();
        CHECK(pixel(1, 1) == 0xFFFF0000u && pixel(11, 1) == 0xFFFF0000u);
        CHECK(pixel(21, 1) == 0xFFFF0000u && pixel(31, 1) == 0xFF0000FFu);
        CHECK(pixel(41, 1) == 0x4000FF00u && pixel(51, 1) == 0x40FFFF00u);

        clear(0xFF000000u);
        for (i = 0; i < 3; i++) {            /* off; no alpha of its own; all */
            method(0x03B8, i != 0);
            method(0x0294, i == 1 ? 1u : 0x20001u);
            triangle(1, 0.0f + 20.0f * (float)i);
            triangle(0, 10.0f + 20.0f * (float)i);
        }
        method(0x17C4, 0);
        flip();
        CHECK(pixel(1, 1) == 0xFF000000u && pixel(11, 1) == 0xFF000000u);
        CHECK(pixel(21, 1) == 0xFF00FF00u && pixel(31, 1) == 0xFFFFFF00u);
        CHECK(pixel(41, 1) == 0x4000FF00u && pixel(51, 1) == 0x40FFFF00u);

        pass(4);
        current(6, 6, 0, 0, 0);
        clear(0x00000000u);
        point_at(8, 8);                      /* the title's, 1 */
        method(0x0318, 1);
        point_at(24, 8);
        method(0x0318, 0);
        flip();
        CHECK(painted(0, 0, 16, 16, 0) == 1);
        CHECK(painted(16, 0, 16, 16, 0) == 36);
    }
    method(0x037C, 0x1D01);
    method(0x03A0, 0x901);
    method(0x0294, 0x20001u);
    current(4, 0, 0, 0, 0);
    setup();
}

static uint32_t to_argb(const float c[4])
{
    uint32_t v = 0, i;

    for (i = 0; i < 4; i++) {
        float f = c[i] > 1.0f ? 1.0f : c[i] >= 0.0f ? c[i] : 0.0f;
        v |= (uint32_t)(f * 255.0f + 0.5f) << (i == 3 ? 24 : 16 - 8 * i);
    }
    return v;
}

static float small_float(void) { return (float)((int)(rnd() % 4001) - 2000) / 1000.0f; }

static Src random_src(void)
{
    Src s;

    s.mux = 1 + rnd() % 3;
    s.reg = rnd() % 12;
    s.swz = rnd() & 0xFF;
    s.neg = rnd() & 1;
    return s;
}

static int sane(const float *f, unsigned n)
{
    while (n--)
        if (!(f[n] > -1e5f && f[n] < 1e5f))
            return 0;
    return 1;
}

/* Random programs against the CPU interpreter, which the executor has fed the
 * same words. The result is scaled into a colour. What overflows on the way is
 * left out: the interpreter has no "0 times anything is 0". A step may also
 * fall either way for two roundings, so a few may differ. */
/* The texture stages' programs past the bump maps: stage 0 reads C8884828 all
 * over and the rest is worked out by hand. */
#define CUBE_AT   0x60000u
#define VOLUME_AT 0x68000u
static void bind_stage(unsigned st, uint32_t at, uint32_t format, uint32_t log2)
{
    uint32_t to = 0x1B00 + 0x40 * st;

    method(to, at);
    method(to + 0x04, 0x08u | format | 1u << 16 | log2 << 20 | log2 << 24);
    method(to + 0x08, 0x00030303u);
    method(to + 0x0C, 0x4003FFC0u);
    method(to + 0x14, 0x01012000u);
}

static uint32_t staged(unsigned st, uint32_t modes)
{
    method(0x1E70, modes);
    pass(8 + st);
    clear(0x12345678u);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    return pixel(3, 3);
}

static void test_stages(void)
{
    static const struct { uint32_t mapping; float s[3], t[3]; } k[] = {
        { 0x00, { 1, 0, 0 },     { 0, 1, 0 } },
        { 0x11, { 0, -1.2f, 0 }, { 0, 0, -0.4f } },
        { 0x22, { 0, 0.93f, 0 }, { -0.3f, 0, 0 } },
        { 0x33, { -0.56f, 0, 0 }, { 0, 0, 0.88f } },
        { 0x44, { 0.68f, 0, 0 }, { 0, 1, 0 } },
        { 0x40, { 1, 0, 0 },     { 0, 0, 0.28f } },
        { 0x01, { 8.9f, 0, 0 },  { 0, 1, 0 } },
    };
    static const uint32_t colors[6] = { 0xFFFF0000u, 0xFF800000u, 0xFF00FF00u, 0xFF008000u,
                                        0xFF0000FFu, 0xFF000080u };
    static const uint32_t attr[7] = { 0, 3, 4, 9, 10, 11, 12 };
    uint32_t x, y, z, mx, my, v;
    unsigned round, i;

    program_begin();
    for (i = 0; i < 7; i++)
        pass_attribute(attr[i], attr[i], i == 6);
    xbox_swizzle_masks(16, 16, &mx, &my);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            v = 0xFF000000u | x << 4 | y << 12;
            memcpy(s_mem + TEX_AT + 4 * (swizzle_deposit(x, mx) | swizzle_deposit(y, my)), &v, 4);
        }
    v = 0xC8884828u;
    memcpy(s_mem + TEX_AT + 0x1000, &v, 4);
    for (i = 0; i < 6 * 256; i++)
        memcpy(s_mem + CUBE_AT + 4 * i, &colors[i / 256], 4);
    for (z = 0; z < 4; z++)
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++) {
                v = 0xFF000000u | x << 4 | y << 12 | z << 20;
                memcpy(s_mem + VOLUME_AT + 4 * xbox_swizzle_offset_3d(x, y, z, 4, 4, 4), &v, 4);
            }
    bind_stage(0, TEX_AT + 0x1000, 0x0620, 0);

    bind_stage(2, TEX_AT, 0x0620, 4);            /* two dot products */
    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        method(0x1E74, k[i].mapping);
        current(10, k[i].s[0], k[i].s[1], k[i].s[2], 1);
        current(11, k[i].t[0], k[i].t[1], k[i].t[2], 1);
        CHECK(staged(2, 1 | 17 << 5 | 9 << 10) == 0xFF004080u);
    }
    method(0x1E74, 0);
    CHECK(staged(1, 1 | 17 << 5 | 9 << 10) == 0);       /* a dot product's own colour */
    bind_stage(1, TEX_AT, 0x0620, 4);            /* at a texel */
    CHECK(staged(1, 1 | 15 << 5) == 0xFF0080C0u);
    CHECK(staged(1, 1 | 16 << 5) == 0xFF002040u);

    current(10, 1, 0, 0, 1);                     /* three: a volume */
    current(11, 0, 1, 0, 1);
    current(12, 1, 0, 2.1f, 1);
    bind_stage(3, VOLUME_AT, 0x0630 | 2u << 28, 2);
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 13 << 15) == 0xFF301020u);
    for (i = 0; i < 4; i++) {                    /* of blocks, each of one colour */
        static const uint32_t block[4][2] = { { 0xF800F800u, 0 }, { 0x07E007E0u, 0 },
                                              { 0x001F001Fu, 0 }, { 0xFFFFFFFFu, 0 } };

        memcpy(s_mem + VOLUME_AT + 0x1000 + 8 * i, block[i], 8);
    }
    bind_stage(3, VOLUME_AT + 0x1000, 0x0C30 | 2u << 28, 2);
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 13 << 15) == 0xFFFFFFFFu);
    current(12, 1, 0, 0.5f, 1);                  /* .61 */
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 13 << 15) == 0xFF0000FFu);
    current(12, 1, 0, 2.1f, 1);
    bind_stage(3, CUBE_AT, 0x0624, 4);           /* a cube map */
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 14 << 15) == colors[4]);
    current(12, 1, 0, -10, 1);
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 14 << 15) == colors[5]);
    current(10, 0, 0, 0, 1);                     /* (1, 0.2, 0.3) at (0, 0, n) */
    current(11, 0, 0, 0, 0.2f);
    current(12, 1, 0, 0, 0.3f);
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 12 << 15) == colors[1]);
    method_float(0x181C, 0.1f);
    method_float(0x1820, 1.0f);
    method_float(0x1824, 0.2f);
    CHECK(staged(3, 1 | 17 << 5 | 17 << 10 | 18 << 15) == colors[3]);
    bind_stage(2, CUBE_AT, 0x0624, 4);           /* with the stage after's */
    current(12, -1, 0, 0, 0.3f);
    CHECK(staged(2, 1 | 17 << 5 | 11 << 10 | 17 << 15) == colors[5]);

    /* z / w as the depth, against one halfway; in a w-buffer too. */
    for (round = 0; round < 2; round++) {
        method(0x1E70, 1 | 17 << 5 | 10 << 10);
        pass(4);
        method(0x030C, 1);
        method(0x035C, 1);
        method(0x0354, 0x201);
        method(0x1D90, 0xFF000000u);
        method(0x1D8C, 0x80000000u);
        method(0x1D94, 0xF3);
        if (round) {
            method(0x0290, 0x10000);
            method(0x1E70, 0);
            s_quad_w = 5000.0f;
            quad(60, 28, 64, 32, 0, 1, 1);
            s_quad_w = 1.0f;
            method(0x0290, 0);
            method(0x1E70, 1 | 17 << 5 | 10 << 10);
        }
        diffuse(0xFFFF0000u);
        current(11, 0, 7.082f, 0, 1);                /* w is 2 */
        current(10, 1.6e7f, 0, 0, 1);
        quad(0, 0, 8, 8, 16000000.0f, 1, 1);         /* 4.3 million */
        current(10, 3.2e7f, 0, 0, 1);
        quad(10, 0, 18, 8, 0.0f, 1, 1);              /* 8.5: behind */
        method(0x0354, 0x207);
        current(10, 8e7f, 0, 0, 1);
        quad(20, 0, 28, 8, 0.0f, 1, 1);              /* beyond the buffer's range */
        method(0x1D78, 0x10);
        quad(30, 0, 38, 8, 0.0f, 1, 1);              /* and held within it */
        method(0x1D78, 0);
        method(0x0354, 0x201);
        diffuse(0xFF00FF00u);                        /* what was written */
        method(0x1E70, 0);
        quad(0, 0, 4, 8, 4200000.0f, 1, 1);
        quad(4, 0, 8, 8, 4400000.0f, 1, 1);
        quad(30, 0, 34, 8, 16700000.0f, 1, 1);
        flip();
        CHECK(pixel(2, 2) == 0xFF00FF00u && pixel(6, 2) == 0xFFFF0000u);
        CHECK(pixel(12, 2) == 0xFF000000u && pixel(22, 2) == 0xFF000000u);
        CHECK(pixel(32, 2) == 0xFF00FF00u && pixel(36, 2) == 0xFFFF0000u);
    }
    method(0x030C, 0);
    method(0x035C, 0);
    setup();
}

/* A draw that sets its depth after one that does not, by turns in front of what is there and
 * behind: where the two get passes of their own, with a submission between them (the quirks'
 * run), the second still has its depth test. */
static void test_depth_writers(void)
{
    const uint32_t texel = 0xC8884828u;
    unsigned i;

    memcpy(s_mem + TEX_AT, &texel, 4);
    bind_stage(0, TEX_AT, 0x0620, 0);
    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(3, 3, 0);
    pass_attribute(9, 9, 0);
    pass_attribute(10, 10, 0);
    pass_attribute(11, 11, 1);
    method(0x1D90, 0xFF204060u);
    method(0x1D8C, 0x80000000u);
    method(0x1D94, 0xF3);
    method(0x030C, 1);
    method(0x035C, 1);
    method(0x0354, 0x201);
    current(11, 0, 7.082f, 0, 1);
    for (i = 0; i < 4; i++) {
        method(0x1E70, 0);
        pass(4);
        diffuse(0xFF000000u);
        quad(40, 0, 48, 8, 0, 1, 1);
        method(0x1E70, 1 | 17 << 5 | 10 << 10);
        pass(4);
        current(10, i & 1 ? 3.2e7f : 1.6e7f, 0, 0, 1);
        diffuse(0xFFFF0000u);
        quad(10.0f * i, 0, 10.0f * i + 8, 8, 0, 1, 1);
    }
    flip();
    for (i = 0; i < 4; i++)
        CHECK(pixel(10 * i + 2, 2) == (i & 1 ? 0xFF204060u : 0xFFFF0000u));
    CHECK(pixel(42, 2) == 0xFF000000u);
    method(0x030C, 0);
    method(0x035C, 0);
    setup();
}

static void test_programs(void)
{
    const char *own = getenv("RECOMP_NV2A_VK_OWN_PROGRAMS");
    unsigned round, i, bad = 0, done = 0;
    Nv2aVkStats was, st;

    nv2a_vk_stats(&was);
    constant(100, 0.125f, 0.5f, 0, 0);
    for (i = 1; i < 16; i++)                     /* current values */
        method(0x1760 + 4 * i, 0);
    for (round = 0; round < 250; round++) {
        float in[NV2A_VSH_INPUTS][4] = { { 1, 1, 1, 1 } };
        unsigned count = 2 + rnd() % 10;
        Nv2aVshOutput out;
        uint32_t got, want, k = rnd() % 12;
        Ins s;

        for (i = 1; i < 16; i++) {
            unsigned j;
            for (j = 0; j < 4; j++)
                in[i][j] = small_float();
            current(i, in[i][0], in[i][1], in[i][2], in[i][3]);
        }
        for (i = 0; i < 16; i++)
            constant(i, small_float(), small_float(), small_float(), small_float());
        program_begin();
        pass_attribute(0, 0, 0);
        for (i = 0; i < count; i++) {
            memset(&s, 0, sizeof s);
            s.mac = rnd() % 14;
            s.ilu = rnd() & 1 ? rnd() % 8 : 0;
            s.input = 1 + rnd() % 15;
            s.constant = rnd() % 16;
            s.relative = (rnd() & 7) == 0;
            s.a = random_src();
            s.b = random_src();
            s.c = random_src();
            s.tdst = rnd() % 12;
            s.tmask = rnd() & 15;
            s.imask = rnd() & 15;
            put_ins(&s);
        }
        memset(&s, 0, sizeof s);
        s.mac = 1;                               /* MOV o[9], Rk: unscaled */
        s.a.mux = 1;
        s.a.reg = k;
        s.a.swz = XYZW;
        s.oaddr = 9;
        s.omask = 15;
        put_ins(&s);
        s.mac = 4;                               /* MAD o[3], Rk, 1/8, 1/2 */
        s.constant = 100;
        s.b.mux = 3;
        s.b.swz = XXXX;
        s.c.mux = 3;
        s.c.swz = YYYY;
        s.oaddr = 3;
        s.final = 1;
        put_ins(&s);
        method(0x1EA0, 0);
        if (!nv2a_vsh_run((const float (*)[4])in, &out) || !sane(out.tex[0], 4))
            continue;
        done++;
        clear(0);
        quad(0, 0, 8, 8, 0, 1, 1);
        flip();
        got = pixel(3, 3);
        want = to_argb(out.d0);
        if (!close_to(got, want, 1) && bad++ < 8)
            fprintf(stderr, "program %u: %08X, the CPU says %08X (R%u %g %g %g %g)\n", round,
                    got, want, k, out.tex[0][0], out.tex[0][1], out.tex[0][2], out.tex[0][3]);
    }
    nv2a_vk_stats(&st);
    CHECK(done > 125 && bad * 100 <= done);
    CHECK(st.programs - was.programs == done);
    if (own && *own == '1')                     /* none was interpreted */
        CHECK(st.own_programs - was.own_programs == done);
    printf("programs: %u compared, %u differ\n", done, bad);
}

/* One operation on the ILU, times `scale`, plus `add`. */
static uint32_t ilu_plus(uint32_t op, float x, float y, float w, float scale, float add)
{
    Ins s = { 0 };

    current(5, x, y, 0, w);
    constant(101, scale, add, 0, 0);
    program_begin();
    pass_attribute(0, 0, 0);
    s.ilu = op;
    s.input = 5;
    s.c.mux = 2;
    s.c.swz = XYZW;
    s.tdst = 2;
    s.imask = 15;
    put_ins(&s);
    memset(&s, 0, sizeof s);
    s.mac = 4;                                   /* MAD o[3], R2, scale, add */
    s.constant = 101;
    s.a.mux = 1;
    s.a.reg = 2;
    s.a.swz = XYZW;
    s.b.mux = 3;
    s.b.swz = XXXX;
    s.c.mux = 3;
    s.c.swz = YYYY;
    s.oaddr = 3;
    s.omask = 15;
    s.final = 1;
    put_ins(&s);
    method(0x1EA0, 0);
    clear(0);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    return pixel(3, 3);
}

static uint32_t ilu_result(uint32_t op, float x, float y, float w, float scale)
{
    return ilu_plus(op, x, y, w, scale, 0);
}

/* A position whose x and y alone are written has 0 and 1 for the others. */
static void position_in_part(void)
{
    Ins i = { 0 };

    program_begin();
    i.mac = 1;                                  /* MOV oPos.xy, v0 */
    i.a.mux = 2;
    i.a.swz = XYZW;
    i.omask = 12;
    put_ins(&i);
    i.a.mux = 1;                                /* MOV oD0, R12 */
    i.a.reg = 12;
    i.a.swz = 0xAF;                             /* zzww */
    i.oaddr = 3;
    i.omask = 15;
    i.final = 1;
    put_ins(&i);
    method(0x1EA0, 0);
    clear(0xFF808080u);
    quad(0, 0, 8, 8, 0.5f, 1, 1);
    flip();
    CHECK(pixel(3, 3) == 0xFF0000FFu);
}

/* What NV_vertex_program says of the corners. */
static void test_program_corners(void)
{
    /* 0 times infinity is 0; infinity itself is drawn white. */
    CHECK(ilu_plus(2, 0.0f, 0, 0, 0.0f, 0.25f) == 0x40404040u);
    CHECK(ilu_result(2, 0.0f, 0, 0, 1.0f) == 0xFFFFFFFFu);
    CHECK(ilu_result(2, -0.0f, 0, 0, 1.0f) == 0x00000000u);     /* -infinity */
    CHECK(ilu_result(2, 4.0f, 0, 0, 1.0f) == 0x40404040u);
    /* RCC stops at 2^64, RSQ takes the absolute value. */
    CHECK(ilu_result(3, 0.0f, 0, 0, 5.421010862427522e-20f * 0.25f) == 0x40404040u);
    CHECK(ilu_result(4, -16.0f, 0, 0, 1.0f) == 0x40404040u);
    /* EXP 2.5: 4, 0.5, 5.657, 1. LOG 0.75: -1, 1.5, -0.415, 1. */
    CHECK(close_to(ilu_result(5, 2.5f, 0, 0, 0.125f), 0x208010B4u, 1));
    CHECK(close_to(ilu_result(6, -0.75f, 0, 0, -0.5f), 0x00800035u, 1));
    CHECK(close_to(ilu_result(6, 0.75f, 0, 0, 0.5f), 0x8000BF00u, 1));
    /* LIT: 1, n.l, n.h ^ power, 1; none of the last with the light behind. */
    CHECK(close_to(ilu_result(7, 0.5f, 0.5f, 2.0f, 1.0f), 0xFFFF8040u, 1));
    CHECK(close_to(ilu_result(7, -0.5f, 0.5f, 2.0f, 1.0f), 0xFFFF0000u, 1));
    CHECK(close_to(ilu_result(7, 0.5f, 0.0f, 0.0f, 1.0f), 0xFFFF80FFu, 1));
    position_in_part();
}

/* Attribute 5 in every format, at `at`, shown as the diffuse colour. */
static uint32_t format_result(uint32_t format, uint32_t at, const void *data, uint32_t bytes)
{
    unsigned i;

    for (i = 0; i < 4; i++)
        memcpy(s_mem + at + i * 32, data, bytes);
    method(0x1720 + 4 * 5, at);
    method(0x1760 + 4 * 5, format | 32u << 8);
    clear(0);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    return pixel(3, 3);
}

static void test_vertex_formats(void)
{
    const float f[4] = { 0.25f, 0.5f, 0.75f, 0.125f };
    const uint8_t u[4] = { 0x10, 0x20, 0x30, 0x40 };
    const int16_t s[4] = { 8192, 16384, 24575, 4096 }, w[4] = { 1, 0, 1, 1 },
                  below[4] = { -1, 1, -32768, 1 };
    const uint32_t c = 0x80FF4020u, cmp = 511u | 1023u << 11 | 255u << 22;
    const uint32_t at = 0x60000u;
    unsigned off;
    Nv2aVkStats was, st;

    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(3, 5, 1);
    method(0x1EA0, 0);
    nv2a_vk_stats(&was);
    for (off = 0; off < 4; off++) {              /* any alignment */
        CHECK(close_to(format_result(0x42, at + off, f, 16), 0x204080BFu, 1));
        CHECK(close_to(format_result(0x32, at + off, f, 12), 0xFF4080BFu, 1));
        CHECK(close_to(format_result(0x22, at + off, f, 8), 0xFF408000u, 1));
        CHECK(close_to(format_result(0x12, at + off, f, 4), 0xFF400000u, 1));
        CHECK(format_result(0x44, at + off, u, 4) == 0x40102030u);
        CHECK(format_result(0x34, at + off, u, 3) == 0xFF102030u);
        CHECK(format_result(0x24, at + off, u, 2) == 0xFF102000u);
        CHECK(format_result(0x40, at + off, &c, 4) == c);
        CHECK(close_to(format_result(0x41, at + off, s, 8), 0x204080BFu, 1));
        CHECK(close_to(format_result(0x31, at + off, s, 6), 0xFF4080BFu, 1));
        CHECK(close_to(format_result(0x21, at + off, s, 4), 0xFF408000u, 1));
        CHECK(format_result(0x45, at + off, w, 8) == 0xFFFF00FFu);
        CHECK(format_result(0x45, at + off, below, 8) == 0xFF00FF00u);
        CHECK(format_result(0x25, at + off, w, 4) == 0xFFFF0000u);
        CHECK(close_to(format_result(0x16, at + off, &cmp, 4), 0xFF80FF80u, 1));
    }
    CHECK(close_to(format_result(0x72, at, f, 12), 0xFF4080BFu, 1));    /* 3W */
    method(0x1720 + 4 * 5, 0);                   /* no address: 0, 0, 0, 1 */
    method(0x1760 + 4 * 5, 0x42u | 32u << 8);
    clear(0);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    CHECK(pixel(3, 3) == 0xFF000000u);
    nv2a_vk_stats(&st);
    CHECK(st.programs - was.programs == st.draws - was.draws);
    method(0x1760 + 4 * 5, 0);
}

/* One row of a quad across the surface, its fog distance d0 on the left and
 * d1 on the right: how many of its pixels' fog factors (the final combiner's
 * fog alpha) are more than 2 of 255 off f(distance at the pixel's centre). */
static unsigned fog_row(uint32_t mode, float a, float b, float d0, float d1,
                        double (*f)(double d, double a, double b))
{
    const float d[4] = { d0, d1, d1, d0 };
    const uint32_t at = 0x60000u;
    unsigned x, wrong = 0;

    memcpy(s_mem + at, d, sizeof d);
    method(0x1720 + 4 * 5, at);
    method(0x1760 + 4 * 5, PB_FMT_F(1u, 4u));
    method(0x029C, mode);
    method_float(0x09C0, a);
    method_float(0x09C4, b);
    clear(0);
    quad(0, 0, W, 4, 0, 1, 1);
    flip();
    for (x = 0; x < W; x++) {
        double t = (x + 0.5) / W, want = f(d0 + (d1 - d0) * t, a, b);

        want = want < 0 ? 0 : want > 1 ? 1 : want;
        wrong += abs((int)(pixel(x, 1) >> 24) - (int)(want * 255.0 + 0.5)) > 2;
    }
    return wrong;
}

static double fog_exp(double d, double a, double b) { return a + exp2(d * b * 16.0) - 1.5; }
static double fog_exp_abs(double d, double a, double b) { return fog_exp(fabs(d), a, b); }
static double fog_linear_abs(double d, double a, double b) { return a + fabs(d) * b - 1.0; }

/* The fog factor per pixel from the interpolated distance, as the console
 * works it out (EXP and EXP2 are not linear in it); the ABS modes take the
 * distance's absolute value, not the factor's. */
static void test_fog(void)
{
    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(5, 5, 1);                     /* oFog from attribute 5 */
    method(0x1EA0, 0);
    method(0x02A8, 0x00808080u);
    method(0x02A4, 1);
    pass(3);                                     /* the fog register */
    CHECK(fog_row(0x800, 1.5f, -0.375f, 0.0f, 1.0f, fog_exp) == 0);
    CHECK(fog_row(0x802, 1.5f, -0.375f, -1.0f, 1.0f, fog_exp_abs) == 0);
    CHECK(fog_row(0x804, 1.0f, 0.5f, -1.0f, 1.0f, fog_linear_abs) == 0);
    method(0x02A4, 0);
    method(0x029C, 0x2601);
    method(0x1720 + 4 * 5, 0);
    method(0x1760 + 4 * 5, 0);
    setup();
}

/* A plane across the surface, its depth z0 + 100 per pixel to the right. */
static void depth_plane(float z0, uint32_t argb)
{
    static const float x[4] = { 0, W, W, 0 }, y[4] = { 0, 0, 8, 8 };
    unsigned i;

    diffuse(argb);
    for (i = 0; i < 4; i++) {
        corner(i, x[i], y[i]);
        put_float(POS_AT + 16 * i + 8, z0 + 100.0f * x[i]);
    }
    drawn_as(8, 4);
}

/* Whether a plane `behind` the drawn one in depth steps, drawn with LESS and
 * a polygon offset, covers it. */
static int offset_wins(float behind, float factor, float units)
{
    const uint32_t red = 0xFFFF0000u, green = 0xFF00FF00u;

    clear(0xFF000000u);
    method(0x0354, 0x203);                       /* less or equal */
    depth_plane(1000.0f, red);
    method(0x0354, 0x201);                       /* less */
    method(0x0338, 1);
    method_float(0x0384, factor);
    method_float(0x0388, units);
    depth_plane(1000.0f + behind, green);
    method(0x0338, 0);
    method_float(0x0384, 0.0f);
    method_float(0x0388, 0.0f);
    flip();
    return pixel(20, 4) == green && pixel(40, 4) == green;
}

/* Each corner's own depth goes to that corner: a slope both ways, no two corners
 * alike, against a flat plane that cuts it, and then one or two steps from itself. */
static void test_depth_corners(void)
{
    static const float x[4] = { 0, W, W, 0 }, y[4] = { 0, 0, 8, 8 };
    const uint32_t red = 0xFFFF0000u, green = 0xFF00FF00u;
    unsigned px, py, i, steps, wrong = 0, seen[2] = { 0, 0 };

    method(0x030C, 1);
    method(0x035C, 1);
    clear(0xFF000000u);
    method(0x0354, 0x203);                       /* less or equal */
    diffuse(red);
    for (i = 0; i < 4; i++) {
        corner(i, x[i], y[i]);
        put_float(POS_AT + 16 * i + 8, 5000.0f);
    }
    drawn_as(8, 4);
    diffuse(green);
    for (i = 0; i < 4; i++) {
        corner(i, x[i], y[i]);
        put_float(POS_AT + 16 * i + 8, 1003.0f + 100.0f * x[i] + 300.0f * y[i]);
    }
    drawn_as(8, 4);
    flip();
    for (py = 0; py < 8; py++)
        for (px = 0; px < W; px++) {
            int nearer = 1003.0f + 100.0f * (px + 0.5f) + 300.0f * (py + 0.5f) < 5000.0f;

            seen[nearer]++;
            wrong += pixel(px, py) != (nearer ? green : red);
        }
    CHECK(seen[0] > 20 && seen[1] > 20);
    CHECK(wrong == 0);
    for (steps = 1; steps <= 2; steps++) {       /* the farther one last: nothing of it shows */
        clear(0xFF000000u);
        method(0x0354, 0x203);
        depth_plane(8000000.0f, red);
        depth_plane(8000000.0f + (float)steps, green);
        flip();
        for (wrong = 0, py = 0; py < 8; py++)
            for (px = 0; px < W; px++)
                wrong += pixel(px, py) != red;
        CHECK(wrong == 0);
    }
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
}

/* A polygon offset is the console's: factor times the depth's largest slope across a pixel, plus units, in steps of the depth. */
static void test_polygon_offset(void)
{
    method(0x030C, 1);
    method(0x035C, 1);
    CHECK(!offset_wins(0.0f, 0.0f, 0.0f));
    CHECK(!offset_wins(250.0f, -2.0f, 0.0f));    /* 200 of 250 */
    CHECK(offset_wins(250.0f, -3.0f, 0.0f));     /* 300 */
    CHECK(offset_wins(250.0f, -2.0f, -60.0f));   /* 260 */
    CHECK(!offset_wins(3.0f, 0.0f, -2.0f));      /* units in steps */
    CHECK(offset_wins(3.0f, 0.0f, -4.0f));
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
}

static void index16(uint32_t a, uint32_t b) { method(0x1800, a | b << 16); }

/* Indices that are few and far apart, and the two ways without arrays. */
static void test_vertex_sources(void)
{
    static const uint32_t index[4] = { 10, 9000, 4, 8000 };
    const float p[16] = { 0, 0, 0, 1,  8, 0, 0, 1,  8, 8, 0, 1,  0, 8, 0, 1 };
    const uint32_t far_at = 0x80000u;
    Nv2aVkStats was, st;
    unsigned i;

    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(3, 3, 1);
    method(0x1EA0, 0);
    diffuse(0xFF336699u);
    nv2a_vk_stats(&was);
    method(0x1720, far_at);
    for (i = 0; i < 4; i++)
        memcpy(s_mem + far_at + index[i] * 16, p + 4 * i, 16);
    clear(0);
    method(0x17FC, 8);
    index16(index[0], index[1]);
    index16(index[2], index[3]);
    method(0x17FC, 0);
    flip();
    CHECK(pixel(3, 3) == 0xFF336699u && pixel(9, 3) == 0);
    nv2a_vk_stats(&st);
    CHECK(st.programs - was.programs == 1 && st.vertex_bytes - was.vertex_bytes < 1000);

    /* The same in runs of words, 16 and 32 bits an index. */
    {
        const uint32_t pairs[2] = { index[0] | index[1] << 16, index[2] | index[3] << 16 };

        CHECK(!nv2a_pb_exec_run(0x1810, pairs, 2) && !nv2a_pb_exec_run(0x1800, pairs, 0));
        CHECK(nv2a_pb_exec_run(0x1800, pairs, 2));       /* outside: nothing */
        for (i = 0; i < 2; i++) {
            clear(0);
            method(0x17FC, 8);
            CHECK(i ? nv2a_pb_exec_run(0x1808, index, 4) : nv2a_pb_exec_run(0x1800, pairs, 2));
            method(0x17FC, 0);
            flip();
            CHECK(pixel(3, 3) == 0xFF336699u && pixel(9, 3) == 0);
        }
        nv2a_vk_stats(&was);
    }

    /* SET_VERTEX4F and SET_VERTEX_DATA4UB between BEGIN and END */
    clear(0);
    method(0x17FC, 8);
    method(0x1940 + 4 * 3, 0xFF2010F0u);         /* diffuse, R first */
    for (i = 0; i < 16; i++)
        method_float(0x1518 + 4 * (i & 3), p[i]);
    method(0x17FC, 0);
    flip();
    CHECK(pixel(3, 3) == 0xFFF01020u && pixel(9, 3) == 0);

    /* INLINE_ARRAY: position and a D3DCOLOR */
    method(0x1760 + 4 * 9, 0);
    method(0x1760 + 4 * 3, 0x40);
    clear(0);
    method(0x17FC, 8);
    for (i = 0; i < 16; i++) {
        method_float(0x1818, p[i]);
        if ((i & 3) == 3)
            method(0x1818, 0xFF00C0FFu);
    }
    method(0x17FC, 0);
    flip();
    CHECK(pixel(3, 3) == 0xFF00C0FFu && pixel(9, 3) == 0);
    {
        uint32_t words[20];

        for (i = 0; i < 4; i++) {
            memcpy(words + 5 * i, p + 4 * i, 16);
            words[5 * i + 4] = 0xFFC000FFu;
        }
        clear(0);
        method(0x17FC, 8);
        CHECK(nv2a_pb_exec_run(0x1818, words, 20));
        method(0x17FC, 0);
        flip();
        CHECK(pixel(3, 3) == 0xFFC000FFu && pixel(9, 3) == 0);
    }
    nv2a_vk_stats(&st);
    CHECK(st.programs - was.programs == 3);
    method(0x1760 + 4 * 3, 0);
    method(0x1760 + 4 * 9, PB_FMT_F(2u, 8u));
    method(0x1720, POS_AT);
}

/* A batch whose program writes a constant is not drawn, and counted; one whose
 * program does not is drawn on the GPU. */
static void test_vertex_paths(void)
{
    Nv2aVkStats was, st;
    Ins s = { 0 };

    diffuse(0xFF336699u);
    nv2a_vk_stats(&was);
    program_begin();
    pass_attribute(0, 0, 0);
    s.mac = 1;
    s.input = 3;
    s.a.mux = 2;
    s.a.swz = XYZW;
    s.oaddr = 20;
    s.omask = 15;
    s.to_c = 1;
    put_ins(&s);
    pass_attribute(3, 3, 1);
    method(0x1EA0, 0);
    clear(0);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    CHECK(pixel(3, 3) == 0);                    /* not drawn */
    nv2a_vk_stats(&st);
    CHECK(st.programs == was.programs);
    CHECK(st.dropped_by[NV2A_VK_DROPPED_CONSTANTS]
          == was.dropped_by[NV2A_VK_DROPPED_CONSTANTS] + 1);

    program_begin();
    pass_attribute(0, 0, 0);
    pass_attribute(3, 3, 1);
    method(0x1EA0, 0);
    clear(0);
    rect(1.3f, 2.7f, 20.6f, 9.4f, 0xFF2468ACu);
    flip();
    CHECK(pixel(5, 5) == 0xFF2468ACu && pixel(0, 0) == 0);
    nv2a_vk_stats(&st);
    CHECK(st.programs == was.programs + 1);
}

/* ---- textures the GPU drew ---------------------------------------------- */

#define A_AT 0xA0000u
#define B_AT 0xA8000u
#define C_AT 0xB8000u

static Nv2aVkStats s_mark;

static void mark(void) { nv2a_vk_stats(&s_mark); }

/* Since mark(): flips alone waited for the GPU. */
static int waited_for(unsigned flips)
{
    Nv2aVkStats st;

    if (s_touch)
        return 1;                       /* looking at the picture counts */
    nv2a_vk_stats(&st);
    if (st.checked != s_mark.checked)   /* RECOMP_NV2A_VK_CHECK waits itself */
        return st.mid_frame == s_mark.mid_frame;
    return st.mid_frame == s_mark.mid_frame && st.flushes == s_mark.flushes + flips;
}

static unsigned copies(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    return st.card_copies - s_mark.card_copies;
}

static unsigned rearranged(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    return st.rearranged - s_mark.rearranged;
}

/* Draw flat colours into a surface; a clear first. */
static void paint(uint32_t at, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
                  uint32_t argb)
{
    surface(at, w, h, pitch, format);
    method(0x1E70, 0);
    pass(4);
    method(0x1D90, argb);
    method(0x1D94, 0xF0);
}

/* Back to the window's surface, texture 0 alone. */
static void show(void)
{
    main_surface();
    pass(8);
    method(0x1E70, 1);
}

static void bind_linear(uint32_t at, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    bind_texture(at, color, 0, 0);
    method(0x1B10, pitch << 16);
    method(0x1B1C, w << 16 | h);
}

static uint16_t half(uint32_t at)
{
    uint16_t v;
    memcpy(&v, s_mem + at, 2);
    return v;
}

/* Each surface format: what is stored, and what a texture of it reads. */
static void test_drawn_formats(void)
{
    static const struct { uint32_t surface, bytes, texture, stored, want; } k[] = {
        { 0x8, 4, 0x12, 0x80FF8040u, 0x80FF8040u },      /* A8R8G8B8 */
        { 0x8, 4, 0x1E, 0x80FF8040u, 0xFFFF8040u },      /* as X8R8G8B8 */
        { 0x8, 4, 0x3F, 0x80FF8040u, 0x804080FFu },      /* as A8B8G8R8 */
        { 0x8, 4, 0x40, 0x80FF8040u, 0x4080FF80u },      /* as B8G8R8A8 */
        { 0x8, 4, 0x41, 0x80FF8040u, 0x4080FF80u },      /* as R8G8B8A8 */
        { 0x3, 2, 0x11, 0xFC08u,     0xFFFF8142u },      /* R5G6B5 */
        { 0x3, 2, 0x10, 0xFC08u,     0xFFFF0042u },      /* as A1R5G5B5 */
        { 0x3, 2, 0x1D, 0xFC08u,     0xFFCC0088u },      /* as A4R4G4B4 */
        { 0x2, 2, 0x10, 0xFE08u,     0xFFFF8442u },      /* X1R5G5B5, ones */
        { 0x1, 2, 0x10, 0x7E08u,     0x00FF8442u },      /* and zeroes */
        { 0x1, 2, 0x1C, 0x7E08u,     0xFFFF8442u },      /* as X1R5G5B5 */
        { 0x9, 1, 0x13, 0x40u,       0xFF404040u },      /* B8 as Y8 */
        { 0x9, 1, 0x1F, 0x40u,       0x40FFFFFFu },      /* as A8 */
        { 0x9, 1, 0x1B, 0x40u,       0x40404040u },      /* as AY8 */
        { 0xA, 2, 0x20, 0x8040u,     0x80404040u },      /* G8B8 as A8Y8 */
        { 0xA, 2, 0x17, 0x8040u,     0x80408040u },      /* as G8B8 */
    };
    unsigned i;

    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        uint32_t at = A_AT + i * 0x1000u, v = 0;

        mark();
        paint(at, 16, 16, 16 * k[i].bytes, 0x0120u | k[i].surface, 0x00000000u);
        rect(0, 0, 8, 16, 0x80FF8040u);
        show();
        bind_linear(at, k[i].texture, 16, 16, 16 * k[i].bytes);
        quad(0, 0, 16, 16, 0, 16, 16);
        flip();
        memcpy(&v, s_mem + at + 3 * 16 * k[i].bytes + 2 * k[i].bytes, k[i].bytes);
        CHECK(v == k[i].stored);
        CHECK(close_to(pixel(3, 3), k[i].want, 1));
        CHECK(waited_for(1) && copies() == 0);
        if (s_fail) {
            fprintf(stderr, "format %u: stored %X, read %08X, wanted %08X\n", i, v,
                    pixel(3, 3), k[i].want);
            return;
        }
    }
}

/* Writing to part of a pixel, where the pixel is not 8:8:8:8. */
static void test_drawn_channels(void)
{
    paint(A_AT, 16, 16, 16, 0x0129, 0x00000011u);        /* B8 */
    method(0x0358, 0x00010000u);                         /* red: not there */
    rect(0, 0, 4, 4, 0xFFFFFFFFu);
    method(0x0358, 0x00000001u);
    rect(4, 0, 8, 4, 0xFF000099u);
    method(0x0358, 0x01010101u);
    method(0x0304, 1);
    method(0x0344, 0x8001);                              /* constant colour */
    method(0x0348, 0);
    method(0x034C, 0xFF000080u);
    rect(8, 0, 12, 4, 0xFFFFFFFFu);
    method(0x0304, 0);

    paint(B_AT, 16, 16, 32, 0x0121, 0x00000000u);        /* X1R5G5B5 */
    method(0x0304, 1);
    method(0x0344, 0x304);                               /* dst alpha: 1 */
    method(0x0348, 0);
    rect(0, 0, 4, 4, 0xFFFFFFFFu);
    method(0x0344, 0x305);                               /* 1 - dst alpha: 0 */
    rect(4, 0, 8, 4, 0xFFFFFFFFu);
    method(0x0344, 1);
    method(0x0304, 0);

    surface(0xB0000u, 16, 16, 32, 0x0123);               /* R5G6B5 */
    method(0x1D90, 0xFF000000u);
    method(0x1D94, 0xF0);
    method(0x1D90, 0x00FFFFFFu);
    method(0x1D94, 0x20);                                /* green alone */
    main_surface();
    flip();
    CHECK(s_mem[A_AT] == 0x11 && s_mem[A_AT + 4] == 0x99 && s_mem[A_AT + 8] == 0x80);
    CHECK(half(B_AT) == 0x7FFF && half(B_AT + 8) == 0);
    CHECK(half(0xB0000u) == 0x07E0);
}

/* Blending rounds to the surface's own pixels each time. */
static void test_drawn_precision(void)
{
    unsigned i;

    paint(A_AT, 16, 16, 32, 0x0123, 0xFF000000u);
    method(0x0304, 1);
    method(0x0344, 1);
    method(0x0348, 1);
    for (i = 0; i < 4; i++)
        rect(0, 0, 16, 16, 0xFF020202u);                 /* under half a step */
    method(0x0304, 0);
    show();
    bind_linear(A_AT, 0x11, 16, 16, 32);
    quad(0, 0, 16, 16, 0, 16, 16);
    flip();
    /* 2/255 is 0.24 of a 31st and 0.49 of a 63rd: nothing ever adds up. */
    CHECK(pixel(3, 3) == 0xFF000000u);
}

/* A rectangle inside a surface, and a surface sampled into itself. */
static void test_drawn_rectangle(void)
{
    uint32_t x, y, wrong = 0;

    mark();
    paint(A_AT, 64, 32, 256, 0x0128, 0xFF000000u);
    rect(16, 8, 20, 12, 0xFFFF0000u);
    rect(20, 8, 24, 12, 0xFF00FF00u);
    show();
    clear(0xFF0000FFu);
    bind_linear(A_AT + 8 * 256 + 16 * 4, 0x12, 8, 4, 256);
    quad(0, 0, 8, 4, 0, 8, 4);
    quad(0, 8, 8, 12, 0, 8, 4);                          /* copied once */
    CHECK(copies() == 1);
    paint(A_AT, 64, 32, 256, 0x0128, 0xFF000000u);
    rect(16, 8, 20, 12, 0xFF808080u);
    show();
    bind_linear(A_AT + 8 * 256 + 16 * 4, 0x12, 8, 4, 256);
    quad(0, 16, 8, 20, 0, 8, 4);                         /* drawn over: again */
    CHECK(copies() == 2);
    flip();
    for (y = 0; y < 4; y++)
        for (x = 0; x < 8; x++) {
            wrong += pixel(x, y) != (x < 4 ? 0xFFFF0000u : 0xFF00FF00u);
            wrong += pixel(x, y + 8) != pixel(x, y);
            wrong += pixel(x, y + 16) != (x < 4 ? 0xFF808080u : 0xFF000000u);
        }
    CHECK(wrong == 0);
    CHECK(waited_for(1));

    mark();
    method(0x1E70, 0);
    pass(4);
    clear(0xFF000000u);
    rect(0, 0, 8, 8, 0xFF123456u);
    show();
    bind_linear(COLOR_AT, 0x12, W, H, W * 4);
    quad(20, 0, 28, 8, 0, 8, 8);
    method(0x1E70, 0);
    pass(4);
    rect(0, 0, 8, 8, 0xFF654321u);
    show();
    quad(30, 0, 38, 8, 0, 8, 8);
    flip();
    CHECK(pixel(21, 1) == 0xFF123456u && pixel(31, 1) == 0xFF654321u);
    CHECK(pixel(1, 1) == 0xFF654321u && copies() == 2 && waited_for(1));
}

/* Cube faces and mip levels, each a surface of its own. */
static void test_drawn_parts(void)
{
    static const uint32_t colors[6] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu,
                                        0xFFFFFF00u, 0xFF00FFFFu, 0xFFFF00FFu };
    static const float to[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    uint32_t f, i, mx, my;

    mark();
    for (f = 0; f < 6; f++)
        paint(A_AT + f * 1024, 16, 16, 64, 0x0228u | 4u << 16 | 4u << 24, colors[f]);
    for (f = 0; f < 6; f++) {                    /* not left as they were cleared */
        surface(A_AT + f * 1024, 16, 16, 64, 0x0228u | 4u << 16 | 4u << 24);
        rect(0, 0, 16, 16, 0xFF123456u);
        rect(6, 0, 10, 16, colors[(f + 1) % 6]);     /* the middle is looked at */
    }
    main_surface();
    clear(0xFF000000u);
    pass(8);
    bind_texture(A_AT, 0x06, 4, 4);
    method(0x1B04, 0x2Cu | 0x06u << 8 | 1u << 16 | 4u << 20 | 4u << 24);
    method(0x1E70, 3);
    for (f = 0; f < 4; f++) {
        float x = (float)(f * 10);

        quad(x, 0, x + 8, 8, 0, 0, 0);           /* positions; then one direction */
        for (i = 0; i < 4; i++) {
            put_float(UV_AT + 8 * i, to[f][0]);
            put_float(UV_AT + 8 * i + 4, to[f][1]);
        }
        method(0x17FC, 8);
        method(0x1810, 3u << 24);
        method(0x17FC, 0);
    }
    flip();
    for (f = 0; f < 4; f++)
        CHECK(pixel(f * 10 + 3, 3) == colors[f + 1]);
    CHECK(copies() == 6 && waited_for(1));

    /* Level 0 drawn, level 1 the title's, level 2 drawn. */
    xbox_swizzle_masks(8, 8, &mx, &my);
    for (i = 0; i < 64; i++) {
        uint32_t v = 0xFF000000u | i;
        memcpy(s_mem + B_AT + 1024 + 4 * i, &v, 4);
    }
    mark();
    paint(B_AT, 16, 16, 64, 0x0228u | 4u << 16 | 4u << 24, 0);
    rect(0, 0, 16, 16, 0xFF112233u);
    paint(B_AT + 1024 + 256, 4, 4, 16, 0x0228u | 2u << 16 | 2u << 24, 0);
    rect(0, 0, 4, 4, 0xFF445566u);
    show();
    bind_texture(B_AT, 0x06, 4, 4);
    method(0x1B04, 0x28u | 0x06u << 8 | 3u << 16 | 4u << 20 | 4u << 24);
    method(0x1B14, 0x01032000u);                 /* nearest, nearest level */
    for (f = 0; f < 3; f++) {
        method(0x1B0C, 0x40000000u | f * 256u << 18 | f * 256u << 6);
        quad((float)(f * 10), 10, (float)(f * 10 + 8), 18, 0, 1, 1);
    }
    flip();
    CHECK(pixel(3, 13) == 0xFF112233u && pixel(23, 13) == 0xFF445566u);
    CHECK(pixel(13, 15) == (0xFF000000u | swizzle_deposit(3, mx) | swizzle_deposit(5, my)));
    CHECK(copies() == 2 && waited_for(1));
    method(0x1B0C, 0x4003FFC0u);
}

/* A texture seen at a slant, four texels a pixel one way and one the other: the
 * third level, or with anisotropy the first. */
static uint32_t slanted(uint32_t min, uint32_t mag, uint32_t control0)
{
    method(0x1B0C, control0);
    method(0x1B14, mag << 24 | min << 16 | 0x2000u);
    clear(0xFF000000u);
    quad(0, 0, 4, 16, 0, 1, 1);
    flip();
    return pixel(1, 7);
}

static void test_anisotropy(void)
{
    static const uint32_t colors[3] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu };
    const uint32_t mips = 0x4003FFC0u, one = 0x40000000u;
    uint32_t level, i, at = A_AT, n;

    for (level = 0; level < 3; level++)
        for (i = 0; i < 256u >> 2 * level; i++, at += 4)
            memcpy(s_mem + at, &colors[level], 4);
    show();
    bind_texture(A_AT, 0x06, 4, 4);
    method(0x1B04, 0x28u | 0x06u << 8 | 3u << 16 | 4u << 20 | 4u << 24);
    CHECK(nv2a_vk_anisotropy_is() == 1);
    for (n = 1; n <= NV2A_VK_ANISOTROPY; n *= 2) {
        nv2a_vk_anisotropy((int)n);
        CHECK(nv2a_vk_anisotropy_is() == (int)n);
        CHECK(slanted(4, 2, mips) == colors[n < 2 ? 2 : n < 4 ? 1 : 0]);
        CHECK(slanted(6, 2, mips) == colors[n < 2 ? 2 : n < 4 ? 1 : 0]);
        CHECK(slanted(3, 2, mips) == colors[2]);        /* not the title's nearest */
        CHECK(slanted(5, 2, mips) == colors[2]);
        CHECK(slanted(4, 1, mips) == colors[2]);
        CHECK(slanted(2, 2, mips) == colors[0] && slanted(4, 2, one) == colors[0]);
        /* Where the title asks for more, that. */
        CHECK(slanted(4, 2, mips | 0x20u) == colors[0]);
    }
    nv2a_vk_anisotropy(0);
    nv2a_vk_anisotropy(3);
    nv2a_vk_anisotropy(32);
    CHECK(nv2a_vk_anisotropy_is() == 16);
    /* Not where the title leaves it the first level alone: columns. */
    for (i = 0; i < 256; i++) {
        uint32_t mx, my, v;

        xbox_swizzle_masks(16, 16, &mx, &my);
        v = (i & 3) == 1 || (i & 3) == 2 ? 0xFFFFFFFFu : 0xFF000000u;
        memcpy(s_mem + A_AT + 4 * (swizzle_deposit(i & 15, mx) | swizzle_deposit(i >> 4, my)),
               &v, 4);
    }
    CHECK(slanted(4, 2, one) == 0xFFFFFFFFu && slanted(4, 2, mips) != 0xFFFFFFFFu);
    nv2a_vk_anisotropy(1);
    CHECK(slanted(4, 2, mips) == colors[2]);
    method(0x1B0C, mips);
    method(0x1E70, 0);
    pass(4);
}

static uint32_t rainbow(uint32_t x, uint32_t y) { return 0xFF000000u | x << 16 | y << 8 | 0x55u; }

/* A surface of 32x16 pixels, each its own colour. */
static void paint_rainbow(uint32_t at, uint32_t pitch, uint32_t format)
{
    uint32_t x, y;

    paint(at, 32, 16, pitch, format, 0);
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++)
            rect((float)x, (float)y, (float)x + 1, (float)y + 1, rainbow(x, y));
}

/* Drawn in one layout, used in the other. */
static int fewer_passes(void)
{
    const char *e = getenv("RECOMP_NV2A_VK_TILES");
    return e && *e == '1';
}

static void test_drawn_layouts(void)
{
    const uint32_t swizzled = 0x0228u | 5u << 16 | 4u << 24;
    uint32_t x, y, mx, my, wrong = 0;

    xbox_swizzle_masks(32, 16, &mx, &my);

    /* Rows sampled as swizzled: texel n is pixel n. */
    mark();
    paint_rainbow(A_AT, 128, 0x0128);
    show();
    clear(0);
    bind_texture(A_AT, 0x06, 5, 4);
    quad(0, 0, 32, 16, 0, 1, 1);
    quad(32, 0, 64, 16, 0, 1, 1);
    CHECK(rearranged() == 1 || s_touch);        /* touch: older ones still drawn too */
    flip();
    CHECK(waited_for(1));
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            uint32_t n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            wrong += pixel(x, y) != rainbow(n % 32, n / 32) || pixel(x + 32, y) != pixel(x, y);
        }
    CHECK(wrong == 0);

    /* And the other way round. */
    mark();
    paint_rainbow(B_AT, 128, swizzled);
    show();
    clear(0);
    bind_linear(B_AT, 0x12, 32, 16, 128);
    quad(0, 0, 32, 16, 0, 32, 16);
    flip();
    CHECK((rearranged() == 1 || s_touch) && waited_for(1));
    for (wrong = y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            uint32_t n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            wrong += pixel(n % 32, n / 32) != rainbow(x, y);
        }
    CHECK(wrong == 0);

    /* Drawn into as both: swizzled, the alpha set as rows, swizzled again. A
     * clear of all of it would leave guest memory right as well. */
    mark();
    paint_rainbow(C_AT, 128, swizzled);
    surface(C_AT, 32, 16, 128, 0x0128);
    method(0x1D90, 0x20000000u);
    method(0x1D94, 0x80);
    surface(C_AT, 32, 16, 128, swizzled);
    rect(0, 0, 4, 4, 0x40ABCDEFu);
    main_surface();
    flip();
    CHECK(rearranged() == (fewer_passes() ? 0 : 2));     /* the clear is of the swizzled one */
    CHECK(waited_for(1));
    for (wrong = y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            uint32_t n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            wrong += word(C_AT + 4 * n) != (x < 4 && y < 4 ? 0x40ABCDEFu
                                            : (rainbow(x, y) & 0xFFFFFFu) | 0x20000000u);
        }
    CHECK(wrong == 0);

    /* The same in the next frame, from what the flip left: nothing uploaded. */
    {
        Nv2aVkStats st;

        mark();
        surface(C_AT, 32, 16, 128, 0x0128);
        method(0x1D90, 0x60000000u);
        method(0x1D94, 0x80);
        surface(C_AT, 32, 16, 128, swizzled);
        rect(0, 0, 4, 4, 0x80FEDCBAu);
        main_surface();
        flip();
        nv2a_vk_stats(&st);
        CHECK(st.surface_uploads == s_mark.surface_uploads && waited_for(1));
        CHECK(word(C_AT) == 0x80FEDCBAu && word(C_AT + 4 * 511) == 0x601F0F55u);
    }
}

/* A clear of all of a surface, which waits for what is drawn next where the card draws in
 * tiles (RECOMP_NV2A_VK_TILES): drawn over, sampled, cleared again, left as it is; and
 * draws with and without depths in one another's passes. */
static void test_whole_clears(void)
{
    const uint32_t swizzled = 0x0228u | 5u << 16 | 4u << 24, c = 0xFF405060u;
    uint32_t x, y, mx, my, wrong = 0, i;

    xbox_swizzle_masks(32, 16, &mx, &my);

    /* Cleared as rows, then drawn into as swizzled: as D3D clears a cube's face. */
    for (i = 0; i < 2; i++) {
        mark();
        paint_rainbow(C_AT, 128, swizzled);
        surface(C_AT, 32, 16, 128, 0x0128);
        clear(c + i);
        surface(C_AT, 32, 16, 128, swizzled);
        rect(0, 0, 4, 4, 0xFFABCDEFu);
        main_surface();
        flip();
        for (y = 0; y < 16; y++)
            for (x = 0; x < 32; x++)
                wrong += word(C_AT + 4 * (swizzle_deposit(x, mx) | swizzle_deposit(y, my)))
                      != (x < 4 && y < 4 ? 0xFFABCDEFu : c + i);
        CHECK(wrong == 0);
        CHECK(!fewer_passes() || rearranged() == 0);
    }

    /* Half of it as rows: the other half stays. */
    paint_rainbow(C_AT, 128, 0x0128);
    surface(C_AT, 32, 8, 128, 0x0128);
    clear(c);
    main_surface();
    flip();
    CHECK(word(C_AT) == c && word(C_AT + 128 * 7 + 124) == c);
    CHECK(word(C_AT + 128 * 8) == rainbow(0, 8) && word(C_AT + 128 * 15 + 124) == rainbow(31, 15));

    /* Nothing drawn after it: sampled, and in guest memory. */
    surface(A_AT, 32, 16, 128, 0x0128);
    clear(0xFF112233u);
    surface(B_AT, 32, 16, 128, 0x0128);
    clear(0xFF778899u);
    show();
    clear(0xFF000000u);
    bind_linear(A_AT, 0x12, 32, 16, 128);
    quad(0, 0, 32, 16, 0, 32, 16);
    flip();
    CHECK(pixel(3, 3) == 0xFF112233u && pixel(40, 3) == 0xFF000000u);
    CHECK(word(A_AT) == 0xFF112233u && word(B_AT + 128 * 15 + 124) == 0xFF778899u);
    pass(4);
    method(0x1B0C, 0x0003FFC0u);

    /* The colours, then the depths; the depths again halfway. */
    method(0x1D90, 0xFF010203u);
    method(0x1D94, 0xF0);
    method(0x1D8C, 0x80000000u);
    method(0x1D94, 0x03);
    method(0x0354, 0x201);                       /* less */
    method(0x035C, 1);
    method(0x030C, 1);
    diffuse(0xFFFF0000u);
    quad(0, 0, 8, 8, 9000000.0f, 1, 1);          /* behind the clear's */
    diffuse(0xFF00FF00u);
    quad(8, 0, 16, 8, 8000000.0f, 1, 1);         /* in front */
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 0x03);
    diffuse(0xFF0000FFu);
    quad(12, 0, 20, 8, 9000000.0f, 1, 1);        /* in front now */

    /* Without depths elsewhere, back here without, then with them. */
    method(0x030C, 0);
    surface(A_AT, 32, 16, 128, 0x0128);
    rect(0, 0, 4, 4, 0xFF445566u);
    main_surface();
    rect(24, 0, 28, 8, 0xFFFFFF00u);
    method(0x030C, 1);
    diffuse(0xFFFFFFFFu);
    quad(16, 4, 32, 8, 10000000.0f, 1, 1);       /* behind the blue one */
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
    flip();
    CHECK(pixel(2, 2) == 0xFF010203u && pixel(9, 2) == 0xFF00FF00u && pixel(13, 2) == 0xFF0000FFu);
    CHECK(pixel(17, 6) == 0xFF0000FFu && pixel(22, 6) == 0xFFFFFFFFu);
    CHECK(pixel(25, 2) == 0xFFFFFF00u && pixel(25, 6) == 0xFFFFFFFFu);
    CHECK(word(A_AT) == 0xFF445566u && word(A_AT + 20) == 0xFF112233u);
}

/* Swizzled surfaces inside one another, as mip levels drawn one by one: their
 * pixels move between them on the card, tile by tile, not through memory. */
#define TILES_AT 0xD0000u

static void test_drawn_tiles(void)
{
    const uint32_t outer = 0x0228u | 5u << 16 | 5u << 24, tile = 0x0228u | 3u << 16 | 3u << 24;
    uint32_t mx, my, x, y, n, inner, wrong = 0;

    xbox_swizzle_masks(32, 32, &mx, &my);
    inner = TILES_AT + 4 * (swizzle_deposit(16, mx) | swizzle_deposit(8, my));
    for (n = 0; n < 32 * 32; n++) {
        uint32_t v = 0xFF000000u | (n * 0x010203u & 0xFFFFFFu);
        memcpy(s_mem + TILES_AT + 4 * n, &v, 4);
    }

    /* An 8x8 drawn at (16, 8) of a 32x32, then the 32x32 drawn without a clear. */
    mark();
    paint(inner, 8, 8, 32, tile, 0xFF00FF00u);
    rect(0, 0, 4, 4, 0xFFFF0000u);
    surface(TILES_AT, 32, 32, 128, outer);
    rect(0, 0, 2, 2, 0xFF0000FFu);
    main_surface();
    flip();
    CHECK(waited_for(1) && (rearranged() == 1 || s_touch));
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++) {
            uint32_t want;

            n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            if (x < 2 && y < 2)
                want = 0xFF0000FFu;
            else if (x >= 16 && x < 24 && y >= 8 && y < 16)
                want = x < 20 && y < 12 ? 0xFFFF0000u : 0xFF00FF00u;
            else
                want = 0xFF000000u | (n * 0x010203u & 0xFFFFFFu);
            wrong += word(TILES_AT + 4 * n) != want;
        }
    CHECK(wrong == 0);

    /* The 32x32 drawn over the tile, then the 8x8 sampled: through memory. */
    mark();
    surface(TILES_AT, 32, 32, 128, outer);
    method(0x1E70, 0);
    pass(4);
    rect(16, 8, 20, 12, 0xFFFF00FFu);
    show();
    clear(0);
    bind_texture(inner, 0x06, 3, 3);
    quad(0, 0, 8, 8, 0, 1, 1);
    flip();
    CHECK(pixel(1, 1) == 0xFFFF00FFu && pixel(5, 5) == 0xFF00FF00u);
    method(0x1E70, 0);
    pass(4);
}

/* A picture drawn as rows, as swizzled, then smaller pictures drawn into tiles of
 * it and sampled, then rows again over all of them: no copy through memory. */
#define CHAIN_AT 0xD8000u

static uint32_t chain_want(uint32_t x, uint32_t y)
{
    if (x < 4 && y < 4)
        return 0xFF200000u;
    if (x >= 8 && x < 16 && y >= 8 && y < 16)
        return 0xFF300000u;
    if (x >= 16 && x < 24 && y < 8)
        return 0xFF400000u;
    return 0xFF100000u;
}

static void test_drawn_chain(void)
{
    const uint32_t outer = 0x0228u | 5u << 16 | 5u << 24;
    const uint32_t tile16 = 0x0228u | 4u << 16 | 4u << 24, tile8 = 0x0228u | 3u << 16 | 3u << 24;
    uint32_t mx, my, x, y, n, want, wrong = 0;

    xbox_swizzle_masks(32, 32, &mx, &my);
    mark();
    paint(CHAIN_AT, 32, 32, 128, 0x0128, 0xFF100000u);
    surface(CHAIN_AT, 32, 32, 128, outer);
    rect(0, 0, 4, 4, 0xFF200000u);
    surface(CHAIN_AT, 16, 16, 64, tile16);       /* its first quarter */
    rect(8, 8, 16, 16, 0xFF300000u);
    show();
    clear(0);
    bind_texture(CHAIN_AT, 0x06, 4, 4);
    quad(0, 0, 16, 16, 0, 1, 1);
    surface(CHAIN_AT + 4 * 256, 8, 8, 32, tile8);  /* at (16, 0) */
    method(0x1E70, 0);
    pass(4);
    rect(0, 0, 8, 8, 0xFF400000u);
    surface(CHAIN_AT, 32, 32, 128, 0x0128);
    rect(28, 28, 32, 32, 0xFF500000u);
    main_surface();
    flip();
    CHECK(waited_for(1) && (rearranged() == 6 || s_touch));
    CHECK(pixel(1, 1) == 0xFF200000u && pixel(5, 5) == 0xFF100000u
          && pixel(10, 10) == 0xFF300000u);
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++) {
            n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            want = n % 32 >= 28 && n / 32 >= 28 ? 0xFF500000u : chain_want(x, y);
            wrong += word(CHAIN_AT + 4 * n) != want;
        }
    CHECK(wrong == 0);
    method(0x1E70, 0);
    pass(4);
}

/* Part of a swizzled picture sampled: placed from the picture on the card, and
 * a newer tile drawn into another part of it stays there. */
#define NEWER_AT 0xDC000u

static void test_drawn_newer_stays(void)
{
    const uint32_t outer = 0x0228u | 5u << 16 | 5u << 24, tile8 = 0x0228u | 3u << 16 | 3u << 24;
    uint32_t mx, my, x, y, n, want, wrong = 0;
    Nv2aVkStats st;

    xbox_swizzle_masks(32, 32, &mx, &my);
    paint(NEWER_AT, 32, 32, 128, outer, 0xFF000000u);
    rect(0, 0, 32, 32, 0xFF600000u);            /* drawn: newer than memory */
    surface(NEWER_AT + 4 * 256, 8, 8, 32, tile8);  /* at (16, 0) */
    rect(0, 0, 8, 8, 0xFF700000u);
    show();
    clear(0);
    mark();
    bind_texture(NEWER_AT, 0x06, 3, 3);         /* (0, 0) to (8, 8): no surface */
    quad(0, 0, 8, 8, 0, 1, 1);
    nv2a_vk_stats(&st);
    CHECK(st.mid_frame == s_mark.mid_frame || s_touch);
    flip();
    CHECK(pixel(3, 3) == 0xFF600000u);
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++) {
            n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            want = x >= 16 && x < 24 && y < 8 ? 0xFF700000u : 0xFF600000u;
            wrong += word(NEWER_AT + 4 * n) != want;
        }
    CHECK(wrong == 0);
    method(0x1E70, 0);
    pass(4);
}

/* A tile of a swizzled picture sampled while another tile of it is drawn into:
 * its part copied on the card. */
#define SIBLING_AT 0xDD000u

static void test_drawn_sibling(void)
{
    const uint32_t outer = 0x0228u | 5u << 16 | 5u << 24, tile8 = 0x0228u | 3u << 16 | 3u << 24;
    uint32_t mx, my, x, y, n, want, wrong = 0;
    Nv2aVkStats st;

    xbox_swizzle_masks(32, 32, &mx, &my);
    paint(SIBLING_AT, 8, 8, 32, tile8, 0xFF000000u);        /* tile A at (0, 0) */
    surface(SIBLING_AT, 32, 32, 128, outer);                /* then all of it */
    rect(0, 0, 32, 32, 0xFF100000u);
    rect(0, 0, 8, 8, 0xFF200000u);
    surface(SIBLING_AT + 4 * 256, 8, 8, 32, tile8);         /* tile B at (16, 0) */
    rect(0, 0, 4, 4, 0xFF300000u);
    mark();
    pass(8);
    bind_texture(SIBLING_AT, 0x06, 3, 3);                   /* A, into B */
    quad(0, 0, 8, 8, 0, 1, 1);
    nv2a_vk_stats(&st);
    CHECK(st.mid_frame == s_mark.mid_frame || s_touch);
    main_surface();
    flip();
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++) {
            n = swizzle_deposit(x, mx) | swizzle_deposit(y, my);
            want = (x < 8 || (x >= 16 && x < 24)) && y < 8 ? 0xFF200000u : 0xFF100000u;
            wrong += word(SIBLING_AT + 4 * n) != want;
        }
    CHECK(wrong == 0);
    method(0x1E70, 0);
    pass(4);
}

/* Levels drawn, then sampled with signed channels: made on the card, the same
 * as through guest memory. */
#define SIGNED_AT 0xDE000u

static void signed_quads(float x)
{
    show();
    bind_texture(SIGNED_AT, 0x06, 3, 3);
    method(0x1B04, 0x28u | 0x06u << 8 | 2u << 16 | 3u << 20 | 3u << 24);   /* two levels */
    method(0x1B14, 0x01012000u | 0xF0000000u);                              /* all signed */
    quad(x, 0, x + 8, 8, 0, 1, 1);
    quad(x, 8, x + 4, 12, 0, 1, 1);
}

static void test_drawn_signed(void)
{
    const uint32_t tile8 = 0x0228u | 3u << 16 | 3u << 24, tile4 = 0x0228u | 2u << 16 | 2u << 24;
    uint32_t x, y, card[12][8], wrong = 0, lit = 0;
    Nv2aVkStats st;

    paint(SIGNED_AT, 8, 8, 32, tile8, 0xFF000000u);
    rect(0, 0, 4, 4, 0x40C08020u);
    rect(4, 0, 8, 4, 0x7F01FF10u);
    rect(0, 4, 8, 8, 0x30507090u);
    paint(SIGNED_AT + 256, 4, 4, 16, tile4, 0xFF000000u);   /* level 1 */
    rect(0, 0, 4, 4, 0x60406020u);
    mark();
    clear(0);
    signed_quads(0);
    nv2a_vk_stats(&st);
    CHECK(st.mid_frame == s_mark.mid_frame || s_touch);
    flip();
    for (y = 0; y < 12; y++)
        for (x = 0; x < 8; x++)
            card[y][x] = pixel(x, y);
    nv2a_vk_textures_via_ram(1);                /* through guest memory */
    clear(0);
    signed_quads(0);
    flip();
    nv2a_vk_textures_via_ram(0);
    for (y = 0; y < 12; y++)
        for (x = 0; x < (y < 8 ? 8u : 4u); x++) {
            wrong += pixel(x, y) != card[y][x];
            lit += (card[y][x] & 0xFFFFFFu) != 0;
        }
    CHECK(wrong == 0 && lit > 0);
    method(0x1E70, 0);
    pass(4);
}

/* A new target over three older surfaces: two of its tiles, and one of its own
 * size at an offset that is no tile, sticking out past its end. All of it on
 * the card; what sticks out stays the older surface's. */
#define OFFSET_AT 0xDF000u

static void test_drawn_offset(void)
{
    const uint32_t tile16 = 0x0228u | 4u << 16 | 4u << 24, tile8 = 0x0228u | 3u << 16 | 3u << 24;
    const uint32_t tile4 = 0x0228u | 2u << 16 | 2u << 24;
    uint32_t n, want, wrong = 0;

    for (n = 0; n < 400; n++)
        memcpy(s_mem + OFFSET_AT + 4 * n, "\x5A\x5A\x5A\x5A", 4);
    mark();
    paint(OFFSET_AT + 4 * 80, 16, 16, 64, tile16, 0xFF100000u);  /* texels 80 to 335 */
    paint(OFFSET_AT, 8, 8, 32, tile8, 0xFF200000u);             /* 0 to 63 */
    paint(OFFSET_AT + 4 * 64, 4, 4, 16, tile4, 0xFF300000u);    /* 64 to 79 */
    surface(OFFSET_AT, 16, 16, 64, tile16);                     /* 0 to 255 */
    method(0x1E70, 0);
    pass(4);
    rect(0, 0, 2, 2, 0xFF400000u);                              /* texels 0 to 3 */
    main_surface();
    flip();
    CHECK(waited_for(1));
    for (n = 0; n < 400; n++) {
        want = n < 4 ? 0xFF400000u : n < 64 ? 0xFF200000u : n < 80 ? 0xFF300000u
             : n < 336 ? 0xFF100000u : 0x5A5A5A5Au;
        wrong += word(OFFSET_AT + 4 * n) != want;
    }
    CHECK(wrong == 0);
    method(0x1E70, 0);
    pass(4);
}

/* What nothing on the card can do goes through memory, and is right. */
static void test_drawn_fallback(void)
{
    Nv2aVkStats st;

    mark();
    paint(A_AT, 16, 16, 32, 0x0123, 0xFF000000u);
    rect(0, 0, 8, 16, 0xFFFF0000u);              /* 0xF800: R6G5B5's 62, 0, 0 */
    show();
    clear(0);
    bind_linear(A_AT, 0x37, 16, 16, 32);
    quad(0, 0, 16, 16, 0, 16, 16);
    flip();
    nv2a_vk_stats(&st);
    CHECK(st.mid_frame == s_mark.mid_frame + 1 || s_touch);
    CHECK(close_to(pixel(3, 3), 0xFFFB0000u, 1) && pixel(11, 3) == 0xFF000000u);
}

/* Over a flip, and under what the title's CPU writes. */
static void test_drawn_kept(void)
{
    uint32_t v = 0xFF777777u;

    paint(A_AT, 16, 16, 64, 0x0128, 0xFF000000u);
    rect(0, 0, 8, 16, 0xFF00FF00u);
    main_surface();
    flip();
    mark();
    show();
    clear(0xFF000000u);
    bind_linear(A_AT, 0x12, 16, 16, 64);
    quad(0, 0, 16, 16, 0, 16, 16);               /* the last frame's */
    CHECK(copies() == 0);
    surface(A_AT, 16, 16, 64, 0x0128);
    method(0x1E70, 0);
    pass(4);
    rect(8, 0, 12, 16, 0xFF0000FFu);             /* drawn, then written to */
    memcpy(s_mem + A_AT + 4 * 14, &v, 4);
    memcpy(s_mem + A_AT + 64 + 4 * 14, &v, 4);
    memcpy(s_mem + A_AT + 64 * 3, &v, 4);
    show();
    surface(COLOR_AT, W, H, W * 4, 0x0128);
    bind_linear(A_AT, 0x12, 16, 16, 64);
    quad(20, 0, 36, 16, 0, 16, 16);
    flip();
    CHECK(pixel(3, 3) == 0xFF00FF00u && pixel(9, 3) == 0xFF000000u);
    CHECK(pixel(29, 3) == 0xFF0000FFu && pixel(21, 2) == 0xFF00FF00u);
    CHECK(word(A_AT + 4 * 14) == v && word(A_AT + 64 + 4 * 14) == v
          && word(A_AT + 64 * 3) == v);
    CHECK(word(A_AT) == 0xFF00FF00u && word(A_AT + 4 * 9) == 0xFF0000FFu);
    CHECK(waited_for(1));
    show();
    quad(20, 0, 36, 16, 0, 16, 16);
    flip();
    CHECK(pixel(34, 0) == v && pixel(34, 1) == v && pixel(20, 3) == v);
    CHECK(pixel(29, 3) == 0xFF0000FFu);
}

/* The clip gets taller in the frame that draws into it. */
static void test_drawn_growing(void)
{
    mark();
    paint(0xB4000u, 16, 8, 64, 0x0128, 0xFF000000u);
    rect(0, 0, 16, 8, 0xFF112233u);
    surface(0xB4000u, 16, 16, 64, 0x0128);
    rect(0, 12, 16, 16, 0xFF445566u);
    main_surface();
    flip();
    CHECK(word(0xB4000u + 64 * 7) == 0xFF112233u && word(0xB4000u + 64 * 12) == 0xFF445566u);
    CHECK(waited_for(1));
}

/* A picture at random: its memory, layout, size and pixels. */
typedef struct { uint32_t at, w, h, pitch, swizzled, kind, bytes; } Shape;

static Shape random_shape(void)
{
    static const uint32_t bytes[3] = { 4, 1, 2 };
    Shape s;

    s.kind = rnd() % 4 ? 0 : 1 + rnd() % 2;
    s.bytes = bytes[s.kind];
    s.swizzled = rnd() % 2;
    s.w = 16u << rnd() % 2;
    s.h = 8u << rnd() % 3;
    s.pitch = s.swizzled || rnd() % 2 ? s.w * s.bytes : 128;
    if (!s.swizzled && s.pitch < 64)
        s.pitch = 64;
    s.at = A_AT + (rnd() % 16) * 0x100u;        /* at offsets that are no tile, too */
    return s;
}

static void random_target(const Shape *s)
{
    static const uint32_t color[3] = { 0x8, 0x9, 0xA };

    surface(s->at, s->w, s->h, s->pitch,
            0x0020u | color[s->kind] | (s->swizzled ? 0x200u : 0x100u)
            | (s->w == 16 ? 4u : 5u) << 16 | (s->h == 8 ? 3u : s->h == 16 ? 4u : 5u) << 24);
}

static void random_texture(const Shape *s)
{
    static const uint32_t rows[3] = { 0x12, 0x13, 0x17 }, swizzled[3] = { 0x06, 0x00, 0x28 };

    if (s->swizzled)
        bind_texture(s->at, swizzled[s->kind], s->w == 16 ? 4 : 5,
                     s->h == 8 ? 3 : s->h == 16 ? 4 : 5);
    else
        bind_linear(s->at, rows[s->kind], s->w, s->h, s->pitch);
}

/* Nonzero: it was a flip. */
static int random_operation(int writes)
{
    Shape a = random_shape(), b = random_shape();
    uint32_t x = rnd() % 12, y = rnd() % 6, c = rnd(), what = rnd() % 16;

    random_target(&a);
    method(0x1E70, 0);
    pass(4);
    if (what < 6) {
        rect((float)x, (float)y, (float)x + 5, (float)y + 4, c);
    } else if (what < 8) {
        method(0x1D98, (a.w - 1) << 16);         /* not cut to the clip */
        method(0x1D9C, (a.h - 1) << 16);
        method(0x1D90, c);
        method(0x1D94, what == 6 ? 0xF0u : (rnd() & 0xF0u));
    } else if (what < 14) {
        pass(8);
        random_texture(&b);
        quad((float)x, (float)y, (float)(x + b.w), (float)(y + b.h), 0,
             b.swizzled ? 1.0f : (float)b.w, b.swizzled ? 1.0f : (float)b.h);
    } else {
        main_surface();
        flip();
        return writes && what == 15 ? 2 : 1;
    }
    return 0;
}

static uint64_t random_frames(void)
{
    uint64_t sum = 1469598103934665603ull;
    unsigned op, i;

    memset(s_mem + A_AT, 0x5A, 0x10000);
    for (op = 0; op < 1500; op++) {
        int flipped = random_operation(1);

        if (flipped)
            for (i = 0; i < 0x10000; i++)
                sum = (sum ^ s_mem[A_AT + i]) * 1099511628211ull;
        if (flipped == 2)                        /* and the title writes some */
            for (i = 0; i < 8; i++)
                s_mem[A_AT + rnd() % 0x2000] = (uint8_t)rnd();
    }
    main_surface();
    method(0x1D98, (W - 1u) << 16);
    method(0x1D9C, (H - 1u) << 16);
    flip();
    return sum;
}

/* Anything drawn and sampled as anything, on the card and through memory. */
static void test_drawn_random(void)
{
    unsigned round;

    for (round = 1; round <= 2; round++) {
        uint64_t card, memory;
        Nv2aVkStats st;

        mark();
        s_seed = round;
        card = random_frames();
        nv2a_vk_stats(&st);
        s_seed = round;
        nv2a_vk_textures_via_ram(1);
        memory = random_frames();
        nv2a_vk_textures_via_ram(0);
        CHECK(card == memory);
        CHECK(st.rearranged > s_mark.rearranged + 50);
    }
}

/* 16 by 16 pixels, one texel to each (`to` of its range) from `off` and
 * `down` on. */
static void compared(float r, float q, float to, float off, float down)
{
    static const float at[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    unsigned i;

    method(0x1760 + 4 * 9, PB_FMT_F(4u, 16u));
    for (i = 0; i < 4; i++) {
        corner(i, 16 * at[i][0], 16 * at[i][1]);
        put_float(UV_AT + 16 * i, (to * at[i][0] + off) * q);
        put_float(UV_AT + 16 * i + 4, (to * at[i][1] + down) * q);
        put_float(UV_AT + 16 * i + 8, r * q);
        put_float(UV_AT + 16 * i + 12, q);
    }
    drawn_as(8, 4);
    method(0x1760 + 4 * 9, PB_FMT_F(2u, 8u));
    flip();
}

static void depth_quad(float x0, float x1, float z)
{
    method(0x1E70, 0);
    method(0x030C, 1);
    method(0x035C, 1);
    quad(x0, 0, x1, 16, z, 1, 1);
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x1E70, 2);
}

static void test_depth_textures(void)
{
    static const struct { uint32_t func; int under, same, over; } k[8] = {
        { 0, 0, 0, 0 }, { 1, 0, 0, 1 }, { 2, 0, 1, 0 }, { 3, 0, 1, 1 },
        { 4, 1, 0, 0 }, { 5, 1, 0, 1 }, { 6, 1, 1, 0 }, { 7, 1, 1, 1 } };
    static const struct { uint32_t color, bytes, v; float under, over; } m[6] = {
        { 0x2C, 2, 0x4000, 16000.0f, 17000.0f }, { 0x2D, 2, 0x8555, 2.66f, 2.67f },
        { 0x2A, 4, 0x40000012u, 4194300.0f, 4194308.0f },
        { 0x2B, 4, 0xE3000012u, 1.26e30f, 1.28e30f },
        { 0x30, 2, 0x4000, 16000.0f, 17000.0f },
        { 0x2E, 4, 0x40000012u, 4194300.0f, 4194308.0f } };
    unsigned i, x;

    clear(0);
    method(0x1D8C, 0x800000FFu);
    method(0x1D94, 0xF3);
    depth_quad(0, 8, 4000000.0f);
    bind_linear(ZETA_AT, 0x2E, W, H, W * 4);
    method(0x1E70, 2);
    pass(8);
    mark();
    for (i = 0; i < 8; i++) {
        method(0x1E6C, k[i].func);
        compared(3999000.0f, 1, 16, 0, 0);
        CHECK((pixel(3, 3) == 0xFFFFFFFFu) == k[i].under && (pixel(3, 3) == 0) == !k[i].under);
        compared(4000000.0f, 2, 16, 0, 0);          /* over q */
        CHECK((pixel(3, 3) == 0xFFFFFFFFu) == k[i].same);
        CHECK((pixel(12, 3) == 0xFFFFFFFFu) == k[i].under);
        compared(4001000.0f, 1, 16, 0, 0);
        CHECK((pixel(3, 3) == 0xFFFFFFFFu) == k[i].over);
    }
    CHECK(copies() == 1);
    method(0x1E6C, 1);
    compared(9000000.0f, 1, 16, 0, 0);
    CHECK(pixel(3, 3) == 0xFFFFFFFFu && pixel(12, 3) == 0xFFFFFFFFu);
    depth_quad(4, 8, 16000000.0f);               /* since drawn into */
    compared(5000000.0f, 1, 16, 0, 0);
    CHECK(pixel(2, 3) == 0xFFFFFFFFu && pixel(6, 3) == 0 && pixel(12, 3) == 0);
    method(0x1B14, 0x02062000u);                 /* four texels */
    compared(5000000.0f, 1, 16, 0.25f, 0);
    CHECK(close_to(pixel(3, 3), 0xBFBFBFBFu, 1) && pixel(2, 3) == 0xFFFFFFFFu && pixel(4, 3) == 0);
    compared(9000000.0f, 1, 16, 0, 12.25f);
    CHECK(close_to(pixel(6, 3), 0x40404040u, 1) && pixel(6, 2) == 0 && pixel(6, 4) == 0xFFFFFFFFu);
    mark();                                      /* not in this order */
    bind_texture(ZETA_AT, 0x2A, 4, 4);
    method(0x1E70, 2);
    compared(5000000.0f, 1, 1, 0, 0);
    CHECK(copies() == 0);
    bind_linear(ZETA_AT, 0x2E, W, H, W * 4);
    method(0x1E70, 2);
    method(0x1D8C, 0xFFFFFF00u);                 /* and cleared */
    method(0x1D94, 0x01);
    compared(5000000.0f, 1, 16, 0, 0);
    CHECK(pixel(2, 3) == 0);
    method(0x1E70, 1);                           /* without a third coordinate: 0 */
    method(0x1E6C, 6);
    compared(5000000.0f, 1, 16, 0, 0);
    CHECK(pixel(2, 3) == 0xFFFFFFFFu);
    method(0x1E70, 2);

    for (i = 0; i < 6; i++) {                    /* out of memory */
        for (x = 0; x < 256; x++)
            memcpy(s_mem + CUBE_AT + x * m[i].bytes, &m[i].v, m[i].bytes);
        if (m[i].color < 0x2E)
            bind_texture(CUBE_AT, m[i].color, 4, 4);
        else
            bind_linear(CUBE_AT, m[i].color, 16, 16, 16 * m[i].bytes);
        method(0x1E70, 2);
        method(0x1E6C, 1);
        compared(m[i].under, 1, m[i].color < 0x2E ? 1.0f : 16.0f, 0, 0);
        CHECK(pixel(3, 3) == 0);
        compared(m[i].over, 1, m[i].color < 0x2E ? 1.0f : 16.0f, 0, 0);
        CHECK(pixel(3, 3) == 0xFFFFFFFFu);
        flip();
    }
    method(0x1E6C, 0);
    method(0x1E70, 0);
    pass(4);
}

static unsigned refused(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    return st.refused - s_mark.refused;
}

/* 16 by 16 pixels of it as they are. */
static void texels(uint32_t at, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    show();
    if (pitch)
        bind_linear(at, color, w, h, pitch);
    else
        bind_texture(at, color, w, h);
    quad(0, 0, 16, 16, 0, pitch ? 16.0f : 1.0f, pitch ? 16.0f : 1.0f);
    flip();
}

/* Depths alone: no colour surface. */
static void no_colours(uint32_t zeta, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format)
{
    surface(0, w, h, pitch, format);
    method(0x0214, zeta);
    method(0x1D8C, 0xFFFFFF00u);
    method(0x1D94, 0xF3);                        /* colours too: nowhere */
}

/* Depth buffers without colours, as colours, and colours as depths. */
static void test_depth_kinds(void)
{
    static const uint32_t zeta[3] = { 0x12345678u, 0xFFFFFFFFu, 0x000001C0u };
    unsigned i;

    main_surface();
    clear(0);
    for (i = 0; i < 3; i++) {
        method(0x1D8C, zeta[i]);
        method(0x1D94, 0x03);
        texels(ZETA_AT, 0x12, W, H, W * 4);
        CHECK(close_to(pixel(3, 3) & 0xFFFFFF00u, zeta[i] & 0xFFFFFF00u, 0));
        CHECK((pixel(3, 3) & 0xFF) == (zeta[i] & 0xFF));
    }
    method(0x1D8C, 0x99u);                       /* the stencils alone */
    method(0x1D94, 0x02);
    texels(ZETA_AT, 0x12, W, H, W * 4);
    CHECK(pixel(3, 3) == 0x00000199u);
    method(0x0290, 0x1000);
    method(0x1D8C, 0xE30000FFu);
    method(0x1D94, 0x03);
    texels(ZETA_AT, 0x12, W, H, W * 4);
    CHECK(pixel(3, 3) == 0xE30000FFu);
    method(0x0290, 0);

    mark();
    no_colours(A_AT, 32, 16, 128, 0x0128);
    count_on();
    depth_quad(0, 8, 4000000.0f);
    ask(0);
    CHECK(answer(0) == 128 && refused() == 0);
    main_surface();
    bind_linear(A_AT, 0x2E, 32, 16, 128);
    method(0x1E70, 2);
    method(0x1E6C, 1);
    pass(8);
    compared(5000000.0f, 1, 16, 0, 0);
    CHECK(pixel(3, 3) == 0xFFFFFFFFu && pixel(12, 3) == 0);
    texels(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0x3D090000u && pixel(12, 3) == 0xFFFFFF00u);
    texels(A_AT, 0x1E, 32, 16, 128);
    CHECK(pixel(3, 3) == 0xFF090000u && pixel(12, 3) == 0xFFFFFF00u);
    /* Into a surface and as depths again. */
    mark();
    paint(B_AT, 16, 16, 64, 0x0128, 0);
    pass(8);
    bind_linear(A_AT, 0x12, 32, 16, 128);
    quad(0, 0, 16, 16, 0, 16, 16);
    main_surface();
    bind_linear(B_AT, 0x2E, 16, 16, 64);
    method(0x1E70, 2);
    compared(3999990.0f, 1, 16, 0, 0);
    CHECK(pixel(3, 3) == 0 && pixel(12, 3) == 0);
    compared(4000010.0f, 1, 16, 0, 0);
    CHECK(pixel(3, 3) == 0xFFFFFFFFu && pixel(12, 3) == 0);
    /* Drawn into since: the surface is newer, then the depths are. */
    paint(A_AT, 32, 16, 128, 0x0128, 0xFF804020u);
    texels(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0xFF804020u);
    no_colours(A_AT, 32, 16, 128, 0x0128);
    texels(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0xFFFFFF00u);

    for (i = 0; i < 2; i++) {                    /* 24 bits, and floating-point */
        paint(B_AT, 16, 16, 64, 0x0128, 0);
        rect(4, 2, 16, 16, i ? 0xE3000012u : 0x40000012u);
        main_surface();
        bind_linear(B_AT + 2 * 64 + 4 * 4, 0x2E + i, 8, 8, 64);
        method(0x1E70, 2);
        method(0x1E6C, 1);
        pass(8);
        mark();
        compared(i ? 1.26e30f : 4194300.0f, 1, 16, 0, 0);
        CHECK(pixel(3, 3) == 0);
        compared(i ? 1.28e30f : 4194308.0f, 1, 16, 0, 0);
        CHECK(pixel(3, 3) == 0xFFFFFFFFu && pixel(7, 7) == 0xFFFFFFFFu);
        CHECK(rearranged() == 1 || s_touch);     /* made once, by the pass */
        rect(0, 0, 1, 1, 0);
    }
    no_colours(C_AT, 16, 16, 64, 0x04040228u);   /* swizzled */
    depth_quad(0, 8, 4000000.0f);
    texels(C_AT, 0x06, 4, 4, 0);
    CHECK(pixel(3, 3) == 0x3D090000u && pixel(12, 3) == 0xFFFFFF00u);
    method(0x1E6C, 0);
    method(0x1E70, 0);
    pass(4);

    /* A surface's pixels, then its memory a depth buffer: they are its depths. */
    paint(B_AT, 16, 16, 64, 0x0128, 0x3D09005Au);  /* 4000000, stencil 0x5A */
    rect(8, 0, 16, 16, 0xFFFFFF00u);
    surface(C_AT, 16, 16, 64, 0x0128);
    method(0x0214, B_AT);
    method(0x1D90, 0);
    method(0x1D94, 0xF0);
    method(0x030C, 1);
    method(0x0354, 0x201);                       /* less, not written */
    method(0x035C, 0);
    diffuse(0xFFFFFFFFu);
    quad(0, 0, 16, 8, 4000010.0f, 1, 1);
    diffuse(0xFF0000FFu);
    quad(0, 8, 16, 16, 3999990.0f, 1, 1);
    method(0x030C, 0);
    texels(C_AT, 0x12, 16, 16, 64);
    CHECK(pixel(3, 3) == 0 && pixel(12, 3) == 0xFFFFFFFFu);
    CHECK(pixel(3, 12) == 0xFF0000FFu && pixel(12, 12) == 0xFF0000FFu);
    /* Cleared since: the clear's. */
    paint(B_AT, 16, 16, 64, 0x0128, 0xFFFFFF00u);
    surface(C_AT, 16, 16, 64, 0x0128);
    method(0x0214, B_AT);
    method(0x1D90, 0);
    method(0x1D8C, 0);
    method(0x1D94, 0xF3);
    method(0x030C, 1);
    diffuse(0xFFFFFFFFu);
    quad(0, 0, 16, 16, 10.0f, 1, 1);
    method(0x030C, 0);
    method(0x0354, 0x207);
    texels(C_AT, 0x12, 16, 16, 64);
    CHECK(pixel(3, 3) == 0 && pixel(12, 12) == 0);
    method(0x1E70, 0);
    pass(4);
    main_surface();
}

#define PICTURE_AT 0xC8000u

/* texels(), and in guest memory to be checked with copy-back NEVER too. */
static void texels_stored(uint32_t at, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    texels(at, color, w, h, pitch);
    nv2a_vk_store();
}

/* A depth buffer's memory the title writes itself, then samples as colours:
 * its own picture, until the depths are drawn again in a later frame. */
static void test_title_over_depth(void)
{
    uint32_t x, y;

    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            uint32_t v = 0xFF000000u | y << 16 | x << 8 | 0x5A;
            memcpy(s_mem + PICTURE_AT + y * 128 + 4 * x, &v, 4);
        }
    /* Not the picture already: the depths never reach memory here, so the
     * title's write is seen only as a change. */
    memset(s_mem + A_AT, 0, 16 * 128);
    flip();
    main_surface();
    clear(0);
    no_colours(A_AT, 32, 16, 128, 0x0128);
    depth_quad(0, 8, 4000000.0f);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0x3D090000u);
    for (y = 0; y < 16; y++)
        memcpy(s_mem + A_AT + y * 128, s_mem + PICTURE_AT + (y + 1) % 16 * 128, 128);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0xFF04035Au && pixel(12, 5) == 0xFF060C5Au);
    flip();
    main_surface();
    clear(0);
    no_colours(A_AT, 32, 16, 128, 0x0128);
    depth_quad(0, 8, 4000000.0f);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0x3D090000u);
    main_surface();
}

/* 2D copies (IMAGE_BLIT) while the GPU draws: from and into drawn surfaces, and
 * into a depth buffer's memory, which a colour texture then reads as copied
 * until the depths are drawn again. */
static void blit_object(uint32_t slot, uint32_t handle, uint32_t inst,
                        uint32_t w0, uint32_t w1)
{
    s_ramin[slot * 2] = handle;
    s_ramin[slot * 2 + 1] = 0x80000000u | (inst >> 4);
    s_ramin[inst / 4] = w0;
    s_ramin[inst / 4 + 1] = w1;
    s_ramin[inst / 4 + 2] = 0;
}

static void blit_rect(uint32_t from, uint32_t spitch, uint32_t to, uint32_t dpitch,
                      uint32_t w, uint32_t h)
{
    nv2a_pb_exec_method(3, 0x300, 0x0A);                /* A8R8G8B8 */
    nv2a_pb_exec_method(3, 0x304, dpitch << 16 | spitch);
    nv2a_pb_exec_method(3, 0x308, from);
    nv2a_pb_exec_method(3, 0x30C, to);
    nv2a_pb_exec_method(2, 0x300, 0);
    nv2a_pb_exec_method(2, 0x304, 0);
    nv2a_pb_exec_method(2, 0x308, h << 16 | w);
}

/* The 2D objects on subchannels 2 and 3, copying as they are. */
static void blit_setup(void)
{
    blit_object(0, 0x11, 0x1000, 0x62, 0);              /* 2D surfaces */
    blit_object(1, 0x10, 0x1010, 0x9F, 0);              /* blit */
    blit_object(2, 0x03, 0x1020, 0x3000u | 0x3D, MEM_BYTES - 1);
    nv2a_pb_exec_method(3, 0, 0x11);
    nv2a_pb_exec_method(2, 0, 0x10);
    nv2a_pb_exec_method(3, 0x184, 0x03);
    nv2a_pb_exec_method(3, 0x188, 0x03);
    nv2a_pb_exec_method(2, 0x2FC, 3);                   /* SRCCOPY */
}

static void test_blits(void)
{
    uint32_t x, y;

    blit_setup();
    for (y = 0; y < 16; y++)
        for (x = 0; x < 32; x++) {
            uint32_t v = 0xFF000000u | y << 16 | x << 8 | 0x5A;
            memcpy(s_mem + PICTURE_AT + y * 128 + 4 * x, &v, 4);
        }

    /* Into a depth buffer's memory: the picture, then the depths again. */
    main_surface();
    clear(0);
    no_colours(A_AT, 32, 16, 128, 0x0128);
    depth_quad(0, 8, 4000000.0f);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0x3D090000u);
    blit_rect(PICTURE_AT, 128, A_AT, 128, 32, 16);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0xFF03035Au && pixel(12, 5) == 0xFF050C5Au);
    no_colours(A_AT, 32, 16, 128, 0x0128);
    depth_quad(0, 8, 4000000.0f);
    texels_stored(A_AT, 0x12, 32, 16, 128);
    CHECK(pixel(3, 3) == 0x3D090000u);

    /* Out of a surface the GPU drew, and into one: what was drawn reaches the
     * copy, and the copy reaches a texture of the surface. */
    paint(B_AT, 16, 16, 64, 0x0128, 0xFF804020u);
    blit_rect(B_AT, 64, C_AT, 64, 16, 16);
    CHECK(word(C_AT + 5 * 64 + 12) == 0xFF804020u);
    paint(B_AT, 16, 16, 64, 0x0128, 0xFF102030u);
    blit_rect(PICTURE_AT + 4 * 128, 128, B_AT + 64 + 8, 64, 4, 2);  /* rows 4-5 to (2, 1) */
    texels_stored(B_AT, 0x12, 16, 16, 64);
    CHECK(pixel(3, 1) == 0xFF04015Au && pixel(5, 2) == 0xFF05035Au);
    CHECK(pixel(1, 1) == 0xFF102030u && pixel(6, 1) == 0xFF102030u);
    CHECK(pixel(3, 3) == 0xFF102030u);
    main_surface();
}

/* The window is the back end's from its start, with copy-back always and no
 * swap chain: the host's window never draws a frame from guest memory. */
static void test_window_claimed(void)
{
#if defined(_WIN32)
    CHECK(s_external == 3 && !nv2a_vk_present_on());
    main_surface();
    clear(0xFF102030u);
    flip();
    CHECK(s_external == 3 && s_windowed == 0);
#endif
}

#define BLIT_FROM_AT 0xE8000u
#define BLIT_TO_AT   0xEC000u

/* A 2D copy of a drawn surface, whole, to memory with no surface yet: done on
 * the card, with nothing copied back, and the destination samples as the
 * copy. Guest memory there stays as it was until the copy is stored. */
static void test_blit_on_card(void)
{
    Nv2aVkStats before, after;

    blit_setup();
    memset(s_mem + BLIT_TO_AT, 0x11, 16 * 64);
    paint(BLIT_FROM_AT, 16, 16, 64, 0x0128, 0xFF804020u);
    rect(4, 2, 12, 10, 0xFF20C040u);
    nv2a_vk_stats(&before);
    blit_rect(BLIT_FROM_AT, 64, BLIT_TO_AT, 64, 16, 16);
    nv2a_vk_stats(&after);
    CHECK(after.blits_card == before.blits_card + 1);
    CHECK(after.blits_memory == before.blits_memory);
    CHECK(after.back_by[NV2A_VK_BACK_BLIT] == before.back_by[NV2A_VK_BACK_BLIT]);
    CHECK(s_touch || word(BLIT_TO_AT + 5 * 64 + 4 * 5) == 0x11111111u);
    texels(BLIT_TO_AT, 0x12, 16, 16, 64);
    CHECK(pixel(1, 1) == 0xFF804020u && pixel(5, 5) == 0xFF20C040u);
    CHECK(pixel(11, 9) == 0xFF20C040u && pixel(12, 10) == 0xFF804020u);
    nv2a_vk_stats(&after);
    CHECK(after.back_by[NV2A_VK_BACK_BLIT] == before.back_by[NV2A_VK_BACK_BLIT]);
    nv2a_vk_store();
    CHECK(word(BLIT_TO_AT + 5 * 64 + 4 * 5) == 0xFF20C040u);
    main_surface();
}

/* Part of each row of a drawn surface: copied through guest memory as before,
 * counted with its reason. */
static void test_blit_through_memory(void)
{
    Nv2aVkStats before, after;

    blit_setup();
    paint(BLIT_FROM_AT, 16, 16, 64, 0x0128, 0xFF102030u);
    rect(0, 0, 16, 16, 0xFF102030u);
    nv2a_vk_stats(&before);
    blit_rect(BLIT_FROM_AT, 64, BLIT_TO_AT, 64, 8, 16);
    nv2a_vk_stats(&after);
    CHECK(after.blits_card == before.blits_card);
    CHECK(after.blits_memory == before.blits_memory + 1);
    CHECK(after.blit_by[NV2A_VK_BLIT_ROWS] == before.blit_by[NV2A_VK_BLIT_ROWS] + 1);
    CHECK(s_touch || after.back_by[NV2A_VK_BACK_BLIT] > before.back_by[NV2A_VK_BACK_BLIT]);
    CHECK(word(BLIT_TO_AT + 3 * 64 + 4 * 7) == 0xFF102030u);
    main_surface();
}

/* A quad with its left side's w and its right side's, of surface pixels. */
static void sloped(float x0, float x1, float y1, float w0, float w1)
{
    unsigned i;

    for (i = 0; i < 4; i++) {
        float w = i == 1 || i == 2 ? w1 : w0;

        corner(i, i == 1 || i == 2 ? x1 : x0, i >= 2 ? y1 : 0);
        put_float(POS_AT + 16 * i + 12, w);
    }
    drawn_as(8, 4);
}

static void w_quad(float x0, float x1, float w, uint32_t argb)
{
    diffuse(argb);
    s_quad_w = w;
    quad(x0, 0, x1, 8, w < 5000.0f ? 16000000.0f : 10.0f, 1, 1);    /* not as z */
    s_quad_w = 1.0f;
}

/* SET_CONTROL0's Z_PERSPECTIVE_ENABLE: depths are w. */
static void test_w_buffer(void)
{
    const uint32_t red = 0xFFFF0000u, green = 0xFF00FF00u, blue = 0xFF0000FFu, back = 0xFF000000u;
    unsigned i;

    for (i = 0; i < 2; i++) {                    /* the next frame's too */
        main_surface();
        method(0x1E70, 0);
        pass(4);
        clear(back);
        method(0x0290, 0x10000);
        method(0x030C, 1);
        method(0x035C, 1);
        method(0x0354, 0x201);                   /* less */
        w_quad(0, 16, 5000.0f, red);
        w_quad(4, 8, 6000.0f, green);
        w_quad(8, 12, 4999.0f, blue);
        method(0x0354, 0x202);                   /* equal */
        w_quad(0, 2, 5000.0f, green);
        w_quad(2, 4, 5001.0f, green);
        method(0x0354, 0x206);                   /* greater or equal */
        w_quad(12, 14, 5000.0f, green);
        w_quad(14, 16, 4990.0f, green);
        method(0x0354, 0x201);
        method(0x0338, 1);                       /* an offset, in units */
        method_float(0x0388, -20.0f);
        w_quad(2, 4, 5010.0f, blue);
        method_float(0x0388, 0.0f);
        method(0x0338, 0);
        method_float(0x0394, 2000.0f);           /* the range */
        method_float(0x0398, 8000.0f);
        w_quad(20, 24, 1990.0f, red);
        w_quad(24, 28, 2010.0f, red);
        w_quad(28, 32, 7990.0f, red);
        w_quad(32, 36, 8010.0f, red);
        method(0x1D78, 0x10);                    /* held, not left out */
        w_quad(36, 40, 1990.0f, red);
        method(0x1D78, 0);
        method_float(0x0394, 0.0f);
        method_float(0x0398, 16777215.0f);
        method(0x0290, 0);                       /* others in the same buffer */
        diffuse(green);
        quad(6, 0, 7, 8, 4000.0f, 1, 1);
        quad(7, 0, 8, 8, 5500.0f, 1, 1);
        quad(12, 4, 13, 8, 0.0f, 1, 1);
        method(0x030C, 0);
        flip();
        CHECK(pixel(1, 1) == green && pixel(3, 1) == blue && pixel(5, 1) == red);
        CHECK(pixel(9, 1) == blue && pixel(11, 1) == blue && pixel(13, 1) == green);
        CHECK(pixel(15, 1) == red && pixel(17, 1) == back);
        CHECK(pixel(22, 1) == back && pixel(26, 1) == red && pixel(30, 1) == red
              && pixel(34, 1) == back && pixel(38, 1) == red);
        CHECK(pixel(6, 1) == green && pixel(7, 1) == red && pixel(12, 6) == green);

        /* What is there, as colours and compared. */
        clear(back);
        method(0x1D8C, 0x12345678u);
        method(0x1D94, 0x03);
        method(0x0290, 0x10000);
        method(0x030C, 1);
        method(0x0354, 0x207);
        w_quad(0, 4, 1000000.0f, red);
        w_quad(4, 8, 5000.0f, red);
        sloped(8, 16, 8, 1000.0f, 4000.0f);
        method(0x0290, 0);
        method(0x030C, 0);
        texels(ZETA_AT, 0x12, W, H, W * 4);
        CHECK((pixel(1, 1) & 0xFFFFFF00u) == 0x0F424000u);
        CHECK((pixel(5, 1) & 0xFFFFFF00u) == 0x00138800u);
        CHECK(pixel(1, 12) == 0x12345678u);
        {                                        /* halfway in 1 / w: 1600 */
            uint32_t a = pixel(11, 1) >> 8, b = pixel(12, 1) >> 8;

            CHECK(nv2a_vk_scale_is() > 1         /* the bytes averaged */
                  || (a > 1400 && a < 1600 && b > 1600 && b < 1800));
        }
        bind_linear(ZETA_AT, 0x2E, W, H, W * 4);
        method(0x1E70, 2);
        method(0x1E6C, 1);
        pass(8);
        compared(5010.0f, 1, 16, 0, 0);
        CHECK(pixel(1, 1) == 0 && pixel(5, 1) == 0xFFFFFFFFu && pixel(1, 12) == 0);
        compared(4990.0f, 1, 16, 0, 0);
        CHECK(pixel(5, 1) == 0);
        compared(1193100.0f, 1, 16, 0, 0);
        CHECK(pixel(1, 1) == 0xFFFFFFFFu && pixel(1, 12) == 0xFFFFFFFFu);
        method(0x1E6C, 0);
        method(0x1E70, 0);
        pass(4);

        clear(back);                             /* depths as before */
        method(0x030C, 1);
        method(0x0354, 0x201);
        diffuse(red);
        quad(0, 0, 8, 8, 4000.0f, 1, 1);
        diffuse(green);
        quad(0, 0, 4, 8, 4100.0f, 1, 1);
        quad(4, 0, 8, 8, 3900.0f, 1, 1);
        method(0x030C, 0);
        flip();
        CHECK(pixel(1, 1) == red && pixel(5, 1) == green);
    }
    /* Where other depths are: those are lost, what is drawn is there. */
    method(0x030C, 1);
    method(0x0290, 0x10000);
    w_quad(0, 8, 9000.0f, blue);
    method(0x0290, 0);
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
    flip();
    CHECK(pixel(1, 1) == blue && pixel(5, 1) == blue);
}

static void test_drawn(void)
{
    /* The read-back buffer grows to its size, which takes a flush of its own. */
    paint(A_AT, 64, 128, 256, 0x0128, 0);
    rect(0, 0, 64, 128, 0xFFFFFFFFu);
    main_surface();
    flip();

    test_drawn_formats();
    test_drawn_channels();
    test_drawn_precision();
    test_drawn_rectangle();
    test_drawn_parts();
    test_drawn_layouts();
    test_drawn_tiles();
    test_drawn_chain();
    test_drawn_newer_stays();
    test_drawn_sibling();
    test_drawn_signed();
    test_drawn_offset();
    test_drawn_fallback();
    test_drawn_kept();
    test_drawn_growing();
    test_drawn_random();
    main_surface();
    method(0x1E70, 0);
    pass(4);
}

/* ---- flips that do not wait (RECOMP_NV2A_VK_COPYBACK=never) ------------- */

/* Everything drawn into guest memory, whatever the mode. */
static void all_back(void)
{
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    flip();
    nv2a_vk_copyback(NV2A_VK_COPYBACK_NEVER);
}

/* The picture does not go to guest memory, nor the window there for it. */
static void test_late_picture(void)
{
    unsigned i, windowed;

    clear(0xFF101010u);
    flip();
    nv2a_vk_copyback(NV2A_VK_COPYBACK_NEVER);
    nv2a_vk_wait();
    mark();
    windowed = s_windowed;              /* none: the window is ours from the start */
    for (i = 1; i <= 20; i++) {
        rect(0, 0, 8, 8, 0xFF000000u | i);
        flip();
    }
    CHECK(waited_for(0) && s_windowed == windowed);
    nv2a_vk_wait();
    CHECK(pixel(3, 3) == 0xFF101010u);           /* not copied back */

    /* The next frame goes on from it. */
    rect(10, 0, 18, 8, 0xFF00FF00u);
    flip();
    all_back();
    CHECK(pixel(3, 3) == 0xFF000014u && pixel(12, 3) == 0xFF00FF00u);
    CHECK(pixel(20, 3) == 0xFF101010u);
    rect(20, 0, 24, 8, 0xFF0000FFu);             /* and without a flip */
    nv2a_vk_store();
    CHECK(pixel(21, 3) == 0xFF0000FFu);
}

/* The title's CPU draws: some of the picture, then all of it. */
static void test_late_cpu(void)
{
    uint32_t v = 0xFF777777u, x, y;

    clear(0xFF000000u);
    rect(0, 0, 8, 8, 0xFFFF0000u);
    flip();
    memcpy(s_mem + COLOR_AT + 4 * 5, &v, 4);     /* over what was drawn */
    flip();
    all_back();
    CHECK(pixel(5, 0) == v && pixel(4, 0) == 0xFFFF0000u && pixel(20, 0) == 0xFF000000u);

    /* A film's frame, black in places as guest memory already is. */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint32_t c = x < 4 ? 0xFF000000u : 0xFF000000u | x << 8 | y;
            memcpy(s_mem + COLOR_AT + 4 * (y * W + x), &c, 4);
        }
    flip();
    nv2a_vk_wait();
    CHECK(pixel(2, 2) == 0xFF000000u && pixel(6, 2) == 0xFF000602u);
    rect(0, 0, 2, 2, 0xFF00FF00u);               /* and drawn over */
    flip();
    all_back();
    CHECK(pixel(1, 1) == 0xFF00FF00u && pixel(2, 2) == 0xFF000000u
          && pixel(6, 2) == 0xFF000602u);
}

/* Drawn in one frame, sampled in the next, with no wait between. */
static void test_late_feedback(void)
{
    unsigned i;

    paint(A_AT, 16, 16, 64, 0x0128, 0xFF000000u);
    rect(0, 0, 8, 16, 0xFF010203u);
    main_surface();
    flip();
    mark();
    for (i = 0; i < 6; i++) {                    /* A into B into A ... */
        uint32_t from = i & 1 ? B_AT : A_AT, to = i & 1 ? A_AT : B_AT;

        surface(to, 16, 16, 64, 0x0128);
        pass(8);
        bind_linear(from, 0x12, 16, 16, 64);
        quad(0, 0, 16, 16, 0, 16, 16);
        flip();
    }
    show();
    quad(0, 0, 16, 16, 0, 16, 16);               /* from A, the last target */
    flip();
    CHECK(waited_for(0));
    all_back();
    CHECK(pixel(3, 3) == 0xFF010203u && pixel(12, 3) == 0xFF000000u);
    method(0x1E70, 0);
    pass(4);
}

/* A texture loaded where a picture was: guest memory's bytes, all of them,
 * although some are what stale memory held already. */
static void test_late_reuse(void)
{
    uint32_t i;
    uint16_t v = 0x001F;                         /* R6G5B5: blue */

    memset(s_mem + C_AT, 0, 16 * 16 * 2);
    paint(C_AT, 16, 16, 32, 0x0123, 0xFF000000u);
    rect(0, 0, 16, 16, 0xFFFFFFFFu);
    main_surface();
    flip();
    for (i = 0; i < 128; i++)                    /* half of it, the rest black */
        memcpy(s_mem + C_AT + 2 * i, &v, 2);
    clear(0xFF00FF00u);
    show();
    bind_linear(C_AT, 0x37, 16, 16, 32);
    quad(0, 0, 16, 16, 0, 16, 16);
    flip();
    all_back();
    CHECK(pixel(3, 3) == 0xFF0000FFu && pixel(3, 12) == 0xFF000000u);

    /* Freed, and something else is there: nothing is stored over it. */
    paint(B_AT, 16, 16, 64, 0x0128, 0xFF000000u);
    rect(0, 0, 16, 16, 0xFFFFFFFFu);
    main_surface();
    flip();
    nv2a_pb_exec_memory_freed(GUEST(B_AT), 16 * 16 * 4);
    memset(s_mem + B_AT, 0x3C, 16 * 16 * 4);
    s_mem[B_AT] = 0;
    all_back();
    CHECK(s_mem[B_AT] == 0 && s_mem[B_AT + 1] == 0x3C && s_mem[B_AT + 1023] == 0x3C);
    method(0x1E70, 0);
    pass(4);
}

/* Vertices the GPU drew: the title's CPU never touched them. */
static void test_late_vertices(void)
{
    uint32_t i;

    /* Four positions as the pixels of a surface of floats' bytes. */
    static const float p[16] = { 4, 4, 0, 1,  12, 4, 0, 1,  12, 12, 0, 1,  4, 12, 0, 1 };

    memset(s_mem + A_AT, 0, 64 * 4);
    paint(A_AT, 16, 16, 64, 0x0128, 0x00000000u);
    for (i = 0; i < 16; i++) {
        uint32_t v;
        memcpy(&v, &p[i], 4);
        rect((float)i, 0, (float)i + 1, 1, v);
    }
    main_surface();
    clear(0xFF000000u);
    flip();
    CHECK(word(A_AT + 4) == 0);                  /* still on the card */
    diffuse(0xFFABCDEFu);
    method(0x1720, A_AT);
    method(0x17FC, 8);
    method(0x1810, 3u << 24);
    method(0x17FC, 0);
    method(0x1720, POS_AT);
    flip();
    all_back();
    CHECK(pixel(8, 8) == 0xFFABCDEFu && pixel(2, 2) == 0xFF000000u);
}

/* What the title would read of the random frames' memory now (nv2a_vk_peek). */
static uint64_t peeked(void)
{
    static uint8_t buf[0x10000];
    uint64_t sum = 1469598103934665603ull;
    unsigned i;

    nv2a_vk_peek(0x80000000u | A_AT, sizeof buf, buf);
    for (i = 0; i < sizeof buf; i++)
        sum = (sum ^ buf[i]) * 1099511628211ull;
    return sum;
}

#define BLOCK_OPS 100u

/* The random frames again: the same memory in the end, without a wait; and the
 * same to read after each operation, into `seen`. */
static uint64_t random_blocks(Nv2aVkCopyback mode, uint64_t *seen)
{
    uint64_t sum = 1469598103934665603ull;
    unsigned block, op, i;

    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    flip();
    memset(s_mem + A_AT, 0xA5, 0x10000);
    for (block = 0; block < 12; block++) {
        nv2a_vk_copyback(mode);
        for (op = 0; op < BLOCK_OPS; op++) {
            random_operation(0);
            seen[block * BLOCK_OPS + op] = peeked();
        }
        nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
        main_surface();
        flip();
        for (i = 0; i < 0x10000; i++)
            sum = (sum ^ s_mem[A_AT + i]) * 1099511628211ull;
    }
    return sum;
}

static void test_late(void)
{
    static uint64_t seen[2][12 * BLOCK_OPS];
    unsigned round;

    setup();
    test_late_picture();
    test_late_cpu();
    test_late_feedback();
    test_late_reuse();
    test_late_vertices();
    for (round = 101; round <= 102; round++) {
        uint64_t always, never;

        s_seed = round;
        always = random_blocks(NV2A_VK_COPYBACK_ALWAYS, seen[0]);
        s_seed = round;
        never = random_blocks(NV2A_VK_COPYBACK_NEVER, seen[1]);
        CHECK(always == never && memcmp(seen[0], seen[1], sizeof seen[0]) == 0);
    }
    method(0x1D98, (W - 1u) << 16);
    method(0x1D9C, (H - 1u) << 16);
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    method(0x1E70, 0);
    pass(4);
}

/* ---- the title's CPU looks (RECOMP_NV2A_VK_COPYBACK=touch) --------------- */

#if defined(_WIN32)
static unsigned touches(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    return st.touches - s_mark.touches;
}

static unsigned readbacks(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    return st.readbacks - s_mark.readbacks;
}

/* Through either view, once; nobody looks, nobody waits. */
static void test_touch_views(void)
{
    unsigned i;
    uint32_t v = 0xFF777777u;

    clear(0xFF101010u);
    flip();
    mark();
    for (i = 1; i <= 20; i++) {
        rect(0, 0, 8, 8, 0xFF000000u | i);
        flip();
    }
    nv2a_vk_wait();
    CHECK(touches() == 0 && readbacks() == 0);

    CHECK(pixel(3, 3) == 0xFF000014u && pixel(20, 3) == 0xFF101010u);
    CHECK(touches() == 1 && readbacks() == 1);
    CHECK(word(0x70000000u + COLOR_AT) == 0xFF000014u && touches() == 1);

    rect(0, 0, 8, 8, 0xFF112233u);               /* in a frame, not flipped */
    memcpy(&i, s_mem + 0x70000000u + COLOR_AT + 4, 4);
    CHECK(i == 0xFF112233u && touches() == 2 && readbacks() == 2);

    memcpy(s_mem + COLOR_AT + 4 * 20, &v, 4);    /* read only since: one trap */
    memcpy(s_mem + COLOR_AT + 4 * 21, &v, 4);
    CHECK(touches() == 3 && readbacks() == 2);
    rect(0, 0, 2, 2, 0xFF445566u);               /* goes on with what it wrote */
    memcpy(s_mem + 0x70000000u + COLOR_AT + 4 * 22, &v, 4);     /* and over it */
    CHECK(touches() == 4 && readbacks() == 3);
    rect(0, 2, 2, 4, 0xFF556677u);
    flip();
    nv2a_vk_wait();
    CHECK(pixel(20, 0) == v && pixel(21, 0) == v && pixel(22, 0) == v
          && pixel(1, 1) == 0xFF445566u && pixel(4, 4) == 0xFF112233u
          && pixel(1, 3) == 0xFF556677u && pixel(30, 8) == 0xFF101010u);
}

/* Bytes written that memory held before are the title's all the same. */
static void test_touch_same_bytes(void)
{
    uint32_t zero = 0, x;

    clear(0);
    CHECK(pixel(5, 0) == 0);
    rect(0, 0, 16, 8, 0xFFFFFFFFu);
    flip();
    for (x = 4; x < 8; x++)
        memcpy(s_mem + COLOR_AT + 4 * x, &zero, 4);
    flip();
    nv2a_vk_wait();
    CHECK(pixel(3, 0) == 0xFFFFFFFFu && pixel(5, 0) == 0 && pixel(5, 1) == 0xFFFFFFFFu);

    /* A texture loaded over a picture, partly. */
    paint(C_AT, 16, 16, 64, 0x0128, 0);
    rect(0, 0, 16, 16, 0xFFFFFFFFu);
    main_surface();
    flip();
    memset(s_mem + C_AT, 0, 16 * 4 * 8);
    clear(0xFF00FF00u);
    show();
    bind_linear(C_AT, 0x12, 16, 16, 64);
    quad(0, 0, 16, 16, 0, 16, 16);
    flip();
    CHECK(pixel(3, 3) == 0 && pixel(3, 12) == 0xFFFFFFFFu);
    method(0x1E70, 0);
    pass(4);
}

/* Written to between draws, and drawn over; and sampled before and after. */
static void test_touch_order(void)
{
    uint32_t v = 0xFF777777u, i;

    clear(0xFF000000u);
    rect(0, 0, 8, 8, 0xFF0000FFu);
    memcpy(s_mem + COLOR_AT + 4 * 1, &v, 4);
    memcpy(s_mem + COLOR_AT + 4 * 5, &v, 4);
    rect(0, 0, 3, 3, 0xFF00FF00u);               /* the target has not changed */
    CHECK(pixel(1, 0) == 0xFF00FF00u && pixel(5, 0) == v && pixel(4, 4) == 0xFF0000FFu);

    paint(C_AT, 16, 16, 64, 0x0128, 0xFF0000FFu);
    show();
    clear(0xFF000000u);
    bind_linear(C_AT, 0x12, 16, 16, 64);
    quad(0, 0, 16, 16, 0, 16, 16);
    for (i = 0; i < 16; i++)
        memcpy(s_mem + C_AT + 4 * i, &v, 4);
    quad(20, 0, 36, 16, 0, 16, 16);              /* in the same frame */
    flip();
    CHECK(pixel(3, 0) == 0xFF0000FFu && pixel(23, 0) == v && pixel(23, 3) == 0xFF0000FFu);
    method(0x1E70, 0);
    pass(4);
}

/* Three surfaces and something else on one page. */
#define D_AT 0xE0000u
static void test_touch_neighbours(void)
{
    memset(s_mem + D_AT, 0x11, 0x3000);
    paint(D_AT, 16, 16, 64, 0x0128, 0xFF0000AAu);            /* 0x400 bytes */
    paint(D_AT + 0x400, 16, 16, 64, 0x0128, 0xFF0000BBu);
    paint(D_AT + 0xC00, 16, 16, 64, 0x0128, 0xFF0000CCu);
    paint(D_AT + 0x1000, 16, 16, 64, 0x0128, 0xFF0000DDu);
    main_surface();
    flip();
    mark();
    CHECK(word(D_AT + 0x900) == 0x11111111u && touches() == 1 && readbacks() == 3);
    CHECK(word(D_AT + 4) == 0xFF0000AAu && word(D_AT + 0x404) == 0xFF0000BBu
          && word(D_AT + 0xC04) == 0xFF0000CCu && touches() == 1);
    s_mem[D_AT + 0x900] = 5;                     /* beside them: compared, kept */
    s_mem[D_AT + 0x901] = 6;
    CHECK(touches() == 2);
    paint(D_AT, 16, 16, 64, 0x0128, 0xFF0000EEu);
    main_surface();
    flip();
    CHECK(word(D_AT) == 0xFF0000EEu && word(D_AT + 0x400) == 0xFF0000BBu
          && s_mem[D_AT + 0x900] == 5 && word(D_AT + 0x1000) == 0xFF0000DDu);
}

/* Freed, and something else is there: nothing is stored over it, and nobody
 * waits for it. */
static void test_touch_freed(void)
{
    paint(B_AT, 16, 16, 64, 0x0128, 0xFF000000u);
    rect(0, 0, 16, 16, 0xFFFFFFFFu);
    main_surface();
    flip();
    mark();
    nv2a_pb_exec_memory_freed(GUEST(B_AT), 16 * 16 * 4);
    memset(s_mem + B_AT, 0x3C, 16 * 16 * 4);
    CHECK(readbacks() == 0);
    flip();
    all_back();
    nv2a_vk_copyback(NV2A_VK_COPYBACK_TOUCH);
    CHECK(s_mem[B_AT] == 0x3C && s_mem[B_AT + 1023] == 0x3C);
}

/* Outside the window no page is guarded: copied back at each flip. */
static void test_touch_outside(void)
{
    uint32_t v;

    paint(LOW_AT, 16, 16, 64, 0x0128, 0xFF123456u);
    rect(0, 0, 4, 4, 0xFF654321u);
    main_surface();
    flip();
    memcpy(&v, s_base + LOW_AT, 4);
    CHECK(v == 0xFF654321u);
    memcpy(&v, s_base + LOW_AT + 64 * 8, 4);
    CHECK(v == 0xFF123456u);
}

/* Vertices the GPU drew, read by the GPU's transform. */
static void test_touch_vertices(void)
{
    static const float p[16] = { 4, 4, 0, 1,  12, 4, 0, 1,  12, 12, 0, 1,  4, 12, 0, 1 };
    uint32_t i, k = 0xFF00FF00u;

    memset(s_mem + A_AT, 0, 64);
    paint(A_AT, 16, 16, 64, 0x0128, 0x00000000u);
    for (i = 0; i < 16; i++) {
        uint32_t v;
        memcpy(&v, &p[i], 4);
        rect((float)i, 0, (float)i + 1, 1, v);
    }
    main_surface();
    clear(0xFF000000u);
    flip();
    diffuse(0xFFABCDEFu);
    method(0x1720, A_AT);
    method(0x17FC, 8);
    method(0x1810, 3u << 24);
    method(0x17FC, 0);
    method(0x1720, POS_AT);
    flip();
    CHECK(pixel(8, 8) == 0xFFABCDEFu && pixel(2, 2) == 0xFF000000u);

    /* Colours the GPU drew, positions in low memory: both by one pointer. */
    memcpy(s_base + LOW_AT + 0x8000, p, sizeof p);
    memset(s_mem + A_AT, 0, 64);
    paint(A_AT, 16, 16, 64, 0x0128, k);
    main_surface();
    clear(0xFF000000u);
    flip();
    method(0x1720, LOW_AT + 0x8000);
    method(0x1720 + 4 * 3, A_AT);
    method(0x1760 + 4 * 3, 0x40u | 4u << 8);
    method(0x17FC, 8);
    method(0x1810, 3u << 24);
    method(0x17FC, 0);
    method(0x1720, POS_AT);
    method(0x1760 + 4 * 3, 0);
    flip();
    CHECK(pixel(8, 8) == k && pixel(2, 2) == 0xFF000000u);
}

/* ---- by another thread */

static volatile LONG s_go, s_stop;
static volatile uint32_t s_saw, s_saw_high;

static DWORD WINAPI title_thread(LPVOID what)
{
    HANDLE f;
    DWORD n = 0;
    char path[MAX_PATH], dir[MAX_PATH];
    uint32_t last = 0, v;

    switch ((int)(intptr_t)what) {
    case 0:                                      /* reads all the time */
        while (!s_stop) {
            v = pixel(3, 3) & 0xFFFFFFu;
            if (v < last)
                s_saw_high++;                    /* never an older picture */
            last = v;
            s_saw = v;
        }
        break;
    case 1:                                      /* writes all the time */
        for (v = 1; !s_stop; v++) {
            uint32_t c = 0xFF000000u | v;
            memcpy(s_mem + COLOR_AT + 4 * 40, &c, 4);
            s_saw = c;
        }
        break;
    case 2:                                      /* a file, out and in */
        GetTempPathA(sizeof dir, dir);
        GetTempFileNameA(dir, "nvk", 0, path);
        f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_FLAG_DELETE_ON_CLOSE, NULL);
        s_saw = !WriteFile(f, s_mem + COLOR_AT, 4096, &n, NULL);        /* refused */
        guest_guard_access(s_mem + COLOR_AT, 4096, 0);
        s_saw += WriteFile(f, s_mem + COLOR_AT, 4096, &n, NULL) && n == 4096;
        SetFilePointer(f, 0, NULL, FILE_BEGIN);
        s_saw += !ReadFile(f, s_mem + C_AT, 4096, &n, NULL);            /* refused */
        guest_guard_access(s_mem + 0x70000000u + C_AT, 4096, 1);
        s_saw += ReadFile(f, s_mem + C_AT, 4096, &n, NULL) && n == 4096;
        CloseHandle(f);
        break;
    case 3:                                      /* and nobody answers */
        s_saw = pixel(3, 3);
        break;
    }
    InterlockedExchange(&s_go, 0);
    return 0;
}

static HANDLE title(int what)
{
    s_stop = 0;
    s_go = 1;
    return CreateThread(NULL, 0, title_thread, (LPVOID)(intptr_t)what, 0, NULL);
}

static void joined(HANDLE th)
{
    s_stop = 1;
    while (WaitForSingleObject(th, 0) != WAIT_OBJECT_0)
        guest_guard_poll();
    CloseHandle(th);
}

static void test_touch_threads(void)
{
    uint32_t i;
    HANDLE th;

    clear(0xFF000000u);
    flip();
    s_saw = s_saw_high = 0;
    th = title(0);
    for (i = 1; i <= 2000; i++) {                /* in the middle of frames */
        rect(0, 0, 8, 8, 0xFF000000u | i);
        guest_guard_poll();
        if (i % 7 == 0)
            flip();
        if (i % 50 == 0)                         /* let it look */
            Sleep(0);
    }
    joined(th);
    CHECK(s_saw_high == 0);
    CHECK(pixel(3, 3) == (0xFF000000u | 2000));

    clear(0xFF000000u);
    flip();
    th = title(1);
    for (i = 1; i <= 2000; i++) {
        rect(0, 0, 8, 8, 0xFF000000u | i);
        guest_guard_poll();
        if (i % 7 == 0)
            flip();
        if (i % 50 == 0)
            Sleep(0);
    }
    joined(th);
    flip();
    CHECK(pixel(3, 3) == (0xFF000000u | 2000) && pixel(40, 0) == s_saw);

    paint(C_AT, 64, 16, 256, 0x0128, 0xFF000000u);
    main_surface();
    rect(0, 0, 8, 8, 0xFF332211u);
    flip();
    s_saw = 9;
    th = title(2);
    joined(th);
    CHECK(s_saw == 4);
    CHECK(word(C_AT) == 0xFF332211u && word(C_AT + 4 * 12) == (0xFF000000u | 0));
    clear(0xFF00FF00u);                          /* and the card has it too */
    show();
    bind_linear(C_AT, 0x12, 64, 16, 256);
    quad(0, 0, 64, 16, 0, 64, 16);
    flip();
    CHECK(pixel(3, 3) == 0xFF332211u && pixel(12, 3) == 0xFF000000u);
    method(0x1E70, 0);
    pass(4);

    /* The owner is away: after a while the title goes on with old pixels, and
     * nothing is lost. */
    clear(0xFF000000u);
    CHECK(pixel(3, 3) == 0xFF000000u);
    rect(0, 0, 8, 8, 0xFF0000FFu);
    flip();
    s_saw = 9;
    th = title(3);
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    CHECK(s_saw == 0xFF000000u);
    memcpy(s_mem + COLOR_AT + 4 * 30, &i, 4);
    guest_guard_poll();
    CHECK(pixel(3, 3) == 0xFF0000FFu && word(COLOR_AT + 4 * 30) == i);
    rect(0, 0, 4, 4, 0xFF00FF00u);
    flip();
    CHECK(pixel(3, 3) == 0xFF00FF00u && pixel(6, 3) == 0xFF0000FFu);
}

/* Anything drawn, and anything read and written by the CPU at any time: the
 * same as with a flip after each operation and everything copied back. */
static uint64_t random_looks(int touch)
{
    uint64_t sum = 1469598103934665603ull;
    unsigned op, i, n;

    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    flip();
    memset(s_mem + A_AT, 0x5A, 0x10000);
    if (touch)
        nv2a_vk_copyback(NV2A_VK_COPYBACK_TOUCH);
    for (op = 0; op < 1500; op++) {
        uint32_t what, at;
        const uint8_t *view;

        random_operation(0);
        if (!touch) {
            main_surface();
            flip();
        }
        what = rnd() % 8;
        at = rnd() % 0x8000;
        view = s_mem + A_AT + (rnd() & 1 ? 0x70000000u : 0);
        if (!touch)
            view = s_mem + A_AT;
        if (what == 0)
            for (i = 0; i < 200; i++)
                sum = (sum ^ view[at + i]) * 1099511628211ull;
        if (what == 1)
            for (i = 0, n = rnd() % 40; i < n; i++)
                ((uint8_t *)view)[at + i] = (uint8_t)rnd();
    }
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    flip();
    for (i = 0; i < 0x10000; i++)
        sum = (sum ^ s_mem[A_AT + i]) * 1099511628211ull;
    return sum;
}

static void test_touch(void)
{
    unsigned round;

    setup();
    nv2a_vk_copyback(NV2A_VK_COPYBACK_TOUCH);
    test_touch_views();
    test_touch_same_bytes();
    test_touch_order();
    test_touch_neighbours();
    test_touch_freed();
    test_touch_outside();
    test_touch_vertices();
    test_touch_threads();
    for (round = 201; round <= 202; round++) {
        uint64_t always, looked;

        s_seed = round;
        always = random_looks(0);
        s_seed = round;
        looked = random_looks(1);
        CHECK(always == looked);
    }
    method(0x1D98, (W - 1u) << 16);
    method(0x1D9C, (H - 1u) << 16);
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    main_surface();
    method(0x1E70, 0);
    pass(4);
    flip();
    nv2a_pb_exec_memory_freed(GUEST(0), MEM_BYTES);      /* start over */
}
#else
static void test_touch(void) {}
#endif

/* Guest memory as the console has it: the window at 0x80000000 and again at
 * 0xF0000000, and some low memory. */
static int memory_init(void)
{
#if defined(_WIN32)
    HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, WINDOW_BYTES,
                                  NULL);
    unsigned tries;
    void *low;

    for (tries = 0; m && tries < 10; tries++) {
        s_base = (uint8_t *)VirtualAlloc(NULL, 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
        if (!s_base)
            return 0;
        VirtualFree(s_base, 0, MEM_RELEASE);
        /* All of the low 64 MB, which the renderer takes as there (guest_span_ok):
         * a depth buffer at a low address is hashed whole. Less, and a read past
         * it faults or reads whatever the system put there, by chance. */
        low = VirtualAlloc(s_base, WINDOW_BYTES, MEM_RESERVE | MEM_COMMIT,
                           PAGE_READWRITE);
        s_mem = (uint8_t *)MapViewOfFileEx(m, FILE_MAP_ALL_ACCESS, 0, 0, 0,
                                           s_base + 0x80000000u);
        s_tiled = MapViewOfFileEx(m, FILE_MAP_ALL_ACCESS, 0, 0, 0, s_base + 0xF0000000u);
        s_spare = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0);   /* anywhere else */
        if (low && s_mem && s_tiled && s_spare)
            return 1;
        if (low)
            VirtualFree(low, 0, MEM_RELEASE);
        if (s_mem)
            UnmapViewOfFile(s_mem);
        if (s_tiled)
            UnmapViewOfFile(s_tiled);
        if (s_spare)
            UnmapViewOfFile(s_spare);
    }
    return 0;
#else
    s_base = (uint8_t *)mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    s_mem = s_base + 0x80000000u;
#if defined(__linux__)                          /* Android too: the window's other addresses */
    {
        int fd = memfd_create("window", 0), both = PROT_READ | PROT_WRITE;

        if (s_base == (uint8_t *)MAP_FAILED || fd < 0 || ftruncate(fd, WINDOW_BYTES) != 0
            || mmap(s_mem, WINDOW_BYTES, both, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
            return 0;
        s_tiled = mmap(s_base + 0xF0000000u, WINDOW_BYTES, both, MAP_SHARED | MAP_FIXED, fd, 0);
        s_spare = mmap(NULL, WINDOW_BYTES, both, MAP_SHARED, fd, 0);
        close(fd);
        return s_tiled != MAP_FAILED && s_spare != MAP_FAILED;
    }
#endif
    return s_base != (uint8_t *)MAP_FAILED;
#endif
}

/* Two to five pixels drawn for one of the title's (test_all at a scale says
 * the rest, less what is a pixel's own: lines, points, halves of one). */
static void test_scale(void)
{
    uint32_t n, x, wrong, white = 0xFFFFFFFFu;

    setup();
    for (n = 2; n <= NV2A_VK_SCALES; n++) {
        clear(0xFF000000u);
        rect(50, 20, 58, 28, 0xFF8040C0u);           /* what is there stays */
        nv2a_vk_scale((int)n);
        flip();
        CHECK(nv2a_vk_scale_is() == (int)n && pixel(50, 20) == 0xFF8040C0u);
        count_on();
        rect(0, 0, 8, 8, white);                     /* whole pixels */
        ask(0);
        CHECK(answer(0) == 64);
        rect(10.5f, 0.5f, 18.5f, 8.5f, white);       /* and as Direct3D has them */
        count_on();
        rect(20, 0, 20.5f, 8, white);                /* half, of which edges go */
        ask(1);                                      /* to the pixel after */
        rect(30.25f, 0, 38, 8, white);
        s_mem[COLOR_AT + 4 * (W * 30 + 60)] = 0x77;  /* the title's own */
        flip();
        for (wrong = x = 0; x < 18; x++)
            wrong += pixel(x, 3) != (x < 8 || x >= 10 ? white : 0xFF000000u)
                  || pixel(x, 7) != pixel(x, 3) || pixel(x, 0) != pixel(x, 3)
                  || pixel(x, 8) != 0xFF000000u;
        CHECK(wrong == 0 && pixel(18, 3) == 0xFF000000u);
        method(0x0200, 8u << 16 | 40u);              /* a clip that begins at 40 */
        rect(30, 24, 64, 26, 0xFF223344u);
        main_surface();
        flip();
        CHECK(pixel(39, 25) == 0xFF000000u && pixel(40, 25) == 0xFF223344u
              && pixel(47, 25) == 0xFF223344u && pixel(48, 25) == 0xFF000000u);
        CHECK(pixel(50, 20) == 0xFF8040C0u && pixel(57, 27) == 0xFF8040C0u
              && pixel(58, 28) == 0xFF000000u);
        CHECK(pixel(31, 3) == white && (n != 2 || pixel(30, 3) != 0xFF000000u));
        CHECK(n != 4 || answer(1) <= 32);
        CHECK(s_mem[COLOR_AT + 4 * (W * 30 + 60)] == 0x77);
        rect(0, 12, 8, 14, white);                   /* on the card, only there */
        flip();
        CHECK(s_mem[COLOR_AT + 4 * (W * 30 + 60)] == 0x77 && pixel(59, 30) == 0xFF000000u
              && pixel(61, 30) == 0xFF000000u && pixel(40, 30) == 0xFF000000u
              && pixel(30, 15) == 0xFF000000u);
        if (n == 4) {                                /* in depth, finer steps too */
            for (x = 0; x < 4; x++) {
                corner(x, x == 1 || x == 2 ? 38.0f : 30.15625f, x >= 2 ? 8.0f : 0.0f);
                put_float(POS_AT + 16 * x + 12, 2.0f);
            }
            count_on();
            drawn_as(8, 4);
            ask(0);
            CHECK(answer(0) == 62);
        }

        /* Laid out anew, with what is between the title's pixels. */
        surface(A_AT, 16, 16, 64, 0x0228u | 4u << 16 | 4u << 24);
        clear(0xFF000000u);
        rect(0, 0, 8.75f, 16, white);
        main_surface();
        pass(8);
        bind_linear(A_AT, 0x12, 16, 16, 64);
        quad(0, 0, 16, 16, 0, 16, 16);
        flip();
        CHECK(n != 2 || close_to(pixel(0, 4), 0xFF808080u, 1));
        CHECK(pixel(0, 0) == white && pixel(1, 4) == 0xFF000000u);
        method(0x1E70, 0);
        pass(4);

        /* More rows: the colours and depths of the others move over. */
        surface(B_AT, 16, 8, 64, 0x0128);
        method(0x0214, 0xE0000u + n * 0x1000);
        clear(0xFF000000u);
        method(0x030C, 1);
        method(0x035C, 1);
        method(0x0354, 0x201);
        diffuse(0xFFFF0000u);
        quad(10, 4, 16, 8, 1000.0f, 1, 1);
        surface(B_AT, 16, 16, 64, 0x0128);
        method(0x0214, 0xE0000u + n * 0x1000);
        diffuse(0xFF0000FFu);
        quad(8, 0, 16, 16, 2000.0f, 1, 1);
        method(0x030C, 0);
        method(0x035C, 0);
        method(0x0354, 0x207);
        flip();
        CHECK(word(B_AT + 64 * 6 + 4 * 14) == 0xFFFF0000u);
        CHECK(word(B_AT + 64 * 6 + 4 * 9) == 0xFF0000FFu && word(B_AT + 64 * 12 + 4 * 9) == 0xFF0000FFu);
        main_surface();

        /* A picture drawn and then sampled: each pixel from its place. */
        surface(SMALL_AT, 16, 16, 64, 0x0128);
        clear(0xFF00FF00u);
        rect(3, 0, 7, 16, 0xFF0000FFu);
        main_surface();
        pass(8);
        bind_texture(SMALL_AT, 0x12, 0, 0);
        method(0x1B10, 64u << 16);
        method(0x1B1C, 16u << 16 | 16u);
        quad(0, 0, 16, 16, 0, 16, 16);
        flip();
        for (wrong = x = 0; x < 16; x++)
            wrong += pixel(x, 5) != (x >= 3 && x < 7 ? 0xFF0000FFu : 0xFF00FF00u);
        CHECK(wrong == 0);
        method(0x1E70, 0);
        pass(4);
        if (n < 4)
            test_drawn();
        test_depth_kinds();
        test_w_buffer();
    }
    clear(0xFF000000u);
    rect(0, 0, 8, 8, 0xFF0000FFu);
    flip();
    nv2a_vk_scale(1);
    nv2a_vk_scale(-1);
    nv2a_vk_scale(NV2A_VK_SCALES + 1);
    flip();
    CHECK(nv2a_vk_scale_is() == 1 && pixel(5, 5) == 0xFF0000FFu);
    nv2a_vk_scale(NV2A_VK_SCALE_FIT);                /* no window: as it is */
    for (n = 0; n < 40; n++)
        flip();
    rect(0, 0, 0.75f, 8, white);
    flip();
    CHECK(nv2a_vk_scale_is() == NV2A_VK_SCALE_FIT && pixel(0, 3) == white);
    nv2a_vk_scale(1);
}

/* Draws and clears a test drops on purpose, which main's count allows. */
static unsigned s_refusals;

/* A card with no room for the picture at the scale asked for: a frame is not
 * drawn, the next at the largest it has room for. The setting stays. */
static void test_scale_most(void)
{
    uint32_t white = 0xFFFFFFFFu;

    setup();
    clear(0xFF000000u);
    nv2a_vk_image_most(4 * W + 1);
    nv2a_vk_scale(NV2A_VK_SCALES);
    flip();
    rect(0, 0, 8, 8, white);
    s_refusals++;
    flip();
    rect(0, 0, 8, 8, white);
    rect(10.5625f, 0, 18, 8, white);             /* half a pixel at 4; at 1, 3 and 5 none */
    flip();
    CHECK(nv2a_vk_scale_is() == NV2A_VK_SCALES && pixel(5, 5) == white);
    CHECK((pixel(10, 5) & 0xFF) > 0x70 && (pixel(10, 5) & 0xFF) < 0x90);
    nv2a_vk_image_most(0);
    nv2a_vk_scale(1);
    flip();
}

/* What `from` has, drawn over all of a picture half or as large, `by` of its texels to the
 * right and down, as a title blurs: the stage is set up three times. Corners `at` a pixel's
 * edge or, as Direct3D's, centre. */
static void blur_pass(uint32_t from, uint32_t color, uint32_t fw, uint32_t fh, uint32_t fpitch,
                      uint32_t w, uint32_t h, float by, float at)
{
    uint32_t i, st;

    for (st = 0; st < 3; st++) {
        method(0x1B00 + 0x40 * st, from);
        method(0x1B04 + 0x40 * st, 0x28u | color << 8 | 1u << 16);
        method(0x1B08 + 0x40 * st, 0x00030303u);
        method(0x1B0C + 0x40 * st, 0x4003FFC0u);
        method(0x1B10 + 0x40 * st, fpitch << 16);
        method(0x1B14 + 0x40 * st, 0x02022000u);
        method(0x1B1C + 0x40 * st, fw << 16 | fh);
    }
    method(0x1E70, 1 | 1 << 5 | 1 << 10);
    pass(8);
    for (i = 0; i < 4; i++) {
        float right = i == 1 || i == 2 ? 1.0f : 0.0f, low = i >= 2 ? 1.0f : 0.0f;

        corner(i, right * (float)w + at, low * (float)h + at);
        put_float(UV_AT + 8 * i, right * (float)fw + by);
        put_float(UV_AT + 8 * i + 4, low * (float)fh + by);
    }
    drawn_as(8, 4);
}

/* A light a pixel wide and one of two, blurred twice, the first time to half the size (and
 * 16 bits, dithered), and the last over the picture: what the two hold, and its pixels. */
static void blurs(uint32_t scale, int samples, int bits16, float at, uint32_t b[128], uint32_t c[128], uint32_t shown[W])
{
    const uint32_t pitch = bits16 ? 32 : 64;
    uint32_t i;

    main_surface();
    nv2a_vk_scale((int)scale);
    nv2a_vk_samples(samples);
    clear(0xFF000000u);
    flip();
    paint(A_AT, 32, 16, 128, 0x0128, 0xFF203040u);
    rect(7, 0, 8, 16, 0xFFFFFFFFu);
    rect(20, 5, 22, 6, 0xFFFFC080u);
    rect(0, 11, 32, 12, 0xFF80FF40u);
    paint(B_AT, 16, 8, pitch, bits16 ? 0x0123 : 0x0128, 0);
    method(0x0310, (uint32_t)bits16);
    blur_pass(A_AT, 0x12, 32, 16, 128, 16, 8, 0.93f, at);
    method(0x0310, 0);
    paint(C_AT, 16, 8, 64, 0x0128, 0xFF000000u);
    blur_pass(B_AT, bits16 ? 0x11 : 0x12, 16, 8, pitch, 16, 8, 1.33f, at);
    main_surface();
    blur_pass(C_AT, 0x12, 16, 8, 64, W, H, 0.0f, 0.0f);
    flip();
    nv2a_vk_store();
    for (i = 0; i < 128; i++) {
        b[i] = bits16 ? *(const uint16_t *)(s_mem + B_AT + 2 * i) : word(B_AT + 4 * i);
        c[i] = word(C_AT + 4 * i);
    }
    for (i = 0; i < W; i++)
        shown[i] = pixel(i, 12);
    method(0x1E70, 0);
    pass(4);
}

/* A title's blur comes out as at its own size, at any scale. */
static void test_title_blur(void)
{
    static uint32_t b[128], c[128], shown[W], b1[128], c1[128], shown1[W];
    uint32_t n, i, kind;

    setup();
    for (kind = 0; kind < (nv2a_vk_samples_can(4) ? 8u : 4u); kind++) {
        const int bits16 = kind & 1;
        const float at = kind & 2 ? 0.5f : 0.0f;

        blurs(1, 1, bits16, at, b1, c1, shown1);
        for (i = 0; i < 16 && b1[i] == b1[0]; i++) { }
        CHECK(i < 16);                              /* there is something there */
        for (n = 2; n <= NV2A_VK_SCALES; n++) {
            uint32_t first = 0, second = 0, over = 0, ties = 0;

            blurs(n, kind & 4 ? 4 : 1, bits16, at, b, c, shown);
            CHECK(nv2a_vk_scale_is() == (int)n);
            for (i = 0; i < 128; i++) {
                if (bits16) {                       /* a step, where a dither's tie fell */
                    first += abs((int)(b[i] >> 11) - (int)(b1[i] >> 11)) > 1
                          || abs((int)(b[i] >> 5 & 63) - (int)(b1[i] >> 5 & 63)) > 1
                          || abs((int)(b[i] & 31) - (int)(b1[i] & 31)) > 1;
                    ties += b[i] != b1[i];
                } else
                    first += !close_to(b[i], b1[i], 1);
                second += !close_to(c[i], c1[i], bits16 ? 9 : 1);
            }
            for (i = 0; i < W; i++)
                over += !close_to(shown[i], shown1[i], 6);  /* bends between the pixels' middles */
            if (first || second || over)
                printf("scale %u, kind %u: %u, %u and %u pixels differ\n", n, kind, first,
                       second, over);
            CHECK(!first && !second && !over && ties < 8);
        }
    }
    nv2a_vk_samples(1);
    nv2a_vk_scale(1);
    main_surface();
    flip();
}

/* Two letters of a font, side by side, one texel to a pixel, `wide` pixels each: a white
 * stroke in column 3 of each, and past the second's column 7 the font's next, all white.
 * What the second's last pixel takes of that, 0 to 255, and the stroke's. */
static void letters(float at, float wide, uint32_t *last, uint32_t *stroke)
{
    float p[8][4], t[8][2];
    uint32_t i, k;

    for (i = 0; i < 8; i++) {
        int right = (i & 3) == 1 || (i & 3) == 2, low = (i & 3) >= 2;

        p[i][0] = at + wide * (float)(i / 4 + right);
        p[i][1] = low ? 8.0f : 0.0f;
        p[i][2] = 0.0f;
        p[i][3] = 1.0f;
        t[i][0] = right ? 8.0f : 0.0f;
        t[i][1] = low ? 8.0f : 0.0f;
    }
    for (i = 0; i < 8; i++) {
        for (k = 0; k < 4; k++)
            put_float(POS_AT + 16 * i + 4 * k, p[i][k]);
        for (k = 0; k < 2; k++)
            put_float(UV_AT + 8 * i + 4 * k, t[i][k]);
    }
    clear(0xFF000000u);
    method(0x17FC, 8);
    method(0x1810, 7u << 24);
    method(0x17FC, 0);
    flip();
    *last = pixel((uint32_t)(at + 2 * wide) - 1, 4) & 0xFF;
    *stroke = pixel((uint32_t)(at + wide) + 3, 4) & 0xFF;
}

static void test_flat_edges(void)
{
    uint32_t x, y, last, stroke, white = 0xFFFFFFFFu, black = 0xFF000000u;

    setup();
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++)
            memcpy(s_mem + A_AT + 4 * (16 * y + x), x == 3 || x > 7 ? &white : &black, 4);
    bind_linear(A_AT, 0x12, 16, 16, 64);
    method(0x1B14, 0x02022000u);                 /* four texels */
    pass(8);
    method(0x1E70, 1);
    nv2a_vk_scale(2);        /* at 3 what is read back is each pixel's middle, the same either way */
    flip();
    nv2a_vk_fix_edge_bleeding(0);
    letters(0, 8, &last, &stroke);
    CHECK(last > 0x10 && stroke < 0xE0);
    nv2a_vk_fix_edge_bleeding(1);
    letters(0, 8, &last, &stroke);
    CHECK(last == 0 && stroke > 0x80 && stroke < 0xE0);     /* still smooth */
    letters(0, 8, &last, &stroke);       /* from what is remembered */
    CHECK(last == 0);
    letters(2, 8, &last, &stroke);       /* the same memory, moved */
    CHECK(last == 0 && stroke > 0x80);
    letters(0, 10, &last, &stroke);      /* stretched: left alone */
    CHECK(last > 0x10);
    method(0x030C, 1);                   /* in the world: left alone */
    method(0x035C, 1);
    letters(0, 8, &last, &stroke);
    CHECK(last > 0x10);
    method(0x030C, 0);
    method(0x035C, 0);
    nv2a_vk_scale(1);
    method(0x1E70, 0);
    flip();
    setup();
}

#define MANY_AT  0x100000u
#define MANY_Z   0x1C0000u
#define MANY_W   320u
#define MANY_H   200u

static void many_surface(void);

#define PLACES 40u

/* A fixed-function pass, then one by a program as D3D ends them (DP4s with the
 * composite matrix, RCC, MAD), drawn where the depths are equal: everywhere. */
static void test_equal_depths(void)
{
    static const float offset[3] = { 0.53125f, 0.53125f, 0.0f };
    uint32_t round, i, j, x, y, left = 0, lit = 0;

    many_surface();
    for (round = 0; round < PLACES; round++) {
        float m[4][4], v[4] = { 0 };
        Ins ins = { 0 };

        /* A view of a floor or a wall, as large as a level: turned about, and
         * scaled to the viewport. */
        {
            float a = small_float(), b = small_float() * 0.4f, d = 400.0f + 100.0f * small_float();
            float r[3][4] = {
                { cosf(a), 0, -sinf(a), 37.3f * small_float() },
                { sinf(a) * sinf(b), cosf(b), cosf(a) * sinf(b), 61.7f * small_float() },
                { sinf(a) * cosf(b), -sinf(b), cosf(a) * cosf(b), d }
            };

            for (j = 0; j < 4; j++) {
                float one = j == 3 ? 1.0f : 0.0f;

                m[3][j] = r[2][j];
                m[0][j] = 160.0f * 1.3f * r[0][j] + 160.0f * r[2][j];
                m[1][j] = -100.0f * 1.7f * r[1][j] + 100.0f * r[2][j];
                m[2][j] = 16777215.0f * (1.0001f * r[2][j] - 4.0f * one);
            }
        }
        for (i = 0; i < 16; i++)
            method_float(0x0680 + 4 * i, m[i / 4][i % 4]);
        for (i = 0; i < 4; i++)
            constant(i, m[i][0], m[i][1], m[i][2], m[i][3]);
        constant(59, offset[0], offset[1], offset[2], 0);
        for (i = 0; i < 4; i++) {
            v[0] = (i == 1 || i == 2 ? 900.0f : -900.0f) + small_float();
            v[1] = round & 1 ? -70.0f + small_float() : (i >= 2 ? -300.0f : 300.0f);
            v[2] = round & 1 ? (i >= 2 ? -900.0f : 900.0f) + small_float() : 10.0f * small_float();
            v[3] = 1.0f;
            for (j = 0; j < 4; j++)
                put_float(POS_AT + 16 * i + 4 * j, v[j]);
        }
        method(0x0290, round & 2 ? 0x10000 : 0);    /* by w, with another limit after */
        method_float(0x0394, round & 2 ? 4.0f : 0.0f);
        method(0x030C, 1);
        method(0x035C, 1);
        method(0x0354, 0x207);
        clear(0xFF000000u);
        diffuse(0xFFFF0000u);
        method(0x1E94, 4);                       /* fixed function */
        method(0x17FC, 8);
        method(0x1810, 3u << 24);
        method(0x17FC, 0);

        program_begin();
        for (i = 0; i < 4; i++) {
            memset(&ins, 0, sizeof ins);
            ins.mac = 7;                         /* DP4 R12.c, v0, c[i] */
            ins.constant = i;
            ins.a.mux = 2;
            ins.b.mux = 3;
            ins.a.swz = ins.b.swz = XYZW;
            ins.omask = 8u >> i;
            put_ins(&ins);
        }
        memset(&ins, 0, sizeof ins);
        ins.ilu = 3;                             /* RCC R1.x, R12.w */
        ins.c.mux = 1;
        ins.c.reg = 12;
        ins.c.swz = 0xFF;
        ins.tdst = 1;
        ins.imask = 8;
        put_ins(&ins);
        memset(&ins, 0, sizeof ins);
        ins.mac = 4;                             /* MAD R12.xyz, R12, R1.x, c59 */
        ins.constant = 59;
        ins.a.mux = ins.b.mux = 1;
        ins.a.reg = 12;
        ins.b.reg = 1;
        ins.c.mux = 3;
        ins.a.swz = ins.c.swz = XYZW;
        ins.b.swz = XXXX;
        ins.omask = 14;
        put_ins(&ins);
        pass_attribute(3, 3, 1);
        method(0x1EA0, 0);
        method(0x1E94, 2);
        method(0x035C, 0);
        method(0x0354, 0x202);
        method_float(0x0394, round & 2 ? 3.99f : 0.0f);
        diffuse(0xFF0000FFu);
        method(0x17FC, 8);
        method(0x1810, 3u << 24);
        method(0x17FC, 0);
        method(0x030C, 0);
        method(0x0354, 0x207);
        flip();
        for (y = 0; y < MANY_H; y++)
            for (x = 0; x < MANY_W; x++) {
                left += (word(MANY_AT + (y * MANY_W + x) * 4) & 0xFF0000u) != 0;
                lit += (word(MANY_AT + (y * MANY_W + x) * 4) & 0xFFu) != 0;
            }
    }
    printf("equal depths: %u lit, %u not\n", lit, left);
    CHECK(left == 0 && lit > PLACES * 3000u);
    method(0x0290, 0);
    setup();
}

/* A wall seen by a camera turned by `turn`, `w` away, as an object of its own: about a
 * place somewhere else in the level, which its matrix brings to the camera. The near plane
 * is at 4, that place up to `away` along each axis. `on_near`: on the near plane instead,
 * straight ahead. */
static void far_wall(double turn, double w, double away, int on_near)
{
    double r[3][4] = { { cos(turn), 0, -sin(turn), 0 }, { 0, 1, 0, 0 }, { sin(turn), 0, cos(turn), 0 } };
    double at[3] = { 0, 0, 0 }, m[4][4];
    int i, j;

    if (on_near) {
        memset(r, 0, sizeof r);
        r[0][0] = r[1][1] = r[2][2] = 1;
        w = 4;
    } else
        for (i = 0; i < 3; i++)
            at[i] = away * small_float();
    for (i = 0; i < 3; i++)
        r[i][3] = r[i][0] * at[0] + r[i][1] * at[1] + r[i][2] * at[2];
    for (j = 0; j < 4; j++) {
        m[0][j] = 200.0 * r[0][j] + 160.0 * r[2][j];
        m[1][j] = 200.0 * r[1][j] + 100.0 * r[2][j];
        m[2][j] = 16777215.0 * (r[2][j] - (j == 3 ? 4.0 : 0.0));
        m[3][j] = r[2][j];
    }
    for (i = 0; i < 16; i++)
        method_float(0x0680 + 4 * i, (float)m[i / 4][i % 4]);
    for (i = 0; i < 4; i++) {
        double half = on_near ? 0.1 * w : w;
        double x = i == 1 || i == 2 ? half : -half, y = i >= 2 ? half : -half;

        for (j = 0; j < 3; j++)
            put_float(POS_AT + 16 * i + 4 * j,
                      (float)(r[0][j] * x + r[1][j] * y + r[2][j] * w - at[j]));
        put_float(POS_AT + 16 * i + 12, 1.0f);
    }
    drawn_as(8, 4);
}

/* Walls two steps of the depth apart, each with a matrix of its own: the nearer one shows,
 * once a frame has told what the projection is (an RTX 3080 with the title's own depths:
 * 124,096 pixels wrong). In every other frame they are nearer the eye and their places much
 * farther: the title's own depths are off by tens of steps there, and the walls 40 apart. And
 * what is on the near plane. */
static void test_near_surfaces(void)
{
    uint32_t round, i, x, y, wrong[2] = { 0, 0 }, on_near = 0;

    many_surface();
    method(0x1E94, 4);
    constant(59, 0.53125f, 0.53125f, 0, 0);
    method(0x030C, 1);
    method(0x035C, 1);
    for (round = 0; round < 20; round++) {
        int nearer = round & 1;
        double turn = small_float(), w = (nearer ? 140 : 800) + (nearer ? 10 : 100) * small_float();
        double away = nearer ? 6000 : 1000, gap = (nearer ? 40 : 2) * w * w / (4 * 16777215.0);

        clear(0xFF000000u);
        method(0x0354, 0x201);                   /* less */
        diffuse(0xFF00FF00u);
        far_wall(turn, w, away, 0);
        diffuse(0xFFFF0000u);
        far_wall(turn, w + gap, away, 0);
        diffuse(0xFF0000FFu);
        far_wall(0, 0, 0, 1);
        for (i = 0; i < 20; i++) {               /* and others, unseen, to learn from */
            method(0x0354, 0x200);
            far_wall(turn, w, away, 0);
        }
        flip();
        for (y = 0; y < MANY_H; y++)
            for (x = 0; x < MANY_W; x++) {
                uint32_t c = word(MANY_AT + (y * MANY_W + x) * 4) & 0xFFFFFFu;

                wrong[round >= 2] += c != 0x00FF00u && c != 0x0000FFu;
                on_near += round >= 2 && c == 0x0000FFu;
            }
    }
    printf("near surfaces: %u wrong in the first two frames, then %u; %u on the near plane\n",
           wrong[0], wrong[1], on_near);
    CHECK(wrong[1] == 0 && on_near >= 18u * 1000u);
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x0354, 0x207);
    method(0x1E94, 2);
    setup();
}

/* ---- the fixed function -------------------------------------------------- */

#define ARRAYS_AT 0x52000u
#define ARRAY_BYTES 0x100u

/* A state, its vertices and what of them is shown: as the title may set them. */
static void random_fixed_state(void)
{
    static const uint32_t shown[] = { 4, 4, 4, 3, 8, 9, 10, 11 };
    static const uint32_t from[] = { 0, 0, 0x2402, 0x8511, 0x8512 };
    static const uint32_t types[] = { 0, 1, 2, 2, 4, 5, 6 };
    static const uint32_t fogs[] = { 0, 1, 2, 3, 6 };
    static const float corner[4][2] = { { 0, 0 }, { 40, 0 }, { 40, 24 }, { 0, 24 } };
    uint32_t a, i, j, skin = rnd() & 1 ? rnd() % 7 : 0;

    for (i = 0; i < 4; i++)                     /* the views, and their inverses */
        for (j = 0; j < 16; j++) {
            method_float(0x0480 + 64 * i + 4 * j, (j % 5 == 0) + small_float() * 0.02f);
            method_float(0x0580 + 64 * i + 4 * j, (j % 5 == 0) + small_float() * 0.2f);
            method_float(0x06C0 + 64 * i + 4 * j, small_float() * 0.4f);
        }
    for (j = 0; j < 16; j++)
        method_float(0x0680 + 4 * j, j % 5 == 0 ? 1.0f : 0.0f);
    constant(56, small_float(), small_float(), small_float(), 1);
    constant(57, small_float() * 0.01f, small_float() * 0.01f, 0.1f, 0.2f);
    constant(59, 0, 0, 0, 0);
    method(0x0328, skin);
    method(0x0314, rnd() % 4 != 0);
    method(0x0298, rnd() & 0xFFFF);
    method(0x03B8, rnd() & 1);                  /* highlights, apart, a local eye */
    method(0x0294, 0x20000u | (rnd() & 0x10001u));
    method_float(0x09E0, -0.2f);
    method_float(0x09E4, -0.5f);
    method_float(0x09E8, 1.3f);
    method(0x03BC, rnd() & rnd() & 0xFFFF);
    method(0x03A4, rnd() & 1);
    method(0x17C4, rnd() & 1);
    method(0x02A4, 1);
    method(0x02A0, fogs[rnd() % 5]);
    for (i = 0; i < 3; i++) {
        method_float(0x0A10 + 4 * i, 0.1f);
        method_float(0x17A0 + 4 * i, 0.2f);
        method_float(0x03A8 + 4 * i, 0.3f);
        method_float(0x17B0 + 4 * i, 0.25f);
    }
    method_float(0x03B4, 0.75f);
    method_float(0x17AC, 0.5f);
    for (i = 0; i < 8; i++) {
        for (j = 0; j < 9; j++) {
            method_float(0x1000 + 0x80 * i + 4 * j, fabsf(small_float()) * 0.3f);
            method_float(0x0C00 + 0x40 * i + 4 * j, fabsf(small_float()) * 0.3f);
        }
        method_float(0x1024 + 0x80 * i, rnd() & 1 ? 25.0f : 1e10f);    /* its range */
        for (j = 0; j < 3; j++) {
            method_float(0x1028 + 0x80 * i + 4 * j, small_float() * 0.5f);
            method_float(0x1034 + 0x80 * i + 4 * j, small_float() * 0.5f);
            method_float(0x105C + 0x80 * i + 4 * j, 20.0f + 10.0f * small_float());
            method_float(0x1068 + 0x80 * i + 4 * j, j ? 0.01f : 0.5f);
        }
    }
    for (i = 0; i < 4; i++) {
        method(0x0420 + 4 * i, rnd() & 1);
        for (j = 0; j < 3; j++)
            method(0x03C0 + 16 * i + 4 * j, from[rnd() % 5]);
    }
    for (a = 0; a < 16; a++) {
        uint32_t at = ARRAYS_AT + ARRAY_BYTES * a, type = types[rnd() % 7], size = 1 + rnd() % 4;

        current(a, small_float(), small_float(), small_float(), small_float());
        if (a == 0) {
            type = 2;
            size = 4;
        } else if (rnd() % 4 == 0) {
            type = size = 0;                    /* no array */
        } else if (type == 0) {
            size = 4;
        } else if (type == 6) {
            size = 1;
        } else if (type != 2) {
            at += rnd() % 4;
        }
        for (i = 0; i < 16; i++)
            if (a == 0)
                put_float(at + 4 * i, i % 4 < 2 ? corner[i / 4][i % 4] : i % 4 == 2 ? 1000.0f : 1.0f);
            else if (type == 2)
                put_float(at + 4 * i, a == 1 ? 0.25f : small_float());
            else
                memcpy(s_mem + at + 4 * i, &(uint32_t){ rnd() }, 4);
        method(0x1720 + 4 * a, at);
        method(0x1760 + 4 * a, type | size << 4 | (size ? 16u << 8 : 0));
    }
    pass(shown[rnd() % 8]);
}

/* Each state is drawn by the shader for any, then by the one made of it. */
static void test_fixed_states(void)
{
    static uint32_t one[W * H];
    uint32_t round, i, bad = 0, drawn = 0;

    method(0x1E70, 4u | 4u << 5 | 4u << 10 | 4u << 15);  /* coordinates as colours */
    method(0x029C, 0x2601);
    method_float(0x09C0, 1.5f);
    method_float(0x09C4, -0.02f);
    method_float(0x09C8, 0);
    method(0x0308, 0);
    method(0x1E94, 4);
    for (round = 0; round < 100; round++) {
        uint32_t pass_, wrong = 0;

        random_fixed_state();
        for (pass_ = 0; pass_ < 2; pass_++) {
            nv2a_vk_shader_compile(pass_ ? NV2A_VK_COMPILE_SYNC : NV2A_VK_COMPILE_OFF);
            clear(0x00112233u);
            method(0x17FC, 8);
            method(0x1810, 3u << 24);
            method(0x17FC, 0);
            flip();
            for (i = 0; i < W * H; i++)
                if (pass_)
                    wrong += !close_to(pixel(i % W, i / W), one[i], 2);
                else
                    drawn += (one[i] = pixel(i % W, i / W)) != 0x00112233u;
        }
        if (wrong > 4 && bad++ < 8)
            fprintf(stderr, "fixed state %u: %u pixels differ\n", round, wrong);
    }
    printf("fixed states: %u differ, %u pixels drawn\n", bad, drawn);
    CHECK(bad == 0 && drawn > 100 * 200);
    nv2a_vk_shader_compile(NV2A_VK_COMPILE_ASYNC);
    for (i = 1; i < 16; i++)
        method(0x1760 + 4 * i, 0);
    method(0x02A4, 0);
    method(0x0314, 0);
    method(0x0328, 0);
    method(0x17C4, 0);
    setup();
}

/* Several samples of a pixel: in a surface with a depth buffer as large as a
 * picture, where depths decide. */
static uint32_t many_pixel(uint32_t x, uint32_t y) { return word(MANY_AT + (y * MANY_W + x) * 4); }

static void many_surface(void)
{
    surface(MANY_AT, MANY_W, MANY_H, MANY_W * 4, 0x0128);
    method(0x0214, MANY_Z);
    method(0x1D98, 1023u << 16);                 /* the clears' rectangle */
    method(0x1D9C, 1023u << 16);
}

static void depths(int on)
{
    method(0x030C, (uint32_t)on);
    method(0x035C, (uint32_t)on);
    method(0x0354, on ? 0x201 : 0x207);
}

static int between(uint32_t p, uint32_t least, uint32_t most)
{
    uint32_t v = p & 0xFF;

    return v >= least && v <= most && ((p >> 8) & 0xFF) == v && ((p >> 16) & 0xFF) == v;
}

static Nv2aVkStats many_since(void)
{
    Nv2aVkStats st;

    nv2a_vk_stats(&st);
    st.resolved -= s_mark.resolved;
    st.spread -= s_mark.spread;
    return st;
}

static void many_at(uint32_t n)
{
    uint32_t x, wrong, white = 0xFFFFFFFFu, cpu = 0xFF112233u, i, v;
    Nv2aVkStats st;

    flip();                                      /* as few as were asked for */
    many_surface();
    depths(1);
    clear(0xFF000000u);
    quad(10, 4, 20.6875f, 12, 8000000.0f, 1, 1);
    diffuse(white);
    quad(10, 4, 20.6875f, 12, 4000000.0f, 1, 1);
    quad(30.5f, 4.5f, 38.5f, 12.5f, 4000000.0f, 1, 1);      /* through the centres */
    diffuse(0xFF0000FFu);
    quad(0, 0, 100, 3, 9000000.0f, 1, 1);
    quad(12, 5, 14, 6, 9000000.0f, 1, 1);        /* behind */
    depths(0);
    flip();
    CHECK(many_pixel(9, 8) == 0xFF000000u && many_pixel(10, 8) == white
          && many_pixel(19, 8) == white && many_pixel(21, 8) == 0xFF000000u);
    CHECK(n == 1 ? many_pixel(20, 8) == white : between(many_pixel(20, 8), 0x60, 0xD0));
    CHECK(many_pixel(12, 5) == white && many_pixel(99, 2) == 0xFF0000FFu);
    for (wrong = 0, x = 28; x < 42; x++)
        wrong += many_pixel(x, 6) != (x >= 30 && x < 38 ? white : 0xFF000000u)
              || many_pixel(x, 4) != many_pixel(x, 6) || many_pixel(x, 12) != 0xFF000000u;
    CHECK(wrong == 0);
    v = many_pixel(20, 8);

    /* A picture over it keeps its pixels, and so does what is there; what the
     * title wrote is in both. */
    many_surface();
    mark();
    rect(50, 4, 60.6875f, 12, white);
    memcpy(s_mem + MANY_AT + (100 * MANY_W + 7) * 4, &cpu, 4);
    flip();
    CHECK(many_pixel(60, 8) == white && many_pixel(20, 8) == v && many_pixel(12, 5) == white);
    many_surface();
    depths(1);
    diffuse(0xFFFF0000u);
    quad(15, 5, 17, 6, 4000000.0f, 1, 1);        /* not in front */
    quad(70, 4, 80, 12, 4000000.0f, 1, 1);
    depths(0);
    flip();
    CHECK(many_pixel(16, 5) == white && many_pixel(75, 8) == 0xFFFF0000u);
    CHECK(many_pixel(20, 8) == v && many_pixel(60, 8) == white
          && many_pixel(7, 100) == 0xFF112233u && many_pixel(8, 100) == 0xFF000000u);

    /* The title's own, while the samples have the newest. */
    memcpy(s_mem + MANY_AT + (8 * MANY_W + 75) * 4, &cpu, 4);
    many_surface();
    depths(1);
    quad(90, 4, 100, 12, 4000000.0f, 1, 1);
    depths(0);
    flip();
    CHECK(many_pixel(75, 8) == cpu && many_pixel(74, 8) == 0xFFFF0000u
          && many_pixel(95, 8) == 0xFFFF0000u);

    /* Written without being looked at. */
    many_surface();
    method(0x030C, 1);
    method(0x035C, 1);
    diffuse(0xFF00FF00u);
    quad(110, 4, 120, 12, 3000000.0f, 1, 1);
    depths(1);
    diffuse(0xFF0000FFu);
    quad(110, 4, 124, 12, 4000000.0f, 1, 1);
    depths(0);
    flip();
    CHECK(many_pixel(115, 8) == 0xFF00FF00u && many_pixel(122, 8) == 0xFF0000FFu);

    /* What it draws from the surface meanwhile is what is there then. */
    many_surface();
    depths(1);
    clear(0xFF000000u);
    diffuse(0xFF00FF00u);
    quad(0, 0, 8, 8, 4000000.0f, 1, 1);
    main_surface();
    depths(0);
    pass(8);
    bind_linear(MANY_AT, 0x12, MANY_W, MANY_H, MANY_W * 4);
    mark();
    quad(0, 0, 16, 16, 0, 16, 16);
    quad(16, 0, 32, 16, 0, 16, 16);
    st = many_since();
    CHECK(st.resolved == (n > 1) && st.spread == 0);
    many_surface();
    method(0x1E70, 0);
    pass(4);
    depths(1);
    diffuse(0xFFFF0000u);
    quad(4, 0, 12, 8, 5000000.0f, 1, 1);
    st = many_since();
    CHECK(st.resolved == (n > 1) && st.spread == 0);
    main_surface();
    depths(0);
    pass(8);
    bind_linear(MANY_AT, 0x12, MANY_W, MANY_H, MANY_W * 4);
    quad(0, 16, 16, 32, 0, 16, 16);
    method(0x1E70, 0);
    pass(4);
    flip();
    CHECK(pixel(6, 6) == 0xFF00FF00u && pixel(10, 6) == 0xFF000000u
          && pixel(22, 6) == 0xFF00FF00u);
    CHECK(pixel(6, 22) == 0xFF00FF00u && pixel(10, 22) == 0xFFFF0000u);

    /* Visible pixels, of both kinds in one count. */
    many_surface();
    depths(1);
    clear(0xFF000000u);
    count_on();
    quad(0, 0, 8, 8, 4000000.0f, 1, 1);
    quad(4, 0, 12, 8, 5000000.0f, 1, 1);
    depths(0);
    rect(20, 0, 24, 4, white);
    depths(1);
    quad(30, 0, 32, 4, 5000000.0f, 1, 1);
    ask(0);
    depths(0);
    CHECK(answer(0) == 64 + 32 + 16 + 8);

    /* Stencil alone is in depth too; so is a clear of the depths. */
    clear(0xFF000000u);
    method(0x032C, 1);
    method(0x0364, 0x207);
    method(0x0368, 0x55);
    method(0x036C, 0xFF);
    method(0x0360, 0xFF);
    method(0x0370, 0x1E00);
    method(0x0374, 0x1E00);
    method(0x0378, 0x1E01);
    rect(0, 0, 8, 8, 0xFFFF0000u);
    method(0x0364, 0x202);
    method(0x0378, 0x1E00);
    rect(4, 0, 12, 8, 0xFF0000FFu);
    method(0x032C, 0);
    flip();
    CHECK(many_pixel(2, 2) == 0xFFFF0000u && many_pixel(6, 2) == 0xFF0000FFu
          && many_pixel(10, 2) == 0xFF000000u);

    /* In turns: not for ever. */
    many_surface();
    clear(0xFF000000u);
    mark();
    for (i = 0; i < 20; i++) {
        depths(1);
        quad((float)i * 4, 0, (float)i * 4 + 2, 8, 4000000.0f, 1, 1);
        depths(0);
        rect((float)i * 4 + 2, 0, (float)i * 4 + 4, 8, 0xFF000000u | (i + 1));
    }
    st = many_since();
    CHECK(n == 1 ? st.spread + st.resolved == 0 : st.spread >= 4 && st.spread <= 9);
    flip();
    for (wrong = i = 0; i < 20; i++)
        wrong += many_pixel(i * 4 + 3, 4) != (0xFF000000u | (i + 1));
    CHECK(wrong == 0);
    many_surface();                              /* but again in the next frame */
    depths(1);
    quad(0, 20, 2, 28, 4000000.0f, 1, 1);
    depths(0);
    mark();
    rect(2, 20, 4.6875f, 28, white);             /* in whole pixels */
    flip();
    CHECK(n == 1 || many_since().resolved == 1);
    CHECK(many_pixel(3, 24) == white && many_pixel(4, 24) == white);

    /* Some channels only. */
    many_surface();
    clear(0xFF102030u);
    method(0x1D90, 0xFFFFFFFFu);
    method(0x1D94, 0x23);
    flip();
    CHECK(many_pixel(5, 5) == 0xFF10FF30u && many_pixel(MANY_W - 1, MANY_H - 1) == 0xFF10FF30u);

    /* Its depths as a texture. */
    many_surface();
    clear(0);
    depths(1);
    quad(0, 0, 8, 16, 4000000.0f, 1, 1);
    depths(0);
    main_surface();
    bind_linear(MANY_Z, 0x2E, MANY_W, MANY_H, MANY_W * 4);
    method(0x1E70, 2);
    method(0x1E6C, 1);
    pass(8);
    compared(5000000.0f, 1, 16, 0, 0);
    CHECK(pixel(3, 3) == white && pixel(12, 3) == 0);
    method(0x1E6C, 0);
    method(0x1E70, 0);
    pass(4);

    /* The same memory larger: both are kept. */
    surface(MANY_AT + 0x70000u, MANY_W, MANY_H, MANY_W * 4, 0x0128);
    method(0x0214, MANY_Z + 0x8000u);
    depths(1);
    clear(0xFF000000u);
    diffuse(0xFF000000u | n);                    /* not as it was before */
    quad(0, 0, 8, 8, 4000000.0f, 1, 1);
    surface(MANY_AT + 0x70000u, MANY_W, MANY_H + 20, MANY_W * 4, 0x0128);
    method(0x0214, MANY_Z + 0x8000u);
    diffuse(0xFFFF0000u);
    quad(4, 0, 12, 8, 5000000.0f, 1, 1);
    quad(0, MANY_H, 8, MANY_H + 8, 16000000.0f, 1, 1);
    depths(0);
    flip();
    CHECK(word(MANY_AT + 0x70000u + 6 * 4) == (0xFF000000u | n)
          && word(MANY_AT + 0x70000u + 10 * 4) == 0xFFFF0000u);
    main_surface();
}

/* The edge of a cut-out, from alpha 0 to 1 over 16 pixels: half of one is
 * covered, whichever side is drawn. */
static uint32_t cut_out(uint32_t func, uint32_t ref, int blend)
{
    uint32_t mem[4] = { 0x00FFFFFFu, 0xFFFFFFFFu, 0x00FFFFFFu, 0xFFFFFFFFu };

    memcpy(s_mem + TEX_AT, mem, sizeof mem);
    many_surface();
    depths(1);
    clear(0xFF000000u);
    pass(8);
    bind_linear(TEX_AT, 0x12, 2, 2, 8);
    method(0x1B14, 0x02022000u);
    method(0x0300, 1);
    method(0x033C, func);
    method(0x0340, ref);
    method(0x0304, (uint32_t)blend);
    quad(0, 0, 32, 8, 4000000.0f, 2, 2);
    method(0x0304, 0);
    method(0x0300, 0);
    method(0x1E70, 0);
    pass(4);
    depths(0);
    flip();
    main_surface();
    return many_pixel(15, 4);
}

/* As wide as alpha's own edge, whole where that is 1 or does not change. */
static void cut_out_soft(uint32_t n)
{
    uint32_t x, wrong = 0;

    nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SOFT);
    cut_out(0x204, 200, 0);
    for (x = 0; n > 1 && x < 32; x++) {
        float a = ((float)x + 0.5f - 8.0f) / 16.0f;
        uint32_t v = (uint32_t)((a < 0 ? 0 : a > 1 ? 1 : a) * (float)n + 0.5f) * 255 / n;

        wrong += !between(many_pixel(x, 4), v < 2 ? 0 : v - 2, v + 2);
    }
    CHECK(wrong == 0);
    cut_out(0x201, 200, 0);
    CHECK((many_pixel(4, 4) | 0xFF000000u) == 0xFFFFFFFFu && many_pixel(28, 4) << 8 == 0);
    CHECK(n == 1 || between(many_pixel(13, 4), 0x7E, 0xE0));
    CHECK(n > 1 || (many_pixel(20, 4) << 8 != 0 && many_pixel(21, 4) << 8 == 0));
    CHECK(cut_out(0x204, 200, 1) << 8 == 0);
    many_surface();
    depths(1);
    clear(0xFF000000u);
    method(0x0300, 1);
    method(0x033C, 0x204);
    method(0x0340, 0x40);
    diffuse(0x60FFFFFFu);
    quad(0, 0, 8, 8, 4000000.0f, 1, 1);
    method(0x0300, 0);
    depths(0);
    flip();
    CHECK((many_pixel(4, 4) | 0xFF000000u) == 0xFFFFFFFFu);
    main_surface();
}

/* A test for each sample: the edge is where it is in the pixel. A flat picture's
 * pixels are whole. */
static void cut_out_each(uint32_t n)
{
    nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SAMPLE);
    CHECK(cut_out(0x204, 120, 0) << 8 == 0 && many_pixel(16, 4) << 8 == 0xFFFFFF00u);
    s_quad_w = 2.0f;
    CHECK(between(cut_out(0x204, 120, 0), 0x40, 0xC0) || n == 1);
    CHECK(many_pixel(14, 4) << 8 == 0 && many_pixel(16, 4) << 8 == 0xFFFFFF00u);
    CHECK(between(cut_out(0x203, 120, 0), 0x40, 0xC0) || n == 1);
    CHECK((many_pixel(14, 4) | 0xFF000000u) == 0xFFFFFFFFu && many_pixel(16, 4) << 8 == 0);
    CHECK(n < 4 || between(cut_out(0x204, 116, 0), 0x80, 0xF0));    /* more of it */
    CHECK(n < 4 || between(cut_out(0x204, 124, 0), 0x20, 0x80));
    s_quad_w = 1.0f;
}

/* A slope with an alpha test, then the same without, where it is no farther: all over the
 * first, however the first's samples are tested. With corners far outside too, whose depth
 * is the card's. */
static void drawn_over(uint32_t n)
{
    uint32_t run, each, how, i, px, wrong;

    for (run = 0; run < 4; run++)
        for (how = 0; how < NV2A_VK_ALPHA_TEST_AA_MODES; how++) {
            const float right = run & 2 ? 2000.0f : 32.0f;
            const float x[4] = { 0, right, right, 0 }, y[4] = { 0, 0, 8, 8 };

            each = run & 1;
            nv2a_vk_shade_samples((int)each);
            nv2a_vk_alpha_test_aa((Nv2aVkAlphaTestAa)how);
            many_surface();
            depths(1);
            clear(0xFF000000u);
            method(0x0354, 0x203);
            for (i = 0; i < 4; i++) {
                corner(i, x[i], y[i]);
                put_float(POS_AT + 16 * i + 8, 5000.0f + 100.0f * x[i] - 300.0f * y[i]);
            }
            method(0x0300, 1);
            method(0x033C, 0x204);
            method(0x0340, 0x40);
            diffuse(0xFFFF0000u);
            drawn_as(8, 4);
            method(0x0300, 0);
            diffuse(0xFF00FF00u);
            drawn_as(8, 4);
            depths(0);
            flip();
            for (wrong = 0, px = 0; px < 32; px++)
                wrong += many_pixel(px, 4) != 0xFF00FF00u;
            if (wrong)
                printf("drawn over: %u samples, run %u, alpha test %u\n", n, run, how);
            CHECK(wrong == 0);
            main_surface();
        }
    nv2a_vk_shade_samples(0);
    nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SHARP);
}

/* 16x16 texels on 4x4 pixels, of a picture's or of something at a distance. */
static uint32_t textured(float w, uint32_t control0, uint32_t filter)
{
    many_surface();
    depths(1);
    clear(0xFF000000u);
    pass(8);
    bind_texture(A_AT, 0x06, 4, 4);
    method(0x1B04, 0x28u | 0x06u << 8 | 3u << 16 | 4u << 20 | 4u << 24);
    method(0x1B0C, control0);
    method(0x1B14, filter);
    s_quad_w = w;
    quad(0, 0, 4, 4, 4000000.0f, 1, 1);
    s_quad_w = 1.0f;
    method(0x1B0C, 0x4003FFC0u);
    method(0x1E70, 0);
    pass(4);
    depths(0);
    flip();
    main_surface();
    return many_pixel(1, 1);
}

/* Each sample shaded: what is in a pixel of a texture is all seen, and its level
 * is what as many pixels would have. */
static void shaded_each(uint32_t n)
{
    static const uint32_t colors[3] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu };
    const uint32_t mips = 0x4003FFC0u, one = 0x40000000u;
    uint32_t level, i, mx, my, v, at = A_AT;

    xbox_swizzle_masks(16, 16, &mx, &my);
    for (level = 0; level < 3; level++)
        for (i = 0; i < 256u >> 2 * level; i++, at += 4)
            memcpy(s_mem + at, &colors[level], 4);
    show();
    CHECK(textured(2, mips, 0x01032000u) == colors[2]);
    nv2a_vk_shade_samples(1);
    CHECK(nv2a_vk_shade_samples_is());
    CHECK(n != 4 || textured(2, mips, 0x01032000u) == colors[1]);
    method(0x0300, 1);                          /* but a cut-out's level is the pixel's */
    method(0x033C, 0x204);
    method(0x0340, 0x40);
    for (i = NV2A_VK_ALPHA_TEST_AA_SOFT; i < NV2A_VK_ALPHA_TEST_AA_MODES; i++) {
        nv2a_vk_alpha_test_aa((Nv2aVkAlphaTestAa)i);
        CHECK(textured(2, mips, 0x01032000u) == colors[2]);
    }
    method(0x0300, 0);
    CHECK(textured(1, mips, 0x01032000u) == colors[2]);
    /* Cut-outs each way as well. */
    cut_out_soft(n);
    cut_out_each(n);
    for (i = 1; i <= 2; i++) {
        s_quad_w = (float)i;
        nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_PIXEL);
        CHECK(cut_out(0x204, 120, 0) << 8 == 0 && many_pixel(16, 4) << 8 == 0xFFFFFF00u);
        nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SHARP);
        CHECK(between(cut_out(0x204, 120, 0), 0x40, 0xC0) || n == 1);
        CHECK(many_pixel(13, 4) << 8 == 0 && (many_pixel(17, 4) | 0xFF000000u) == 0xFFFFFFFFu);
        CHECK(n < 4 || between(cut_out(0x201, 121, 0), 0x40, 0xC0));
        nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SOFT);  /* 0.16 and 0.78 of the samples */
        cut_out(0x204, 120, 0);
        CHECK(n < 4 || between(many_pixel(10, 4), 0x10, 0x48));
        CHECK(n < 4 || between(many_pixel(20, 4), 0xB0, 0xE8));
        CHECK(cut_out(0x204, 120, 1) << 8 == 0 || i == 2);      /* not when it blends */
    }
    nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SHARP);
    s_quad_w = 1.0f;
    for (i = 0; i < 256; i++) {                 /* columns, half of each pixel */
        v = (i & 15) % 4 < 2 ? 0xFFFFFFFFu : 0xFF000000u;
        memcpy(s_mem + A_AT + 4 * (swizzle_deposit(i & 15, mx) | swizzle_deposit(i >> 4, my)),
               &v, 4);
    }
    show();
    v = textured(1, one, 0x01012000u) & 0xFFFFFFu;
    CHECK(v == 0 || v == 0xFFFFFF);
    CHECK(n == 1 || between(textured(2, one, 0x01012000u), 0x60, 0xA0));
    nv2a_vk_shade_samples(0);
    v = textured(2, one, 0x01012000u) & 0xFFFFFFu;
    CHECK(v == 0 || v == 0xFFFFFF);
}

static void test_many(void)
{
    uint32_t n, s, x;

    setup();
    for (s = 1; s <= 3; s++)
        for (n = 1; n <= 8; n *= 2) {
            nv2a_vk_scale((int)s);
            nv2a_vk_samples((int)n);
            CHECK(nv2a_vk_samples_is() == (int)n);
            if (!nv2a_vk_samples_can((int)n))
                continue;                        /* a Mali-G68 has no 2 */
            flip();
            test_equal_depths();
            if (s == 1) {
                many_at(n);
                CHECK(cut_out(0x204, 120, 0) != 0xFF000000u || n == 1);
                CHECK(between(cut_out(0x204, 120, 0), 0x40, 0xC0) || n == 1);
                CHECK(many_pixel(14, 4) << 8 == 0 && (many_pixel(16, 4) | 0xFF000000u) == 0xFFFFFFFFu);
                CHECK(many_pixel(4, 4) << 8 == 0 && many_pixel(28, 4) == 0xFFFFFFFFu);
                CHECK(n == 1 || between(cut_out(0x206, 121, 0), 0x40, 0xC0));
                CHECK(n == 1 || between(cut_out(0x201, 121, 0), 0x40, 0xC0));
                CHECK(between(cut_out(0x203, 120, 0), 0x40, 0xC0) || n == 1);
                cut_out(0x203, 120, 0);
                CHECK((many_pixel(14, 4) | 0xFF000000u) == 0xFFFFFFFFu && many_pixel(16, 4) << 8 == 0);
                CHECK(cut_out(0x204, 254, 0) << 8 == 0 && many_pixel(25, 4) == 0xFFFFFFFFu
                      && many_pixel(22, 4) << 8 == 0);
                CHECK(cut_out(0x204, 120, 1) << 8 == 0);        /* not when it blends */
                for (x = 0; x < 4; x++) {       /* all or none, to the last step */
                    static const uint32_t func[4] = { 0x204, 0x206, 0x201, 0x203 };

                    many_surface();
                    depths(1);
                    clear(0xFF000000u);
                    method(0x0300, 1);
                    method(0x033C, func[x]);
                    method(0x0340, 0x80);
                    diffuse(0x7FFFFFFFu);
                    quad(0, 0, 8, 8, 4000000.0f, 1, 1);
                    diffuse(0x80FFFFFFu);
                    quad(10, 0, 18, 8, 4000000.0f, 1, 1);
                    diffuse(0x81FFFFFFu);
                    quad(20, 0, 28, 8, 4000000.0f, 1, 1);
                    method(0x0300, 0);
                    depths(0);
                    flip();
                    CHECK((many_pixel(4, 4) << 8 != 0) == (x >= 2));
                    CHECK((many_pixel(14, 4) << 8 != 0) == (x == 1 || x == 3));
                    CHECK((many_pixel(24, 4) << 8 != 0) == (x < 2));
                    main_surface();
                }
                nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_PIXEL);
                CHECK(cut_out(0x204, 120, 0) << 8 == 0 && many_pixel(16, 4) << 8 == 0xFFFFFF00u);
                cut_out_soft(n);
                cut_out_each(n);
                test_depth_kinds();
                test_w_buffer();
                nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SHARP);
                shaded_each(n);
                drawn_over(n);
            } else {
                /* Larger as well: averaged twice on its way back. */
                many_surface();
                depths(1);
                clear(0xFF000000u);
                diffuse(0xFFFFFFFFu);
                quad(0, 0, 8, 8, 4000000.0f, 1, 1);
                count_on();
                quad(16, 0, 24, 8, 4000000.0f, 1, 1);
                ask(0);
                depths(0);
                flip();
                CHECK(many_pixel(7, 7) == 0xFFFFFFFFu && many_pixel(8, 7) == 0xFF000000u);
                CHECK(answer(0) == 64);
                main_surface();
            }
        }
    /* What is there stays when they change; not every number is one. */
    nv2a_vk_scale(1);
    nv2a_vk_samples(4);
    flip();
    many_surface();
    depths(1);
    clear(0xFF00FFFFu);
    nv2a_vk_samples(3);
    nv2a_vk_samples(16);
    nv2a_vk_samples(0);
    CHECK(nv2a_vk_samples_is() == 4);
    nv2a_vk_samples(1);
    flip();
    CHECK(many_pixel(50, 50) == 0xFF00FFFFu);
    /* A texture's: square, and drawn with one. */
    nv2a_vk_samples(4);
    flip();
    /* A depth buffer drawn without colours first has several once it has some,
     * and then without them too. */
    surface(0, MANY_W, MANY_H, MANY_W * 4, 0x0128);
    method(0x0214, MANY_Z + 0x40000u);
    clear(0);
    for (x = 0; x < 2; x++) {
        many_surface();
        method(0x0214, MANY_Z + 0x40000u);
        clear(0xFF000000u);
        method(0x0210, 0);
        depths(1);
        quad(0, 0, 10.6875f, 8, 4000000.0f, 1, 1);
        many_surface();
        method(0x0214, MANY_Z + 0x40000u);
        diffuse(0xFFFFFFFFu);
        quad(4, 0, 20, 8, 8000000.0f, 1, 1);
        depths(0);
        flip();
        CHECK(many_pixel(6, 4) == 0xFF000000u && many_pixel(14, 4) == 0xFFFFFFFFu);
        CHECK(between(many_pixel(10, 4), 0x40, 0xC0));
    }
    texels(MANY_Z + 0x40000u, 0x12, MANY_W, MANY_H, MANY_W * 4);
    CHECK(pixel(3, 3) == 0x3D090000u && pixel(14, 14) == 0xFFFFFF00u);
    method(0x1E70, 0);
    pass(4);
    surface(MANY_AT, MANY_W, MANY_W, MANY_W * 4, 0x0128);
    method(0x0214, MANY_Z + 0x10000u);
    mark();
    clear(0xFF000000u);
    diffuse(0xFFFFFFFFu);
    quad(10, 4, 20.6875f, 12, 4000000.0f, 1, 1);
    depths(0);
    flip();
    CHECK(many_pixel(20, 8) == 0xFFFFFFFFu && many_since().resolved == 0);
    nv2a_vk_samples(1);
    main_surface();
    flip();
}

static PFN_vkCmdClearAttachments s_clear;
static unsigned s_part_clears;

/* Clears of less than the depth buffer, which is MANY_H rows; of colours alone, the image may
 * be the one of one sample. */
static void VKAPI_PTR clear_seen(VkCommandBuffer cmd, uint32_t n, const VkClearAttachment *at,
                                 uint32_t rects, const VkClearRect *r)
{
    s_part_clears += at[n - 1].aspectMask != VK_IMAGE_ASPECT_COLOR_BIT
                     && (r->rect.extent.width < MANY_W || r->rect.extent.height < MANY_H);
    s_clear(cmd, n, at, rects, r);
}

static uint32_t many_half(uint32_t x, uint32_t y)
{
    uint16_t v;

    memcpy(&v, s_mem + MANY_AT + (y * MANY_W + x) * 2, 2);
    return v;
}

/* A part of a surface cleared, of its depths and of its stencils, exactly; on NVIDIA's
 * cards with several samples not by vkCmdClearAttachments. */
static void test_part_clear(void)
{
    static const uint32_t flags[] = { 0xF3, 0xF0, 0x01, 0x02, 0xF1, 0xF2, 0x03 };
    static const uint32_t formats[] = { 0x0121, 0x0122, 0x0123 };
    const uint32_t red = 0xFFFF0000u, old = 0xFF102030u, far_z = 0x7FFFFF11u;
    uint32_t half[3][2], n, i;

    setup();
    nv2a_vk_scale(1);
    s_clear = vkCmdClearAttachments;
    vkCmdClearAttachments = clear_seen;
    for (n = 1; n <= 4; n += 3) {
        nv2a_vk_samples((int)n);
        flip();
        s_part_clears = 0;
        for (i = 0; i < 28; i++) {
            uint32_t how = flags[i % 7], c = rnd(), z = rnd(), depth;

            many_surface();
            depths(1);
            method(0x1D8C, far_z);
            method(0x1D90, old);
            method(0x1D94, 0xF3);
            method(0x1D98, 4u | 11u << 16);      /* columns 4-11, rows 2-9 */
            method(0x1D9C, 2u | 9u << 16);
            method(0x1D8C, z);
            method(0x1D90, c);
            count_on();
            method(0x1D94, how);
            ask(0);
            depths(0);
            flip();
            CHECK(answer(0) == 0);
            c = how & 0xF0 ? c : old;
            CHECK(many_pixel(4, 2) == c && many_pixel(11, 9) == c);
            CHECK(many_pixel(3, 2) == old && many_pixel(12, 9) == old);
            CHECK(many_pixel(4, 1) == old && many_pixel(11, 10) == old);
            depth = (how & 1 ? z & 0xFFFFFF00u : far_z & 0xFFFFFF00u)
                  | (how & 2 ? z & 0xFFu : far_z & 0xFFu);
            texels(MANY_Z, 0x12, MANY_W, MANY_H, MANY_W * 4);
            CHECK(pixel(4, 2) == depth && pixel(11, 9) == depth);
            CHECK(pixel(3, 2) == far_z && pixel(12, 9) == far_z);
            CHECK(pixel(4, 1) == far_z && pixel(11, 10) == far_z);
            method(0x1E70, 0);
            pass(4);
        }
        /* 16 bits: as with one sample, the bit that is not alpha's too. */
        for (i = 0; i < 6; i++) {
            surface(MANY_AT, MANY_W, MANY_H, MANY_W * 2, formats[i / 2]);
            method(0x0214, MANY_Z);
            method(0x1D98, 1023u << 16);
            method(0x1D9C, 1023u << 16);
            clear(0);
            method(0x1D98, 4u | 11u << 16);
            method(0x1D9C, 2u | 9u << 16);
            clear(i & 1 ? 0xFF8040C0u : 0x00FF80FFu);
            flip();
            if (n == 1)
                half[i / 2][i & 1] = many_half(4, 2);
            CHECK(many_half(4, 2) == half[i / 2][i & 1] && many_half(4, 2) != many_half(3, 2));
        }
        /* All of a surface, its depth buffer larger; then a w-buffer in that. */
        many_surface();
        clear(old);
        surface(MANY_AT, MANY_W, MANY_H - 8, MANY_W * 4, 0x0128);
        method(0x0214, MANY_Z);
        clear(old);
        depths(1);
        method(0x0290, 0x10000);
        w_quad(0, 8, 5000.0f, red);
        w_quad(4, 12, 6000.0f, 0xFF00FF00u);
        method(0x0290, 0);
        depths(0);
        flip();
        CHECK(many_pixel(6, 2) == red && many_pixel(10, 2) == 0xFF00FF00u
              && many_pixel(14, 2) == old);
        if (n == 1)
            CHECK(s_part_clears >= 24);
        else if (strstr(nv2a_vk_card(), "NVIDIA"))
            CHECK(s_part_clears == 0);
        many_surface();
    }
    vkCmdClearAttachments = s_clear;
    nv2a_vk_samples(1);
    main_surface();
    flip();
}

/* `nv2a-vk-draw-test test_name`: only that test, from a fresh start (ctest runs
 * each so, side by side). */

/* A target the card cannot draw (swizzled, 8192 pixels wide): its draws and
 * its clear are not drawn, they are counted, and the renderer says so once. */
static void test_refused(void)
{
    char path[64], line[256];
    unsigned said = 0;
    FILE *f;
    int saved;

    mark();
    xbox_HostLogFlush();
    /* A file of its own: ctest runs this test twice, at times at once. */
#if defined(_WIN32)
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.refused", (unsigned long)GetCurrentProcessId());
#else
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.refused", (unsigned long)getpid());
#endif
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (!f)
        return;
#if defined(_WIN32)
    saved = _dup(2);
    _dup2(_fileno(f), 2);
#else
    saved = dup(2);
    dup2(fileno(f), 2);
#endif
    surface(A_AT, 64, 16, 0, 0x0228u | 13u << 16 | 1u << 24);
    quad(0, 0, 16, 16, 0, 1, 1);
    quad(0, 0, 8, 8, 0, 1, 1);
    clear(0xFF00FF00u);
    xbox_HostLogFlush();
#if defined(_WIN32)
    _dup2(saved, 2);
    _close(saved);
#else
    dup2(saved, 2);
    close(saved);
#endif
    fclose(f);
    f = fopen(path, "r");
    CHECK(f != NULL);
    while (f && fgets(line, sizeof line, f))
        said += strstr(line, "surface not drawn into") != NULL;
    if (f)
        fclose(f);
    remove(path);
    CHECK(refused() == 3);
    CHECK(said == 1);
    s_refusals += refused();
    main_surface();
}

static const char *s_only;

/* Each test starts from the same random numbers, whatever ran before it,
   and says how long it took. */
static void run_one(const char *name, void (*test)(void))
{
    struct timespec a, b;

    if (s_only && strcmp(name, s_only) != 0)
        return;
    s_seed = 1;
    timespec_get(&a, TIME_UTC);
    test();
    timespec_get(&b, TIME_UTC);
    printf("%6ld ms  %s\n", (long)((b.tv_sec - a.tv_sec) * 1000 +
                                   (b.tv_nsec - a.tv_nsec) / 1000000), name);
}
#define RUN(test) run_one(#test, test)

/* All that draws, with the title's CPU looking at each result. */
static void test_all(void)
{
    setup();
    RUN(test_clear);
    RUN(test_coverage);
    RUN(test_depth);
    RUN(test_depth_past_format);
    RUN(test_float_depth);
    RUN(test_stencil);
    RUN(test_cull);
    RUN(test_blend);
    RUN(test_logic);
    RUN(test_alpha);
    RUN(test_reports);
    RUN(test_report_quiet);
    RUN(test_rhythm_age);
    RUN(test_rhythm_draws);
    RUN(test_perf);
    RUN(test_formats);
    RUN(test_dither);
    RUN(test_fade);
    RUN(test_texture);
    RUN(test_cpu_writes);
    RUN(test_drawn);
    RUN(test_whole_clears);
    RUN(test_anisotropy);
    RUN(test_lines_and_points);
    RUN(test_sizes);
    RUN(test_fill_modes);
    RUN(test_border);
    RUN(test_combiners);
    RUN(test_color_sum);
    RUN(test_two_sided);
    RUN(test_stages);
    RUN(test_depth_writers);
    RUN(test_depth_textures);
    RUN(test_depth_kinds);
    RUN(test_blits);
    RUN(test_blit_on_card);
    RUN(test_blit_through_memory);
    RUN(test_title_over_depth);
    RUN(test_w_buffer);
    RUN(test_vertex_formats);
    RUN(test_fixed_states);
    RUN(test_fog);
    RUN(test_polygon_offset);
    RUN(test_near_surfaces);
    RUN(test_depth_corners);
    RUN(test_vertex_sources);
    RUN(test_vertex_paths);
    RUN(test_program_corners);
    RUN(test_programs);
    RUN(test_scale);
    RUN(test_scale_most);
    RUN(test_flat_edges);
    RUN(test_title_blur);
    RUN(test_many);
    RUN(test_part_clear);
}

/* ---- the window's swap chain (nv2a_vk_present.h): `present` -------------- */

#if defined(_WIN32)

static uint32_t s_seen[1280 * 960], s_seen_w, s_seen_h;

static void seen(const uint32_t *px, uint32_t w, uint32_t h)
{
    if ((size_t)w * h <= sizeof s_seen / 4)
        memcpy(s_seen, px, (size_t)w * h * 4);
    s_seen_w = w;
    s_seen_h = h;
    InterlockedIncrement(&s_seen_count);
}

static uint32_t at(uint32_t x, uint32_t y)
{
    return x < s_seen_w && y < s_seen_h ? s_seen[y * s_seen_w + x] & 0xFFFFFFu : 0xBAD00000u;
}

#define AWAY (-20000)                           /* on no screen, and never in front */

static volatile LONG s_closed;                  /* WM_CLOSE came; the window stays */

static DWORD WINAPI window_thread(LPVOID opened)
{
    MSG m;

    s_window = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "STATIC", "nv2a_vk_present",
                               WS_POPUP, AWAY, AWAY, 800, 480, NULL, NULL, NULL, NULL);
    ShowWindow((HWND)s_window, SW_SHOWNOACTIVATE);
    if (s_on_open)
        s_on_open(s_window);
    SetEvent((HANDLE)opened);
    while (GetMessageA(&m, NULL, 0, 0) > 0)
        if (m.message == WM_CLOSE)
            InterlockedIncrement(&s_closed);
        else
            DispatchMessageA(&m);
    return 0;
}

static void fits(uint32_t w, uint32_t h, uint32_t rows_of, uint32_t rows, int x0, int y0, int x1,
                 int y1, uint32_t want)
{
    VkOffset3D to[2], from[2];

    nv2a_vk_present_fit(w, h, NV2A_VK_ASPECT_4_3, 640, rows_of, rows, 0, to, from);
    CHECK(to[0].x == x0 && to[0].y == y0 && to[1].x == x1 && to[1].y == y1);
    CHECK(from[0].x == 0 && from[0].y == 0 && from[1].x == 640 && from[1].y == (int32_t)want);
    CHECK(to[0].z == 0 && to[1].z == 1 && from[0].z == 0 && from[1].z == 1);
}

static void fits_in(Nv2aVkAspect aspect, uint32_t w, uint32_t h, int x0, int y0, int x1, int y1)
{
    VkOffset3D to[2], from[2];

    nv2a_vk_present_fit(w, h, aspect, 640, 480, 480, 0, to, from);
    CHECK(to[0].x == x0 && to[0].y == y0 && to[1].x == x1 && to[1].y == y1 && from[1].y == 480);
}

/* The overscan crop: the same share of the width and the height at each edge. */
static void crops(uint32_t pic_w, uint32_t h, uint32_t rows, unsigned crop, int fx0, int fy0,
                  int fx1, int fy1, int y1)
{
    VkOffset3D to[2], from[2];

    nv2a_vk_present_fit(1280, 960, NV2A_VK_ASPECT_4_3, pic_w, h, rows, crop, to, from);
    CHECK(from[0].x == fx0 && from[0].y == fy0 && from[1].x == fx1 && from[1].y == fy1);
    CHECK(to[0].x == 0 && to[0].y == 0 && to[1].x == 1280 && to[1].y == y1);
}

/* What a 2560x1600 screen is given of a picture this large, 16:9. */
static void sized(uint32_t pic_w, uint32_t rows, uint32_t want_w, uint32_t want_h)
{
    uint32_t w = 2560, h = 1600;
    VkOffset3D to[2], from[2];

    nv2a_vk_present_size(&w, &h, NV2A_VK_ASPECT_16_9, pic_w, rows, rows, 0);
    CHECK(w == want_w && h == want_h);
    nv2a_vk_present_fit(w, h, NV2A_VK_ASPECT_16_9, pic_w, rows, rows, 0, to, from);
    CHECK(w == 2560 || (to[1].x - to[0].x >= (int32_t)pic_w
                        && to[1].y - to[0].y >= (int32_t)rows));
}

static void test_aspects(void)
{
    unsigned i;

    for (i = 1; i < NV2A_VK_ASPECTS; i++)
        CHECK(nv2a_vk_present_aspect((Nv2aVkAspect)i, 0) == (Nv2aVkAspect)i
              && nv2a_vk_present_aspect((Nv2aVkAspect)i, 1) == (Nv2aVkAspect)i);
    CHECK(nv2a_vk_present_aspect(NV2A_VK_ASPECT_AUTO, 0) == NV2A_VK_ASPECT_4_3);
    CHECK(nv2a_vk_present_aspect(NV2A_VK_ASPECT_AUTO, 1) == NV2A_VK_ASPECT_16_9);
    fits_in(NV2A_VK_ASPECT_16_9, 1920, 1080, 0, 0, 1920, 1080);
    fits_in(NV2A_VK_ASPECT_16_9, 800, 480, 0, 15, 800, 465);
    fits_in(NV2A_VK_ASPECT_16_9, 1000, 450, 100, 0, 900, 450);
    fits_in(NV2A_VK_ASPECT_16_9, 640, 480, 0, 60, 640, 420);
    fits_in(NV2A_VK_ASPECT_4_3, 1920, 1080, 240, 0, 1680, 1080);
    crops(640, 480, 480, 0, 0, 0, 640, 480, 960);
    crops(640, 480, 480, 35, 22, 17, 618, 463, 960);    /* 3.5%: 22.4 and 16.8 */
    crops(1280, 960, 960, 50, 64, 48, 1216, 912, 960);
    crops(640, 400, 480, 50, 32, 24, 608, 400, 835);    /* ends early: 376 rows of 432 */
    crops(640, 480, 480, 500, 32, 24, 608, 456, 960);   /* no more than 5% */
    sized(640, 480, 1280, 800);         /* half */
    sized(1280, 960, 1707, 1067);
    sized(1920, 1440, 2560, 1600);
    sized(2560, 1920, 2560, 1600);      /* no more than the screen */
    CHECK(nv2a_vk_present_fill(0, 0) == 1 && nv2a_vk_present_fill(640, 480) == 1);
    CHECK(nv2a_vk_present_fill(641, 480) == 2 && nv2a_vk_present_fill(640, 481) == 2);
    CHECK(nv2a_vk_present_fill(1920, 1080) == 3 && nv2a_vk_present_fill(1440, 1080) == 3);
    CHECK(nv2a_vk_present_fill(1280, 960) == 2 && nv2a_vk_present_fill(3840, 2160) == 5);
}

static char s_ini[64];                  /* this process's own: tests run side by side */

/* The renderer's section of the test's settings.ini. */
static void ini_write(const char *text)
{
    FILE *f = fopen(s_ini, "wb");

    if (f) {
        fputs("[video]\n", f);
        fputs(text, f);
        fclose(f);
    }
}

static int ini_is(const char *want)
{
    char text[1024] = "", *at = text;
    FILE *f = fopen(s_ini, "rb");

    if (!f)
        return 0;
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    while (*at == '#') {                        /* the heading */
        at = strchr(at, '\n');
        if (!at)
            return 0;
        at++;
    }
    if (strncmp(at, "[video]\n", 8) != 0)
        return !*at && !*want;
    return strcmp(at + 8, want) == 0;
}

static int set_to(int which, const char *value)
{
    return strcmp(nv2a_vk_setting_value(which, nv2a_vk_setting_is(which)), value) == 0;
}

static void test_settings(void)
{
    int i, v;

    remove(s_ini);
    nv2a_vk_settings_load_from(s_ini);
    for (i = 0; i < NV2A_VK_SETTINGS; i++)      /* the defaults */
        CHECK(nv2a_vk_setting_name(i)       /* fullscreen: once there is a window */
              && (nv2a_vk_setting_is(i) == nv2a_vk_setting_default_is(i)
                  || i == NV2A_VK_SET_FULLSCREEN)
              && nv2a_vk_setting_default_is(i)
              == (i == NV2A_VK_SET_ALPHA_TEST_AA ? 2 : i == NV2A_VK_SET_SCALE ? 2
                  : i == NV2A_VK_SET_ANISO ? 3 : i == NV2A_VK_SET_FULLSCREEN
                  || i == NV2A_VK_SET_WIDESCREEN || i == NV2A_VK_SET_FILTER || i == NV2A_VK_SET_VSYNC
                  || i == NV2A_VK_SET_EDGE_BLEEDING));
    CHECK(s_console_wide == 1 && !ini_is(""));
    CHECK(!nv2a_vk_setting_name(NV2A_VK_SETTINGS) && !nv2a_vk_setting_name(-1));
    for (v = 0; nv2a_vk_setting_value(NV2A_VK_SET_SCALE, v); v++)
        ;
    CHECK(v == NV2A_VK_SCALES + 1 && !nv2a_vk_setting_value(NV2A_VK_SET_SCALE, -1));

    /* They are kept with the first that is chosen, and come back. */
    CHECK(nv2a_vk_scale_is() == 2 && nv2a_vk_anisotropy_is() == 8
          && nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF);
    nv2a_vk_setting_choose(NV2A_VK_SET_ASPECT, 2);
    CHECK(ini_is("scale=2\nanisotropy=8\naspect=16:9\nfullscreen=on\n"));
    nv2a_vk_setting_choose(NV2A_VK_SET_SCALE, 1);
    nv2a_vk_setting_choose(NV2A_VK_SET_SMOOTH, 1);
    nv2a_vk_setting_default(NV2A_VK_SET_SCALE);
    nv2a_vk_setting_default(NV2A_VK_SET_SMOOTH);
    nv2a_vk_setting_default(NV2A_VK_SET_ASPECT);
    CHECK(nv2a_vk_scale_is() == 2 && nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF
          && nv2a_vk_aspect_is() == NV2A_VK_ASPECT_AUTO);
    CHECK(ini_is("scale=2\nanisotropy=8\nfullscreen=on\n"));
    /* A file without them leaves what is built in. */
    nv2a_vk_scale(1);
    nv2a_vk_anisotropy(1);
    nv2a_vk_present_smooth(NV2A_VK_SMOOTH_OFF);
    ini_write("");
    nv2a_vk_settings_load_from(s_ini);
    CHECK(nv2a_vk_scale_is() == 1 && nv2a_vk_anisotropy_is() == 1
          && nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF);

    /* What is chosen is done, and kept; what is not, is not written. */
    nv2a_vk_setting_choose(NV2A_VK_SET_SCALE, 3);
    nv2a_vk_setting_choose(NV2A_VK_SET_ASPECT, 2);
    nv2a_vk_setting_choose(NV2A_VK_SET_ASPECT, 4);
    nv2a_vk_setting_choose(NV2A_VK_SETTINGS, 0);
    CHECK(nv2a_vk_scale_is() == 3 && nv2a_vk_aspect_is() == NV2A_VK_ASPECT_16_9);
    CHECK(ini_is("scale=3\naspect=16:9\n"));
    nv2a_vk_setting_choose(NV2A_VK_SET_ANISO, 0);
    CHECK(nv2a_vk_anisotropy_is() == 1 && ini_is("scale=3\nanisotropy=title\naspect=16:9\n"));
    nv2a_vk_setting_choose(NV2A_VK_SET_ANISO, 1);
    CHECK(nv2a_vk_anisotropy_is() == 2);
    nv2a_vk_scale(1);                           /* the program's own is not kept */
    nv2a_vk_aspect(NV2A_VK_ASPECT_AUTO);
    nv2a_vk_anisotropy(1);
    nv2a_vk_settings_load_from(s_ini);
    CHECK(nv2a_vk_scale_is() == 3 && nv2a_vk_aspect_is() == NV2A_VK_ASPECT_16_9
          && nv2a_vk_anisotropy_is() == 2);

    nv2a_vk_setting_choose(NV2A_VK_SET_AA, 5);
    CHECK(nv2a_vk_samples_is() == 4 && nv2a_vk_shade_samples_is() && set_to(NV2A_VK_SET_AA, "ssaa4"));
    nv2a_vk_setting_choose(NV2A_VK_SET_AA, 3);
    CHECK(nv2a_vk_samples_is() == 8 && !nv2a_vk_shade_samples_is());
    nv2a_vk_shade_samples(1);
    CHECK(set_to(NV2A_VK_SET_AA, "ssaa8"));
    nv2a_vk_setting_choose(NV2A_VK_SET_SMOOTH, 2);
    CHECK(nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_SMAA && set_to(NV2A_VK_SET_SMOOTH, "smaa"));
    nv2a_vk_setting_choose(NV2A_VK_SET_SMOOTH, 0);
    nv2a_vk_setting_choose(NV2A_VK_SET_AA, 0);
    CHECK(nv2a_vk_samples_is() == 1 && !nv2a_vk_shade_samples_is() && set_to(NV2A_VK_SET_AA, "off"));

    /* All of them. What is not known stays in the file, before them. */
    ini_write("# a line\r\nscale=fit\r\nantialiasing=msaa4\r\nalpha_test_aa=soft\r\n"
              "anisotropy=16\r\naspect=16:9\r\nwidescreen=on\r\n"
              "filter=point\r\nvsync=fifo\r\nfullscreen=on\r\npanel=3\r\nother=1\r\nscale=9\r\n"
              "nonsense");
    nv2a_vk_settings_load_from(s_ini);
    CHECK(nv2a_vk_samples_is() == 4);
    CHECK(nv2a_vk_alpha_test_aa_is() == NV2A_VK_ALPHA_TEST_AA_SOFT);
    CHECK(set_to(NV2A_VK_SET_AA, "msaa4") && set_to(NV2A_VK_SET_ALPHA_TEST_AA, "soft"));
    CHECK(set_to(NV2A_VK_SET_SCALE, "fit") && set_to(NV2A_VK_SET_ANISO, "16")
          && set_to(NV2A_VK_SET_ASPECT, "16:9") && set_to(NV2A_VK_SET_WIDESCREEN, "on")
          && set_to(NV2A_VK_SET_FILTER, "point") && set_to(NV2A_VK_SET_VSYNC, "on")
          && set_to(NV2A_VK_SET_PANEL, "off"));
    CHECK(s_console_wide == 1 && s_full == 0);  /* that when there is a window */
    nv2a_vk_settings_poll();
    nv2a_vk_settings_window();
    CHECK(s_full == 1);
    /* The console's setting is the next start's. */
    nv2a_vk_setting_choose(NV2A_VK_SET_WIDESCREEN, 0);
    CHECK(s_console_wide == 1 && set_to(NV2A_VK_SET_WIDESCREEN, "off"));
    CHECK(ini_is("# a line\nother=1\nnonsense\n"
                 "scale=fit\nantialiasing=msaa4\nantialiasing_on=on\nalpha_test_aa=soft\n"
                 "anisotropy=16\n"
                 "aspect=16:9\nwidescreen=off\nfilter=point\nvsync=on\nfullscreen=on\n"));
    s_full = 0;                                 /* by the window's own key */
    nv2a_vk_settings_poll();
    CHECK(ini_is("# a line\nother=1\nnonsense\n"
                 "scale=fit\nantialiasing=msaa4\nantialiasing_on=on\nalpha_test_aa=soft\n"
                 "anisotropy=16\n"
                 "aspect=16:9\nwidescreen=off\nfilter=point\nvsync=on\nfullscreen=off\n"));

    /* The developer options are not kept; what an older version wrote is not read,
     * and goes with the next setting that is saved. */
    ini_write("scale=3\ncapture_frames=30\ncapture_every=10\nflip_interval=1\n");
    nv2a_vk_settings_load_from(s_ini);
    CHECK(nv2a_pb_flip_interval() == 0 && nv2a_capture_frames() == 1 && nv2a_capture_every() == 1);
    nv2a_vk_setting_choose(NV2A_VK_SET_FLIP_INTERVAL, 1);
    nv2a_vk_setting_choose(NV2A_VK_SET_CAPTURE_FRAMES, 1);
    nv2a_vk_setting_choose(NV2A_VK_SET_CAPTURE_EVERY, 1);
    CHECK(nv2a_pb_flip_interval() == 1 && nv2a_capture_frames() == 10 && nv2a_capture_every() == 2);
    nv2a_vk_setting_choose(NV2A_VK_SET_SCALE, 2);
    CHECK(ini_is("scale=2\n"));
    nv2a_vk_setting_default(NV2A_VK_SET_FLIP_INTERVAL);
    nv2a_vk_setting_default(NV2A_VK_SET_CAPTURE_FRAMES);
    nv2a_vk_setting_default(NV2A_VK_SET_CAPTURE_EVERY);
    CHECK(nv2a_pb_flip_interval() == 0 && nv2a_capture_frames() == 1 && nv2a_capture_every() == 1);

    /* The environment wins, and is not written. */
#if defined(_WIN32)
    _putenv_s("RECOMP_NV2A_VK_SCALE", "2");
    _putenv_s("RECOMP_VIDEO_WIDESCREEN", "off");
    ini_write("scale=4\nwidescreen=on\nfullscreen=on\n");
    s_console_wide = -1;
    nv2a_vk_scale(1);
    nv2a_vk_settings_env();                     /* as the renderer starts */
    CHECK(nv2a_vk_scale_is() == 2);
    nv2a_vk_settings_load_from(s_ini);
    CHECK(nv2a_vk_scale_is() == 2 && s_console_wide == -1);
    CHECK(nv2a_vk_setting_default_is(NV2A_VK_SET_SCALE) != 3);
    CHECK(!strcmp(nv2a_vk_setting_forced(NV2A_VK_SET_SCALE), "RECOMP_NV2A_VK_SCALE"));
    CHECK(!strcmp(nv2a_vk_setting_forced(NV2A_VK_SET_WIDESCREEN), "RECOMP_VIDEO_WIDESCREEN"));
    CHECK(!nv2a_vk_setting_forced(NV2A_VK_SET_ASPECT));
    nv2a_vk_setting_choose(NV2A_VK_SET_FILTER, 1);
    CHECK(ini_is("scale=4\nwidescreen=on\nfilter=linear\nfullscreen=on\n"));
    nv2a_vk_setting_choose(NV2A_VK_SET_SCALE, 1);
    CHECK(nv2a_vk_scale_is() == 1);
    CHECK(ini_is("scale=1\nwidescreen=on\nfilter=linear\nfullscreen=on\n"));
    _putenv_s("RECOMP_NV2A_VK_SCALE", "");
    _putenv_s("RECOMP_VIDEO_WIDESCREEN", "");
    /* Only the file's words: another is said, and left out. */
    _putenv_s("RECOMP_NV2A_VK_FIX_EDGE_BLEEDING", "1");
    _putenv_s("RECOMP_PRESENT_FILTER", "point");
    nv2a_vk_fix_edge_bleeding(0);
    nv2a_vk_present_filter(0);
    nv2a_vk_settings_env();
    CHECK(!nv2a_vk_fix_edge_bleeding_is() && !nv2a_vk_setting_forced(NV2A_VK_SET_EDGE_BLEEDING));
    CHECK(nv2a_vk_present_filter_is() == 1
          && !strcmp(nv2a_vk_setting_forced(NV2A_VK_SET_FILTER), "RECOMP_PRESENT_FILTER"));
    _putenv_s("RECOMP_NV2A_VK_FIX_EDGE_BLEEDING", "");
    _putenv_s("RECOMP_PRESENT_FILTER", "");
    nv2a_vk_present_filter(0);
    /* At a start an older version's file gets what a launcher reads: a window stays one,
     * and whether there is any antialiasing. */
    ini_write("scale=3\nantialiasing=msaa2\nvsync=fifo\n");
    nv2a_vk_settings_load_from(s_ini);
    nv2a_vk_settings_load();
    CHECK(nv2a_vk_samples_is() == 2);
    nv2a_vk_setting_choose(NV2A_VK_SET_SCALE, 4);
    CHECK(ini_is("scale=4\nantialiasing=msaa2\nantialiasing_on=on\nvsync=on\nfullscreen=off\n"));
    ini_write("antialiasing=off\nantialiasing_on=on\nfullscreen=on\n");
    nv2a_vk_settings_load_from(s_ini);
    nv2a_vk_settings_load();
    CHECK(ini_is("antialiasing=off\nfullscreen=on\n"));
    ini_write("scale=1\nwidescreen=on\nfilter=linear\nfullscreen=on\n");
    /* No file (RECOMP_SETTINGS=0): none read, none written. */
    nv2a_vk_settings_load_from(s_ini);
    CHECK(s_console_wide == 1);
    nv2a_vk_settings_load_from(NULL);
    CHECK(s_console_wide == 1);
    CHECK(nv2a_vk_scale_is() == 1);
    nv2a_vk_setting_choose(NV2A_VK_SET_FILTER, 0);
    CHECK(ini_is("scale=1\nwidescreen=on\nfilter=linear\nfullscreen=on\n"));
#endif
    nv2a_vk_settings_load_from(NULL);
    remove(s_ini);
    s_full = 0;
    nv2a_vk_scale(1);
    nv2a_vk_aspect(NV2A_VK_ASPECT_AUTO);
    nv2a_vk_anisotropy(1);
    nv2a_vk_samples(1);
    nv2a_vk_alpha_test_aa(NV2A_VK_ALPHA_TEST_AA_SHARP);
    nv2a_vk_present_filter(0);
    nv2a_vk_present_vsync(1);
}

static void test_modes(void)
{
    static const VkPresentModeKHR all[] = {
        VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_FIFO_RELAXED_KHR };

    CHECK(nv2a_vk_present_mode(1, all, 4) == VK_PRESENT_MODE_FIFO_KHR);
    CHECK(nv2a_vk_present_mode(1, all, 0) == VK_PRESENT_MODE_FIFO_KHR);
    CHECK(nv2a_vk_present_mode(0, all, 4) == VK_PRESENT_MODE_IMMEDIATE_KHR);
    CHECK(nv2a_vk_present_mode(0, all + 1, 3) == VK_PRESENT_MODE_MAILBOX_KHR);
    CHECK(nv2a_vk_present_mode(0, all + 2, 2) == VK_PRESENT_MODE_FIFO_KHR);
    CHECK(nv2a_vk_present_mode(0, all, 0) == VK_PRESENT_MODE_FIFO_KHR);
}

/* The words settings.ini had for vsync before it was on or off. */
static void test_old_vsync(void)
{
    static const struct { const char *line; int on; } m[] = {
        { "vsync=immediate\n", 0 }, { "vsync=fifo\n", 1 }, { "vsync=mailbox\n", 1 },
        { "vsync=adaptive\n", 1 }, { "vsync=off\n", 0 }, { "vsync=on\n", 1 } };
    unsigned i;

    for (i = 0; i < sizeof m / sizeof m[0]; i++) {
        nv2a_vk_present_vsync(!m[i].on);
        ini_write(m[i].line);
        nv2a_vk_settings_load_from(s_ini);
        CHECK(nv2a_vk_present_vsync_is() == m[i].on);
    }
    nv2a_vk_settings_load_from(NULL);
    remove(s_ini);
    nv2a_vk_present_vsync(1);
}

static Nv2aVkPresentStats shown_stats(void)
{
    Nv2aVkPresentStats st;

    nv2a_vk_present_stats(&st);
    return st;
}

/* Waits up to a second for `n` pictures since the start. */
static int shown_by(unsigned n)
{
    unsigned i;

    for (i = 0; i < 200 && shown_stats().shown < n; i++)
        Sleep(5);
    return shown_stats().shown == n;
}

/* Waits up to a second for another picture drawn again. The thread counts it
 * after it was seen. */
static int redrawn_since(unsigned n)
{
    unsigned i;

    for (i = 0; i < 200 && shown_stats().redrawn == n; i++)
        Sleep(5);
    return shown_stats().redrawn != n;
}

#if defined(XBOXRECOMP_IMGUI)
/* What is drawn on the black in this part. */
static unsigned drawn(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    unsigned n = 0;
    uint32_t x, y;

    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++)
            n += at(x, y) != 0;
    return n;
}

static int seen_after(LONG count, unsigned ms)
{
    unsigned i;

    for (i = 0; i < ms / 5 && s_seen_count == count; i++)
        Sleep(5);
    return s_seen_count != count;
}

/* Until what is in the window says so: a second at most, then CHECK it. */
#define WAIT_FOR(c) do { unsigned w_; \
    for (w_ = 0; w_ < 200 && !(c); w_++) Sleep(5); } while (0)

#define GW 1280u
#define GH 960u
#define GROUND 0x406080u                        /* the picture's one colour */

static unsigned count_of(uint32_t color)
{
    unsigned n = 0, i;

    for (i = 0; i < GW * GH; i++)
        n += (s_seen[i] & 0xFFFFFFu) == color;
    return n;
}

/* The most pixels of a colour in a column, and how many columns have that many. */
static unsigned tallest(uint32_t color, unsigned *columns, uint32_t y0, uint32_t y1)
{
    unsigned best = 0, n;
    uint32_t x, y;

    *columns = 0;
    for (x = 0; x < GW; x++) {
        for (n = 0, y = y0; y < y1; y++)
            n += at(x, y) == color;
        if (n > best) {
            best = n;
            *columns = 0;
        }
        *columns += n == best && n;
    }
    return best;
}

#define ORANGE_BAR 0xD95926u
#define AQUA_BAR   0x199E70u

/* The rows a graph's line reaches here, the highest and the lowest. */
enum { AQUA, BLUE, ORANGE };
static void line_rows(int color, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                      uint32_t *top, uint32_t *low)
{
    uint32_t x, y;

    *top = GH, *low = 0;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            uint32_t c = at(x, y), r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;

            /* most of the pixel */
            if (color == AQUA ? g > r + 50 : color == BLUE ? b > r + 80 : r > b + 80) {
                *top = y < *top ? y : *top;
                *low = y > *low ? y : *low;
            }
        }
}

static void panel_box(uint32_t *x0, uint32_t *y0, uint32_t *x1, uint32_t *y1)
{
    uint32_t x, y;

    *x0 = GW, *y0 = GH, *x1 = *y1 = 0;
    for (y = 0; y < GH; y++)
        for (x = 0; x < GW; x++)
            if (at(x, y) != GROUND) {
                *x0 = x < *x0 ? x : *x0;
                *y0 = y < *y0 ? y : *y0;
                *x1 = x > *x1 ? x : *x1;
                *y1 = y > *y1 ? y : *y1;
            }
}

static void in_phase(int phase, double ms)
{
    int was = nv2a_perf_phase(phase);

    s_clock += (uint64_t)(ms * 1e6);
    nv2a_perf_phase(was);
}

static void sample(int part, int n)
{
    int was = nv2a_perf_part(part), phase = nv2a_perf_phase(NV2A_PERF_WORK);

    while (n--)
        nv2a_perf_sample();
    nv2a_perf_phase(phase);
    nv2a_perf_part(was);
}

/* A frame made up, in milliseconds. */
static void frame(double title, double hold, double work, double gpu_wait, double once, double gpu)
{
    uint32_t id = nv2a_perf_frame_open();

    in_phase(NV2A_PERF_TITLE, title);
    in_phase(NV2A_PERF_HOLD, hold);
    sample(NV2A_PERF_COMMANDS, 4);
    sample(NV2A_PERF_DRAWS, 2);
    sample(NV2A_PERF_VERTICES, 1);
    sample(NV2A_PERF_TEXTURES, 1);
    in_phase(NV2A_PERF_WORK, work);
    in_phase(NV2A_PERF_GPU, gpu_wait);
    in_phase(NV2A_PERF_NEW_TEXTURES, once);
    in_phase(NV2A_PERF_PIPELINES, once * 2);
    nv2a_perf_gpu(id, gpu);
    nv2a_perf_frame();
    nv2a_late_beat();
}

/* A picture handed over, so long after the one before. */
static void sent(double ms)
{
    s_clock += (uint64_t)(ms * 1e6);
    nv2a_perf_sent();
}

/* With the numbers of now, which are kept half a second. */
static void panel_settled(void)
{
    LONG count;

    Sleep(nv2a_vk_panel_ms() * 6 / 5);          /* summed again since */
    count = s_seen_count;
    CHECK(seen_after(count, 900));
    count = s_seen_count;
    CHECK(seen_after(count, 900));
}

/* What the graphs say of made-up frames. The plot is 4.5 lines of 14 pixels high
 * and 24 wide: 63 and 336. 16.67 ms is what the frames take; the scale is two of
 * it. */
static void test_panel_graphs(void)
{
    static const uint32_t blue = 0x3987E5u, orange = 0xD95926u, aqua = 0x199E70u;
    static const uint32_t yellow = 0xC98500u, green = 0x4CC23Au;
    uint32_t x0, y0, x1, y1, bx0, by0, bx1, by1;
    uint32_t level, top, low, blue_at;
    unsigned n, columns;
    int i;

    nv2a_vk_panel_set(NV2A_VK_PANEL_OFF);
    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF000000u | GROUND);
    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, GW, GH, SWP_NOACTIVATE | SWP_NOZORDER);
    for (i = 0; i < 200 && s_seen_w != GW; i++)
        Sleep(5);
    flip();
    nv2a_vk_wait();
    nv2a_perf_phase(NV2A_PERF_WORK);
    CHECK(s_seen_w == GW && s_seen_h == GH && count_of(GROUND) == GW * GH);
    CHECK(nv2a_perf_frame_open() == 0);

    nv2a_vk_panel_set(NV2A_VK_PANEL_LINE);
    nv2a_perf_frame();
    CHECK(nv2a_perf_frame_open() != 0);         /* the panel turns the timing on */
    for (i = 0; i < 400; i++)
        frame(2, 2, 8, 2, 0, 5);                /* 14 ms */
    panel_settled();
    panel_box(&x0, &y0, &x1, &y1);
    CHECK(x1 < GW - 1 && x1 > GW - 40 && y0 < 40 && y1 - y0 < 60);  /* at the top right */
    CHECK(count_of(blue) == 0 && count_of(orange) == 0);

    nv2a_vk_panel_set(NV2A_VK_PANEL_GRAPH);
    nv2a_perf_frame();
    for (i = 0; i < 400; i++)
        frame(2, 2, 8, 4.6667, 0, 5);
    panel_settled();
    panel_box(&bx0, &by0, &bx1, &by1);
    CHECK(by1 - by0 > 100 && by1 - by0 < 220);
    n = count_of(blue);                         /* the names' squares only */
    CHECK(n > 20 && n < 100 && count_of(orange) == n && count_of(green) == 0);

    /* Everything, on the scale of two frames: the renderer's 8.6 ms and the GPU's 5
     * as lines, no frame late, and the stalls under it. */
    nv2a_vk_panel_set(NV2A_VK_PANEL_FULL);
    for (i = 0; i < 400; i++)
        frame(3, 4, 8, 1.6667, 0, 5);
    panel_settled();
    panel_box(&x0, &y0, &x1, &y1);
    CHECK(x0 == bx0 && y0 == by0 && x1 == bx1 && y1 > by1 + 180 && y1 < GH);
    line_rows(BLUE, x1 - 250, x1 - 60, y0 + 134, y0 + 204, &top, &low);
    CHECK(low >= top && low - top <= 2);
    blue_at = (top + low) / 2;
    line_rows(ORANGE, x1 - 250, x1 - 60, y0 + 134, y0 + 204, &top, &low);
    CHECK(low >= top && low - top <= 2);
    CHECK((top + low) / 2 - blue_at >= 4 && (top + low) / 2 - blue_at <= 7);    /* 63 * 3 / 33.33 */
    CHECK(tallest(yellow, &columns, y0 + 259, y0 + 331) == 0);
    CHECK(tallest(green, &columns, y0 + 259, y0 + 331) == 0);
    CHECK(y1 - y0 > 420 && y1 < GH);
    n = tallest(ORANGE_BAR, &columns, y1 - 113, y1 - 45);
    CHECK(n >= 12 && n <= 13 && columns > 300);     /* the wait: 63 * 1.6667 / 8.3333 */
    for (i = 0; i < 100; i++) {                     /* work is no stall */
        in_phase(NV2A_PERF_CHECKS, 1);
        frame(3, 4, 7, 1.6667, 0, 5);
    }
    panel_settled();
    n = tallest(ORANGE_BAR, &columns, y1 - 113, y1 - 45);
    CHECK(n >= 12 && n <= 13);
    CHECK(tallest(AQUA_BAR, &columns, y1 - 113, y1 - 45) == 0);
    for (i = 0; i < 300; i++)
        frame(3, 4, 8, 1.6667, 0, 5);
    panel_settled();

    /* One frame that made things, and one that copied: a bar each, as high as it was
     * late, both in the colour of loading, and the renderer over the line. */
    for (i = 0; i < 100; i++) {
        if (i == 35)
            in_phase(NV2A_PERF_BACK, 16);
        frame(3, 4, 8, 1.6667, i == 20 ? 4 : 0, 5);
    }
    panel_settled();
    n = tallest(yellow, &columns, y0 + 259, y0 + 331);
    CHECK(n >= 29 && n <= 31 && columns == 3);  /* 63 * 16 / 33.33 */
    n = tallest(green, &columns, y1 - 113, y1 - 45);
    CHECK(n >= 62 && n <= 64);                  /* the copy, higher than the scale */
    line_rows(BLUE, x1 - 250, x1 - 60, y0 + 134, y0 + 204, &top, &low);
    CHECK(blue_at - top >= 29 && blue_at - top <= 32);  /* 63 * 16 / 33.33, no higher */

    /* The line of the pictures handed over: level at half the height while they come
     * evenly, to the top for one later than the scale, down for one sent again. The
     * presenter's own, of the pictures looked at here, are the last few columns. */
    nv2a_vk_panel_set(NV2A_VK_PANEL_GRAPH);
    for (i = 0; i < 400; i++)
        sent(16.6667);
    panel_settled();
    line_rows(AQUA, x1 - 250, x1 - 60, y0 + 46, y0 + 114, &top, &low);
    CHECK(low >= top && low - top <= 2);
    level = (top + low) / 2;
    for (i = 0; i < 400; i++)
        sent(i == 300 ? 70.0 : 16.6667);
    panel_settled();
    line_rows(AQUA, x1 - 250, x1 - 60, y0 + 46, y0 + 114, &top, &low);
    CHECK(level - top >= 29 && level - top <= 33 && low <= level + 1);
    for (i = 0; i < 400; i++)
        sent(i == 300 ? 1.0 : i == 301 ? 15.6667 : 16.6667);
    panel_settled();
    line_rows(AQUA, x1 - 250, x1 - 60, y0 + 46, y0 + 114, &top, &low);
    CHECK(low - level >= 27 && low - level <= 32 && top + 1 >= level);

    nv2a_vk_panel_set(NV2A_VK_PANEL_OFF);
    flip();
    nv2a_vk_wait();
    CHECK(count_of(GROUND) == GW * GH && nv2a_perf_frame_open() == 0);
    nv2a_perf_phase(NV2A_PERF_TITLE);
    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, 400, 600, SWP_NOACTIVATE | SWP_NOZORDER);
    for (i = 0; i < 200 && s_seen_w != 400; i++)
        Sleep(5);
}

/* The performance panel, drawn over what the window gets: 400x600 here, so
 * the picture is the rows from 150 on. */
static void test_panel(void)
{
    Nv2aVkPresentStats was;
    unsigned i, line, graph;
    LONG count;

    main_surface();
    clear(0xFF665544u);
    flip();
    nv2a_vk_wait();
    CHECK(nv2a_vk_panel_mode() == NV2A_VK_PANEL_OFF && drawn(0, 0, 400, 150) == 0);
    count = s_seen_count;
    CHECK(!seen_after(count, 700));             /* nothing new, nothing drawn */

    flip();
    nv2a_vk_wait();
    was = shown_stats();
    count = s_seen_count;
    CHECK(s_on_key(VK_F10));                    /* at once, with no new picture */
    CHECK(seen_after(count, 300));
    line = drawn(0, 0, 400, 150);
    CHECK(line > 100 && drawn(0, 60, 400, 150) == 0 && at(200, 160) == 0x665544);
    CHECK(redrawn_since(was.redrawn) && shown_stats().shown == was.shown);
    count = s_seen_count;
    CHECK(seen_after(count, 900));              /* and from time to time */

    nv2a_vk_panel_next();
    for (i = 0; i < 3; i++)                     /* not "measuring" any more */
        flip();
    nv2a_vk_wait();
    for (i = 0; i < 12; i++) {                  /* all the images, the commands */
        clear(0xFF665544u);
        flip();
        nv2a_vk_wait();
        graph = drawn(0, 0, 400, 150);
        CHECK(graph > 4 * line && drawn(0, 0, 40, 150) == 0 && drawn(393, 0, 400, 150) == 0);
        CHECK(at(20, 160) == 0x665544 && s_seen_w == 400);
    }
    count = s_seen_count;
    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, 800, 480, SWP_NOACTIVATE | SWP_NOZORDER);
    for (i = 0; i < 200 && s_seen_w != 800; i++)
        Sleep(5);
    CHECK(seen_after(count, 300) && s_seen_w == 800 && s_seen_h == 480);
    CHECK(drawn(720, 60, 790, 120) > 1000 && drawn(0, 0, 80, 480) == 0 && at(82, 10) == 0x665544);

    nv2a_vk_panel_next();                       /* all graphs, then none */
    nv2a_vk_panel_next();
    CHECK(nv2a_vk_panel_mode() == NV2A_VK_PANEL_OFF);
    clear(0xFF665544u);
    flip();
    nv2a_vk_wait();
    CHECK(drawn(720, 0, 800, 480) == 0 && at(700, 20) == 0x665544);
    nv2a_vk_panel_next();                       /* on when the output is stopped */
}

/* Each event in pictures of its own, as the menu sees them (none once it is shut). */
static void menu_pictures(void)
{
    LONG until = s_seen_count + 2;
    unsigned i;

    for (i = 0; i < 400 && s_seen_count < until && nv2a_vk_menu_open(); i++)
        Sleep(5);
}

static void press(unsigned key)
{
    s_on_input(WM_KEYDOWN, key, 0);
    menu_pictures();
    s_on_input(WM_KEYUP, key, 0);
    menu_pictures();
}

#define PAD_A    0x001u
#define PAD_B    0x002u
#define PAD_Y    0x008u
#define PAD_START (XBOX_GAMEPAD_START << 8)
#define PAD_LB   0x010u
#define PAD_RB   0x020u
#define PAD_LEFT  (XBOX_GAMEPAD_DPAD_LEFT << 8)
#define PAD_RIGHT (XBOX_GAMEPAD_DPAD_RIGHT << 8)
#define PAD_DOWN (XBOX_GAMEPAD_DPAD_DOWN << 8)

static void press_pad(unsigned button)
{
    s_pad = button;
    menu_pictures();
    s_pad = 0;
    menu_pictures();
}

static void click(int x, int y)
{
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
    menu_pictures();
    s_on_input(WM_LBUTTONDOWN, 0, MAKELPARAM(x, y));
    menu_pictures();
    s_on_input(WM_LBUTTONUP, 0, MAKELPARAM(x, y));
    menu_pictures();
}

/* The settings, a sheet to x 486 of 800: a line of tabs, then rows 30 apart from y 54 in
 * three groups with a gap of 15 before each but the first: fullscreen, widescreen,
 * vsync; internal resolution (R_SCALE), antialiasing, edge smoothing (no cut-out edges
 * here); anisotropic filtering. Advanced's (ADV()) are aspect, overscan crop, scaling to
 * the window, upscaled textures, edge bleeding, a gap, the performance panel. Each value is between two arrows (LEFT_AT, RIGHT_AT).
 * Below them what a row is for, then the buttons: defaults, on Advanced the developer
 * options, and Quit game. */
#define ROW(n)  (54 + 30 * (n))
#define AT(n)   (ROW(n) + 15 * (((n) >= 3) + ((n) >= 6)))
#define ADV(n)  (ROW(n) + 15 * ((n) >= 5))
#define ROWS     7
#define NAME_AT  26
#define LEFT_AT  243
#define RIGHT_AT 464
#define DEFAULTS_AT  85
#define DEVELOPER_AT 243
#define BUTTONS_Y    672
#define R_FULLSCREEN 0
#define R_VSYNC  2
#define R_SCALE  3
#define R_SMOOTH 5
#define A_ASPECT 0
#define A_OVERSCAN 1
#define A_FILTER 2
#define A_UPSCALE 3
#define A_PANEL  5
#define F1_FRAMES 215                   /* the developer options' last tab, its rows */
#define F1_ROW(n) (122 + 31 * (n))
static void click_basic(void) { click(74, 15); }
static void click_advanced(void) { click(156, 15); }
/* Basic's first row, for the pad. */
static void first_row(void)
{
    press_pad(PAD_RB);
    press_pad(PAD_LB);
}
/* Its internal resolution, for the pad. */
static void scale_row(void)
{
    int i;

    first_row();
    for (i = 0; i < R_SCALE; i++)
        press_pad(PAD_DOWN);
}

/* Pixels in this part unlike the colour at (bx, by). */
static unsigned unlike(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t bx, uint32_t by)
{
    uint32_t bg = at(bx, by), x, y;
    unsigned n = 0;

    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++)
            n += at(x, y) != bg;
    return n;
}

/* Of what says how the menu is opened, at the bottom. */
static unsigned hint(void) { return unlike(250, 380, 550, 460, 120, 300); }

static void test_hint(void)
{
    /* No file, none: a key was pressed before this. */
    Sleep(100);
    CHECK(hint() == 0);
    /* The keyboard's, until the menu is open; the pad's still comes, once used. */
    ini_write("menu_opened=no\n");
    nv2a_vk_settings_load_from(s_ini);
    WAIT_FOR(hint() > 300);
    CHECK(hint() > 300);
    CHECK(s_on_key(VK_ESCAPE) && s_on_key(VK_ESCAPE) && ini_is("menu_opened=key\n"));
    WAIT_FOR(hint() == 0);
    CHECK(hint() == 0);
    s_pad_used = 1;
    WAIT_FOR(hint() > 300);
    CHECK(hint() > 300);
    nv2a_vk_menu_by_pad();
    CHECK(s_on_key(VK_ESCAPE) && s_on_key(VK_ESCAPE) && ini_is("menu_opened=pad\n"));
    WAIT_FOR(hint() == 0);
    CHECK(hint() == 0);
    CHECK(s_on_key(VK_ESCAPE) && s_on_key(VK_ESCAPE) && ini_is("menu_opened=pad\n"));

    /* Without the focus, a button pressed. */
    s_focused = 0;
    s_pad_ignored = 1;
    WAIT_FOR(hint() > 300);
    CHECK(hint() > 300);
    s_pad_ignored = 0;
    WAIT_FOR(hint() == 0);
    CHECK(hint() == 0);
    s_focused = 1;
    nv2a_vk_settings_load_from(NULL);
    remove(s_ini);
}

/* The menu: opened, worked by the keyboard and the mouse, closed. */
static void test_menu(void)
{
    unsigned i, n;
    LONG count;

    nv2a_vk_panel_set(NV2A_VK_PANEL_OFF);
    nv2a_vk_settings_load_from(NULL);
    clear(0xFF665544u);
    flip();
    nv2a_vk_wait();
    CHECK(s_on_input && !s_on_input(WM_KEYDOWN, VK_RETURN, 0) && !s_on_input(WM_MOUSEMOVE, 0, 0));
    CHECK(drawn(0, 100, 800, 400) == 0 && s_keys_cleared == 0);
    CHECK(s_pad_menu != NULL);
    CHECK(s_on_key(VK_ESCAPE) && s_input_overlay == 1 && s_keys_cleared == 1);
    WAIT_FOR(drawn(0, 100, 800, 400) > 10000); /* with no new picture */
    n = drawn(0, 100, 800, 400);
    CHECK(n > 10000 && nv2a_vk_panel_mode() == NV2A_VK_PANEL_OFF);
    CHECK(s_on_input(WM_KEYDOWN, 'W', 0) && s_on_input(WM_KEYUP, 'W', 0));
    CHECK(!s_on_input(WM_SYSKEYDOWN, VK_F4, 0) && !s_on_input(WM_CLOSE, 0, 0));
    CHECK(!s_on_input(WM_KILLFOCUS, 0, 0));
    s_focused = 0;
    for (i = 0; i < 4; i++) {                   /* under new ones too */
        flip();
        nv2a_vk_wait();
        CHECK(drawn(0, 100, 800, 400) > 10000);
    }

    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, 800, 720, SWP_NOACTIVATE | SWP_NOZORDER);
    WAIT_FOR(s_seen_h == 720);
    CHECK(s_seen_h == 720);

    /* Basic's first row (fullscreen) by the keyboard, at once. A pad is the menu's only
     * with the focus (lost above): it moves nothing on here. */
    CHECK(nv2a_vk_scale_is() == 1 && s_full == 0);
    press(VK_RETURN);
    CHECK(s_full == 1 && s_pad_shut > 0);
    press_pad(PAD_A);
    press_pad(PAD_RIGHT);
    CHECK(s_full == 1);
    press(VK_LEFT);
    CHECK(s_full == 0);

    /* The internal resolution waits until it is left alone; A goes round, past 5 to 1. */
    s_focused = 1;
    nv2a_vk_scale(2);
    scale_row();
    press_pad(PAD_A);
    CHECK(nv2a_vk_scale_is() == 2);
    WAIT_FOR(nv2a_vk_scale_is() == 3);
    CHECK(nv2a_vk_scale_is() == 3);
    press_pad(PAD_A);
    press_pad(PAD_A);
    press_pad(PAD_A);
    CHECK(nv2a_vk_scale_is() == 3);
    WAIT_FOR(nv2a_vk_scale_is() == 1);
    CHECK(nv2a_vk_scale_is() == 1);

    /* Left and right on the row, on a pad and on the keyboard, to its ends. Another
     * row, another tab and shutting the menu do not wait. */
    for (i = 0; i < NV2A_VK_SCALES; i++)
        press_pad(PAD_RIGHT);
    press_pad(PAD_RB);
    CHECK(nv2a_vk_scale_is() == NV2A_VK_SCALES);
    press_pad(PAD_LB);
    scale_row();
    for (i = 0; i < NV2A_VK_SCALES; i++)
        press(VK_LEFT);
    press(VK_RIGHT);
    CHECK(s_on_key(VK_ESCAPE) && nv2a_vk_scale_is() == 2);
    CHECK(s_on_key(VK_ESCAPE) && s_input_overlay == 1);
    menu_pictures();

    /* The bumpers and Q and E: the next tab, on its first row; back; round the ends. */
    CHECK(nv2a_vk_present_filter_is() == 0);
    press_pad(PAD_RB);
    for (i = 0; i < A_FILTER; i++)
        press_pad(PAD_DOWN);
    press_pad(PAD_A);
    CHECK(nv2a_vk_present_filter_is() == 1 && nv2a_vk_scale_is() == 2);
    nv2a_vk_present_filter(0);
    press('Q');
    press('Q');
    press('E');
    press(VK_RETURN);
    CHECK(s_full == 1);
    press(VK_LEFT);
    CHECK(s_full == 0 && nv2a_vk_aspect_is() == NV2A_VK_ASPECT_AUTO);

    /* The buttons are below the rows. Defaults, at the left, asks, on Go back. */
    for (i = 0; i < ROWS; i++)
        press_pad(PAD_DOWN);
    press_pad(PAD_LEFT);
    press_pad(PAD_LEFT);
    press_pad(PAD_A);
    press_pad(PAD_A);
    CHECK(nv2a_vk_anisotropy_is() != 8 && nv2a_vk_menu_open());
    press_pad(PAD_A);
    press_pad(PAD_RIGHT);
    press_pad(PAD_A);
    CHECK(nv2a_vk_scale_is() == 2 && nv2a_vk_anisotropy_is() == 8 && s_full == 0
          && nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF && s_closed == 0);
    nv2a_vk_scale(2);
    nv2a_vk_anisotropy(1);
    nv2a_vk_present_smooth(NV2A_VK_SMOOTH_OFF);
    menu_pictures();

    /* Quit game, at the right, the same way; B is no too, and then shuts the menu.
     * Start does nothing. */
    press_pad(PAD_START);
    press_pad(PAD_RIGHT);
    press_pad(PAD_RIGHT);
    press_pad(PAD_A);
    press_pad(PAD_A);
    CHECK(s_closed == 0 && nv2a_vk_menu_open());
    press_pad(PAD_A);
    press_pad(PAD_B);
    CHECK(s_closed == 0 && nv2a_vk_menu_open());
    press_pad(PAD_A);
    press_pad(PAD_RIGHT);
    press_pad(PAD_A);
    WAIT_FOR(s_closed == 1);
    CHECK(s_closed == 1);
    press_pad(PAD_B);
    CHECK(!nv2a_vk_menu_open() && s_input_overlay == 0 && s_on_key(VK_ESCAPE));
    menu_pictures();

    /* The mouse: a row's name changes nothing, its arrows do; the tabs; the cross. */
    click(NAME_AT, AT(R_FULLSCREEN));
    CHECK(s_full == 0);
    click(RIGHT_AT, AT(R_FULLSCREEN));
    CHECK(s_full == 1);
    click(LEFT_AT, AT(R_SMOOTH));
    CHECK(nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF);
    click(RIGHT_AT, AT(R_SMOOTH));
    CHECK(nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_FXAA);
    nv2a_vk_present_smooth(NV2A_VK_SMOOTH_OFF);
    click_advanced();
    click(RIGHT_AT, ADV(A_ASPECT));
    CHECK(nv2a_vk_aspect_is() == NV2A_VK_ASPECT_4_3 && nv2a_vk_scale_is() == 2);
    CHECK(!nv2a_vk_texture_upscale_is());               /* off unless chosen */
    click(RIGHT_AT, ADV(A_UPSCALE));
    CHECK(!nv2a_vk_texture_upscale_is());               /* and gray: there are no files */
    nv2a_vk_texture_upscale(1);
    CHECK(drawn(500, 0, 800, 55) == 0);
    click(RIGHT_AT, ADV(A_PANEL));
    CHECK(nv2a_vk_panel_mode() == NV2A_VK_PANEL_LINE);
    WAIT_FOR(drawn(500, 0, 800, 55) > 1000);            /* beside the settings */
    CHECK(drawn(500, 0, 800, 55) > 1000);
    click(RIGHT_AT, ADV(A_OVERSCAN));
    click(RIGHT_AT, ADV(A_OVERSCAN));
    CHECK(nv2a_vk_present_overscan_is() == 2);          /* per mille: 0.2% */
    click(DEFAULTS_AT, BUTTONS_Y);
    press(VK_RIGHT);
    press(VK_RETURN);
    CHECK(nv2a_vk_aspect_is() == NV2A_VK_ASPECT_AUTO
          && nv2a_vk_panel_mode() == NV2A_VK_PANEL_OFF && nv2a_vk_present_overscan_is() == 0
          && !nv2a_vk_texture_upscale_is());
    click_basic();

    /* Held and moved it scrolls, and is no press on the row. */
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(RIGHT_AT, AT(R_SMOOTH)));
    s_on_input(WM_LBUTTONDOWN, 0, MAKELPARAM(RIGHT_AT, AT(R_SMOOTH)));
    menu_pictures();
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(RIGHT_AT, AT(R_SMOOTH) + 40));
    menu_pictures();
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(RIGHT_AT, AT(R_SMOOTH)));
    menu_pictures();
    s_on_input(WM_LBUTTONUP, 0, MAKELPARAM(RIGHT_AT, AT(R_SMOOTH)));
    menu_pictures();
    CHECK(nv2a_vk_present_smooth_is() == NV2A_VK_SMOOTH_OFF);

    /* What a row is for, below them all while the mouse is on it: vsync's. */
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(700, 600));
    menu_pictures();
    n = unlike(6, 520, 476, 645, 476, 500);
    s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(NAME_AT, AT(R_VSYNC)));
    menu_pictures();
    WAIT_FOR(unlike(6, 520, 476, 645, 476, 500) > n + 200);
    CHECK(unlike(6, 520, 476, 645, 476, 500) > n + 200);

    click(467, 15);
    CHECK(!nv2a_vk_menu_open() && s_on_key(VK_ESCAPE));
    menu_pictures();

    /* F1: the other menu, the developer options, in place of this one; F1 or Esc
     * shut it, and Esc opens the settings again. It has the mouse only. */
    CHECK(s_on_key(VK_F1) && nv2a_vk_menu_open() == NV2A_VK_MENU_DEBUG && s_input_overlay == 2);
    menu_pictures();
    CHECK(!s_on_input(WM_KEYDOWN, 'W', 0) && !s_on_input(WM_KEYUP, 'W', 0));  /* the title's */
    CHECK(s_on_input(WM_MOUSEMOVE, 0, MAKELPARAM(790, 470)));
    /* Its Frames tab: the frame rate override and frame capture, changed at once. */
    CHECK(nv2a_pb_flip_interval() == 0 && !nv2a_capture_on());
    click(F1_FRAMES, 91);
    click(570, F1_ROW(0));
    CHECK(nv2a_pb_flip_interval() == 1);
    click(250, F1_ROW(0));
    CHECK(nv2a_pb_flip_interval() == 0);
    click(570, F1_ROW(1) + 15);
    CHECK(nv2a_capture_on());
    click(250, F1_ROW(1) + 15);
    CHECK(!nv2a_capture_on() && !nv2a_late_recording());
    CHECK(s_on_key(VK_F1) && !nv2a_vk_menu_open() && s_input_overlay == 0);
    /* From the settings too, by the Advanced tab's button. */
    CHECK(s_on_key(VK_ESCAPE));
    menu_pictures();
    click_advanced();
    click(DEVELOPER_AT, BUTTONS_Y);
    CHECK(nv2a_vk_menu_open() == NV2A_VK_MENU_DEBUG && s_input_overlay == 2);
    CHECK(s_on_key(VK_ESCAPE) && !nv2a_vk_menu_open());
    CHECK(s_on_key(VK_F1) && s_on_key(VK_ESCAPE) && !nv2a_vk_menu_open());
    CHECK(s_on_key(VK_ESCAPE) && nv2a_vk_menu_open() == NV2A_VK_MENU_SETTINGS);
    menu_pictures();

    CHECK(s_on_key(VK_ESCAPE) && s_input_overlay == 0);
    CHECK(!s_on_input(WM_KEYDOWN, VK_ESCAPE, 0));
    WAIT_FOR(drawn(0, 100, 800, 400) == 0);
    CHECK(drawn(0, 100, 800, 400) == 0);
    for (i = 0; i < 20; i++) {                  /* the shut menu's last pictures out */
        count = s_seen_count;
        Sleep(100);
        if (s_seen_count == count)
            break;
    }
    count = s_seen_count;
    Sleep(200);
    CHECK(s_seen_count == count);               /* and is not drawn again */
    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, 800, 480, SWP_NOACTIVATE | SWP_NOZORDER);
    CHECK(s_on_key(VK_ESCAPE) && s_input_overlay == 1 && s_on_key(VK_ESCAPE)
          && s_input_overlay == 0);
    CHECK(s_on_key(VK_ESCAPE));                 /* open when the output is stopped */
    s_full = 0;
    nv2a_vk_scale(1);
    nv2a_vk_anisotropy(1);
    nv2a_vk_aspect(NV2A_VK_ASPECT_AUTO);
    nv2a_vk_present_filter(0);
    nv2a_vk_present_vsync(1);
    nv2a_vk_panel_set(NV2A_VK_PANEL_OFF);
    nv2a_vk_settings_load_from(NULL);
    s_on_key(VK_ESCAPE);
    flip();
    clear(0xFF665544u);                         /* at the scale from that flip on */
    flip();
    nv2a_vk_wait();
}
#endif

static int overlaid_after(unsigned n)
{
    unsigned i;

    for (i = 0; i < 200 && s_overlaid == n; i++)
        Sleep(5);
    for (i = 0; i < 200 && s_seen_count <= s_overlaid_seen; i++)
        Sleep(5);                               /* and that picture in the window */
    return s_overlaid != n;
}

/* The picture's edges in the window of 800x480, the whole of it one colour:
 * 4:3 has bars at its sides, 16:9 above and below. */
static int seen_as(uint32_t color)
{
    int side, top;

    nv2a_vk_wait();
    side = at(40, 240) == color;
    top = at(400, 5) == color;
    CHECK(at(400, 240) == color && at(90, 20) == color && side != top);
    return side ? NV2A_VK_ASPECT_16_9 : NV2A_VK_ASPECT_4_3;
}

static void test_aspect(void)
{
    uint32_t i;

    s_wide = 0;
    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF102030u);
    flip();
    CHECK(nv2a_vk_aspect_is() == NV2A_VK_ASPECT_AUTO && seen_as(0x102030) == NV2A_VK_ASPECT_4_3);
    s_wide = 1;
    clear(0xFF102030u);
    rect(0, 0, 640, 480, 0xFF203040u);
    flip();
    CHECK(seen_as(0x203040) == NV2A_VK_ASPECT_16_9);
    /* Asked for at any time, the same picture again. */
    for (i = 1; i < NV2A_VK_ASPECTS; i++) {
        unsigned n = s_seen_count, t;

        nv2a_vk_aspect((Nv2aVkAspect)i);
        for (t = 0; t < 400 && s_seen_count == n; t++)
            Sleep(5);
        CHECK(s_seen_count > n && seen_as(0x203040) == (int)i);
    }
    nv2a_vk_aspect(NV2A_VK_ASPECTS);
    CHECK(nv2a_vk_aspect_is() == NV2A_VK_ASPECT_16_9);
    /* And another vsync and filter. */
    for (i = 1; i < 8; i++) {
        unsigned n = s_seen_count, t;
        unsigned chains = shown_stats().chains;

        if (i & 1)
            nv2a_vk_present_filter(i >> 1 & 1);
        else
            nv2a_vk_present_vsync(!nv2a_vk_present_vsync_is());
        for (t = 0; t < 400 && s_seen_count == n; t++)
            Sleep(5);
        CHECK(i == 1 || (s_seen_count > n && seen_as(0x203040) == NV2A_VK_ASPECT_16_9));
        CHECK(shown_stats().chains == chains + !(i & 1));
    }
    nv2a_vk_present_vsync(1);
    nv2a_vk_present_filter(0);
    nv2a_vk_aspect(NV2A_VK_ASPECT_AUTO);

    s_wide = 0;
}

/* The display palette: each channel looked up in its own column once a title
 * writes one, and an identity one changes nothing. */
static void test_palette(void)
{
    unsigned i;

    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF806040u);
    flip();
    nv2a_vk_wait();
    CHECK(at(80 + 100, 100) == 0x806040);
    for (i = 0; i < 256; i++) {
        s_palette[i * 3] = (uint8_t)(255 - i);
        s_palette[i * 3 + 1] = (uint8_t)(i / 2);
        s_palette[i * 3 + 2] = 0x11;
    }
    s_palette_written = 256;
    flip();
    nv2a_vk_wait();
    CHECK(at(80 + 100, 100) == 0x7F3011 && at(40, 100) == 0);
    for (i = 0; i < 256 * 3; i++)
        s_palette[i] = (uint8_t)(i / 3);
    s_palette_written = 512;
    flip();
    nv2a_vk_wait();
    CHECK(at(80 + 100, 100) == 0x806040);
    s_palette_written = 0;
}

/* A line two columns a row less than upright, white on black, so a staircase:
 * how many pixels of a part of it in the window are neither. 640x480, so pixels
 * are the picture's; the aspect's bars are 80 wide. */
static unsigned greys(void)
{
    unsigned n = 0;
    int x, y;

    nv2a_vk_wait();
    for (y = 150; y < 300; y++)
        for (x = 200; x < 400; x++) {
            uint32_t c = at(80 + x, y) & 255;

            n += c > 16 && c < 239;
        }
    return n;
}

/* Edge smoothing (nv2a_vk_smooth.c): greys along a staircase, flat parts as they
 * were, and asked for at any time, the same picture again. */
static void test_smooth(void)
{
    static const int order[] = { NV2A_VK_SMOOTH_FXAA, NV2A_VK_SMOOTH_SMAA, NV2A_VK_SMOOTH_OFF };
    unsigned i, n, t, found;

    s_wide = 0;
    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF000000u);
    for (i = 0; i < 120; i++)                   /* a step of one each four rows */
        rect(240.0f + i, i * 4.0f, 640, i * 4.0f + 4, 0xFFFFFFFFu);
    flip();
    CHECK(greys() == 0);
    for (i = 0; i < 3; i++) {
        n = s_seen_count;
        nv2a_vk_present_smooth(order[i]);
        for (t = 0; t < 400 && s_seen_count == n; t++)
            Sleep(5);
        CHECK(s_seen_count > n);
        found = greys();
        CHECK(order[i] == NV2A_VK_SMOOTH_OFF ? found == 0 : found >= 100 && found < 600);
        CHECK(at(80 + 200, 200) == 0 && at(80 + 390, 200) == 0xFFFFFF);
    }
    /* Through a display palette first, which makes both colours one: no edge. */
    memset(s_palette, 0x40, sizeof s_palette);
    s_palette_written = 256;
    nv2a_vk_present_smooth(NV2A_VK_SMOOTH_SMAA);
    flip();
    nv2a_vk_wait();
    CHECK(at(80 + 290, 200) == 0x404040 && at(80 + 291, 202) == 0x404040);
    s_palette_written = 0;
    nv2a_vk_present_smooth(NV2A_VK_SMOOTH_OFF);
}

/* The video overlay, over the picture, or over nothing. 640x480, so pixels are
 * the picture's. */
static void test_overlay_first(void)
{
    s_over_color = 0xFF00C040u;
    s_overlay = 2;
    CHECK(overlaid_after(0));                   /* no picture yet */
    CHECK(s_under[0] == 0xFF000000u && s_under[100 * 640 + 100] == 0xFF000000u);
    CHECK(s_seen_w == 800 && at(80 + 100, 100) == 0x00C040 && at(80 + 400, 100) == 0);
    CHECK(at(80 + 100, 310) == 0);
    s_overlay = 3;
    CHECK(overlaid_after(1));
    CHECK(at(80 + 100, 100) == 0 && s_overlay == 0);
}

static void test_overlay(void)
{
    unsigned n, i;
    Nv2aVkPresentStats was;

    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF806040u);
    rect(0, 0, 40, 480, 0xFF102030u);           /* not the key */
    flip();
    nv2a_vk_wait();
    n = s_overlaid;
    Sleep(100);
    CHECK(s_overlaid == n && at(80 + 100, 100) == 0x806040);
    was = shown_stats();
    s_over_color = 0xFFC04000u;
    s_overlay = 2;
    CHECK(overlaid_after(n));                   /* with no new picture */
    CHECK(redrawn_since(was.redrawn));
    CHECK(s_under[100 * 640 + 100] == 0xFF806040u && s_under[100 * 640 + 39] == 0xFF102030u);
    CHECK(s_under[100 * 640 + 40] == 0xFF806040u && s_under[479 * 640 + 639] == 0xFF806040u);
    CHECK(at(80 + 100, 100) == 0xC04000 && at(80 + 20, 100) == 0x102030);
    CHECK(at(80 + 400, 100) == 0x806040 && at(80 + 100, 310) == 0x806040 && at(40, 100) == 0);
    for (i = 1; i <= 8; i++) {                  /* frames of both */
        s_over_color = 0xFFC04000u + i * 8;
        rect(320, 0, 640, 480, 0xFF000000u + i);
        flip();
        nv2a_vk_wait();
        CHECK(at(80 + 100, 100) == 0xC04000 + i * 8 && at(80 + 400, 100) == i);
    }
    n = s_overlaid;
    for (i = 0; i < 8; i++) {                   /* only the overlay's */
        s_over_color = 0xFF000040u + i;
        s_overlay = 2;
        CHECK(overlaid_after(n + i) && at(80 + 100, 100) == 0x40 + i && at(80 + 400, 100) == 8);
    }
    s_overlay = 3;                              /* stopped */
    n = s_overlaid;
    CHECK(overlaid_after(n) && s_overlay == 0 && at(80 + 100, 100) == 0x806040);
    rect(0, 0, 640, 480, 0xFF334455u);
    flip();
    nv2a_vk_wait();
    CHECK(s_overlaid == n + 1 && at(80 + 100, 100) == 0x334455);

    /* Of another format, and fewer rows than the window's. */
    s_overlay = 1;
    surface(SMALL_AT, 16, 16, 32, 0x0123);
    clear(0xFFFF0000u);
    flip();
    nv2a_vk_wait();
    CHECK((s_under[8 * 640 + 8] & 0xFFFFFFu) == 0xFF0000 && s_under[16 * 640 + 8] == 0xFF000000u);
    s_overlay = 0;
}


/* The window's surface as lost at one of the calls that can say so, until another is made. */
enum { LOST_NOT, LOST_AT_SIZE, LOST_AT_ACQUIRE, LOST_AT_PRESENT };
static volatile LONG s_lost, s_no_surface, s_surfaces;
static PFN_vkGetInstanceProcAddr s_instance_proc;
static PFN_vkGetDeviceProcAddr s_device_proc;
static PFN_vkCreateWin32SurfaceKHR s_surface_make;
static PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR s_surface_size;
static PFN_vkAcquireNextImageKHR s_acquire;
static PFN_vkQueuePresentKHR s_queue_present;

static VkResult VKAPI_PTR lose_make(VkInstance i, const VkWin32SurfaceCreateInfoKHR *ci,
                                    const VkAllocationCallbacks *a, VkSurfaceKHR *out)
{
    VkResult r;

    if (s_no_surface) {
        InterlockedDecrement(&s_no_surface);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    r = s_surface_make(i, ci, a, out);
    InterlockedExchange(&s_lost, LOST_NOT);
    InterlockedIncrement(&s_surfaces);
    return r;
}

static VkResult VKAPI_PTR lose_size(VkPhysicalDevice d, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c)
{
    return s_lost == LOST_AT_SIZE ? VK_ERROR_SURFACE_LOST_KHR : s_surface_size(d, s, c);
}

static VkResult VKAPI_PTR lose_acquire(VkDevice d, VkSwapchainKHR c, uint64_t ns, VkSemaphore s,
                                       VkFence f, uint32_t *i)
{
    return s_lost == LOST_AT_ACQUIRE ? VK_ERROR_SURFACE_LOST_KHR : s_acquire(d, c, ns, s, f, i);
}

static VkResult VKAPI_PTR lose_present(VkQueue q, const VkPresentInfoKHR *pi)
{
    VkResult r = s_queue_present(q, pi);        /* its semaphore is waited for either way */

    return s_lost == LOST_AT_PRESENT ? VK_ERROR_SURFACE_LOST_KHR : r;
}

#define LOSE(which, real, with) if (strcmp(name, #which) == 0) { \
    real = (PFN_##which)f; return (PFN_vkVoidFunction)with; }

static PFN_vkVoidFunction VKAPI_PTR lose_instance(VkInstance i, const char *name)
{
    PFN_vkVoidFunction f = s_instance_proc(i, name);

    LOSE(vkCreateWin32SurfaceKHR, s_surface_make, lose_make)
    LOSE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, s_surface_size, lose_size)
    return f;
}

static PFN_vkVoidFunction VKAPI_PTR lose_device(VkDevice d, const char *name)
{
    PFN_vkVoidFunction f = s_device_proc(d, name);

    LOSE(vkAcquireNextImageKHR, s_acquire, lose_acquire)
    LOSE(vkQueuePresentKHR, s_queue_present, lose_present)
    return f;
}

/* A lost surface is made again, and the pictures go on; the window is 400x600. */
static void test_surface_lost(void)
{
    LONG had, how, count;

    main_surface();
    for (how = LOST_AT_SIZE; how <= LOST_AT_PRESENT; how++) {
        had = s_surfaces;
        InterlockedExchange(&s_lost, how);
        rect(0, 0, 64, 32, 0xFF000000u | (uint32_t)how * 0x10);
        flip();
        nv2a_vk_wait();
        WAIT_FOR(s_surfaces == had + 1 && at(200, 160) == (uint32_t)how * 0x10);
        CHECK(s_surfaces == had + 1 && s_lost == LOST_NOT);
        CHECK(at(200, 160) == (uint32_t)how * 0x10);
    }
    /* No new one at first, and no new picture: the last again. */
    flip();                                     /* past the redraw of the one before */
    nv2a_vk_wait();
    had = s_surfaces;
    count = s_seen_count;
    InterlockedExchange(&s_no_surface, 5);
    InterlockedExchange(&s_lost, LOST_AT_SIZE);
    WAIT_FOR(s_seen_count > count);
    CHECK(s_surfaces == had + 1 && s_no_surface == 0 && s_seen_count > count);
    CHECK(at(200, 160) == LOST_AT_PRESENT * 0x10);
    rect(0, 0, 64, 32, 0xFF0000AAu);
    flip();
    nv2a_vk_wait();
    CHECK(at(200, 160) == 0xAA && s_surfaces == had + 1);
}

static void test_present(void)
{
    Nv2aVkPresentStats was;
    Nv2aPerfStats perf;
    Nv2aVkStats st;
    unsigned i, readbacks;
    LONG count;
    HWND window;

    fits(640, 480, 480, 480, 0, 0, 640, 480, 480);
    fits(1920, 1080, 480, 480, 240, 0, 1680, 1080, 480);
    fits(600, 800, 480, 480, 0, 175, 600, 625, 480);
    fits(640, 480, 448, 480, 0, 0, 640, 448, 448);      /* ends early */
    fits(640, 480, 512, 480, 0, 0, 640, 480, 480);      /* cut */
    fits(640, 480, 960, 960, 0, 0, 640, 480, 960);
    fits(1, 1, 480, 480, 0, 0, 1, 1, 480);
    test_aspects();
    test_settings();
    test_modes();
    test_old_vsync();

    /* Four thirds of the window's height, centred; the surface's 32 rows are
     * the first 32 of 480, its 64 columns all 640. */
    CHECK(s_external == 3);     /* ours from the start: never the title's memory */
    nv2a_vk_present_watch(seen, 1);
    test_overlay_first();
    s_seen_count = 0;
    setup();
    main_surface();
    clear(0xFF102030u);
    rect(8, 8, 16, 16, 0xFFFF8000u);
    flip();
    nv2a_vk_wait();
    CHECK(s_seen_count == 1 && s_seen_w == 800 && s_seen_h == 480);
    CHECK(s_external == 3);
    CHECK(at(82, 2) == 0x102030 && at(718, 29) == 0x102030);
    CHECK(at(170, 12) == 0xFF8000 && at(230, 12) == 0xFF8000 && at(255, 12) == 0x102030);
    CHECK(at(77, 2) == 0 && at(722, 2) == 0);           /* the bars, and below */
    CHECK(at(400, 34) == 0 && at(400, 470) == 0);
    CHECK(s_windowed == 0);

    /* What is shown is what the surface was then; nothing comes back. */
    nv2a_vk_stats(&st);
    readbacks = st.readbacks;
    for (i = 1; i <= 10; i++) {
        rect(0, 0, 64, 32, 0xFF000000u | i * 16);
        flip();
        rect(0, 0, 64, 32, 0xFFFFFFFFu);        /* the next frame's */
        nv2a_vk_wait();
        CHECK(at(400, 16) == i * 16);
    }
    nv2a_vk_stats(&st);
    CHECK(st.readbacks == readbacks && s_windowed == 0);

    /* All at once: the last stays, each was shown or passed over. */
    was = shown_stats();
    for (i = 1; i <= 100; i++) {
        rect(0, 0, 64, 32, 0xFF000000u | i);
        flip();
    }
    nv2a_vk_wait();
    CHECK(at(400, 16) == 100);
    CHECK(shown_stats().shown + shown_stats().passed_over
          == was.shown + was.passed_over + 100);

    /* R5G6B5, and a copy back at each flip. */
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    surface(SMALL_AT, 16, 16, 32, 0x0123);
    clear(0xFF000000u);
    rect(0, 0, 8, 16, 0xFFFF0000u);
    flip();
    nv2a_vk_wait();
    CHECK(at(200, 8) == 0xFF0000 && at(600, 8) == 0);
    main_surface();
    clear(0xFF00FF00u);
    flip();
    nv2a_vk_wait();
    CHECK(at(400, 16) == 0x00FF00 && pixel(5, 5) == 0xFF00FF00u);
    rect(0, 0, 64, 32, 0xFF00FFFFu);
    flip();
    memcpy(&i, s_mem + COLOR_AT, 4);            /* by the flip, not the wait */
    CHECK(i == 0xFF00FFFFu);
    nv2a_vk_copyback(NV2A_VK_COPYBACK_NEVER);

    /* The renderer's keys are Esc, F1, F7 and F10; each scale from one flip to the next. */
    CHECK(s_on_key);
    for (i = VK_F1 + 1; i <= VK_F1 + 11; i++)
        CHECK(i == VK_F7 || i == VK_F10 || !s_on_key(i));
    CHECK(!nv2a_vk_texture_upscale_is());               /* F7: on, and off again */
    CHECK(s_on_key(VK_F7) && nv2a_vk_texture_upscale_is());
    CHECK(s_on_key(VK_F7) && !nv2a_vk_texture_upscale_is());
    CHECK(nv2a_vk_anisotropy_is() == 1 && nv2a_vk_scale_is() == 1);
    for (i = 0; i <= NV2A_VK_SCALES; i++) {
        nv2a_vk_scale(((int)i + 2) % (NV2A_VK_SCALES + 1));
        rect(0, 0, 64, 32, 0xFF000000u | i);
        flip();
        nv2a_vk_wait();
    }
    CHECK(nv2a_vk_scale_is() == 1);
    CHECK(at(400, 16) == NV2A_VK_SCALES);

    /* Larger than the title's: what it draws is in the window so. */
    for (i = 4; i == 4 || i == 1; i -= 3) {     /* 4, then 1 */
        nv2a_vk_scale((int)i);
        flip();
        clear(0xFF000000u);
        rect(8, 8, 8.25f, 16, 0xFFFFFFFFu);
        flip();
        nv2a_vk_wait();
        CHECK((at(161, 12) > 0x800000) == (i == 4) && at(168, 12) == 0);
    }
    nv2a_vk_scale(1);
    flip();
    /* As large as the window: 800x480 and 4:3, so 1; 16:9, so 2. */
    CHECK(nv2a_vk_present_scale() == 1);
    s_wide = 1;
    nv2a_vk_scale(NV2A_VK_SCALE_FIT);
    for (i = 0; i < 40; i++) {
        clear(0xFF000000u);
        rect(8, 8, 8.4375f, 16, 0xFFFFFFFFu);
        flip();
        nv2a_vk_wait();
        if (i == 4)                             /* not at once */
            CHECK(nv2a_vk_present_scale() == 2 && at(103, 26) == 0);
    }
    CHECK(at(103, 26) > 0x800000 && at(112, 26) == 0);
    s_wide = 0;
    nv2a_vk_scale(1);
    flip();

    /* Twice as wide and high (AA): all of it. */
    surface(BIG_AT, 640, 480, 5120, 0x2128);
    clear(0xFF202020u);
    rect(320.5f, 240.5f, 640, 480, 0xFF0000FFu);
    flip();
    nv2a_vk_wait();
    CHECK(at(300, 200) == 0x202020 && at(500, 300) == 0x0000FF && at(715, 475) == 0x0000FF);
    s_overlay = 1;
    flip();
    nv2a_vk_wait();
    s_overlay = 0;
    CHECK(s_under[200 * 640 + 300] == 0xFF202020u && s_under[300 * 640 + 400] == 0xFF0000FFu);
    CHECK(s_under[300 * 640 + 319] == 0xFF202020u);     /* one of the colours, whole */
    CHECK(s_under[300 * 640 + 320] == 0xFF0000FFu || s_under[300 * 640 + 320] == 0xFF202020u);
    CHECK(at(80 + 100, 100) == (s_over_color & 0xFFFFFFu) && at(80 + 400, 300) == 0x0000FF);

    /* Its memory is the title's again: shown from there. */
    surface(BIG_AT, 640, 480, 2560, 0x0128);
    clear(0xFF202020u);
    rect(0, 0, 8, 8, 0xFFFFFFFFu);
    flip();
    nv2a_vk_wait();
    nv2a_pb_exec_memory_freed(GUEST(BIG_AT), 640 * 480 * 4);
    for (i = 0; i < 640 * 480; i++)
        ((uint32_t *)(void *)(s_mem + BIG_AT))[i] = i < 640 * 240 ? 0xFF112233u : 0xFF445566u;
    flip();
    nv2a_vk_wait();
    CHECK(at(400, 100) == 0x112233 && at(400, 400) == 0x445566);

    test_overlay();
    test_palette();
    test_smooth();
    test_aspect();

    /* The same picture again when the window's size changes. */
    main_surface();
    for (i = 0; i < 6; i++) {                   /* over all of the chain's images */
        clear(0xFF665544u);
        flip();
        nv2a_vk_wait();
        CHECK(at(400, 16) == 0x665544 && at(400, 400) == 0);
    }
    was = shown_stats();
    count = s_seen_count;
    SetWindowPos((HWND)s_window, NULL, AWAY, AWAY, 400, 600, SWP_NOACTIVATE | SWP_NOZORDER);
    for (i = 0; i < 200 && s_seen_count == count; i++)
        Sleep(5);
    CHECK(redrawn_since(was.redrawn) && shown_stats().chains > was.chains);
    CHECK(s_seen_w == 400 && s_seen_h == 600);
    CHECK(at(200, 160) == 0x665544 && at(200, 140) == 0 && at(200, 175) == 0);

    /* Minimised, flips go on; afterwards they show again. */
    was = shown_stats();
    ShowWindow((HWND)s_window, SW_SHOWMINNOACTIVE);
    for (i = 0; i < 20; i++) {
        rect(0, 0, 64, 32, 0xFF000000u | i);
        flip();
    }
    nv2a_vk_wait();
    ShowWindow((HWND)s_window, SW_SHOWNOACTIVATE);
    rect(0, 0, 64, 32, 0xFF0000AAu);
    flip();
    nv2a_vk_wait();
    WAIT_FOR(at(200, 160) == 0xAA);             /* shown again once it is back */
    CHECK(at(200, 160) == 0xAA);

    test_surface_lost();

#if defined(XBOXRECOMP_IMGUI)
    test_panel_graphs();
    test_panel();
    test_menu();
    test_hint();
#endif

    /* When each is shown is told. */
    nv2a_perf_set(0);
    flip();
    nv2a_vk_wait();
    nv2a_perf_set(1);
    for (i = 0; i < 12; i++) {
        flip();
        nv2a_vk_wait();
    }
    nv2a_perf_stats(1e9, &perf);
    CHECK(perf.frames == 11 && perf.shown.n == 10 && perf.skipped == 0);
    CHECK(perf.gpu_window > 0.0 && perf.gpu_window < perf.gpu);     /* what that took too */
    nv2a_perf_set(0);

    /* Its window closed, the title goes on. */
    CHECK(nv2a_vk_present_on() && s_external == 3);
#if defined(XBOXRECOMP_IMGUI)
    CHECK(s_on_key(VK_F1) && s_input_overlay == 2);
#endif
    window = (HWND)s_window;
    s_window = NULL;
    PostMessageA(window, WM_CLOSE, 0, 0);
    for (i = 0; i < 400 && nv2a_vk_present_on(); i++)
        Sleep(5);
    CHECK(!nv2a_vk_present_on() && s_input_overlay <= 0 && !s_on_input && !s_on_key
          && !s_pad_menu);
    count = s_seen_count;
    for (i = 0; i < 10; i++)
        flip();
    nv2a_vk_wait();
    Sleep(100);
    CHECK(s_seen_count == count && s_windowed == 0);
}

static int present_main(void)
{
    HANDLE opened = CreateEventA(NULL, TRUE, FALSE, NULL);

    _putenv_s("RECOMP_NV2A_VK_PIPELINE_CACHE", "0");
#if defined(XBOXRECOMP_IMGUI)
    _putenv_s("RECOMP_NV2A_VK_PANEL_MS", "20");    /* not 500: no waiting on it */
    _putenv_s("RECOMP_NV2A_VK_PANEL", "graph");
    nv2a_vk_settings_env();
    CHECK(nv2a_vk_panel_mode() == NV2A_VK_PANEL_GRAPH);
    nv2a_vk_panel_set(NV2A_VK_PANEL_OFF);
    _putenv_s("RECOMP_NV2A_VK_PANEL", "");
#endif
    if (!memory_init() || !nv2a_vk_init() || s_external != 3) {
        puts("no Vulkan window output here: skipped");
        return 77;
    }
    CHECK(!nv2a_vk_present_on() && s_external == 3);    /* no window yet, and ours */
    CHECK(!nv2a_vk_window_wait(0));                     /* nor is one asked for */
    _putenv_s("RECOMP_FB_WINDOW", "1");
    CHECK(nv2a_vk_window_wait(1) && !nv2a_vk_present_on());
    s_instance_proc = vkGetInstanceProcAddr;
    s_device_proc = vkGetDeviceProcAddr;
    vkGetInstanceProcAddr = lose_instance;
    vkGetDeviceProcAddr = lose_device;
    CloseHandle(CreateThread(NULL, 0, window_thread, opened, 0, NULL));
    WaitForSingleObject(opened, 5000);
    CHECK(GetForegroundWindow() != (HWND)s_window);
    /* The swap chain is made on a thread of its own once the window is open. */
    CHECK(!nv2a_vk_window_wait(5000) && nv2a_vk_present_on());
    _putenv_s("RECOMP_FB_WINDOW", "");
    test_present();
    if (!s_fail)
        puts("NV2A Vulkan window output: ok");
    return s_fail;
}
#endif

/* Asked for and not there: the process ends inside the call (CMakeLists.txt
 * hides the drivers and looks for the line it leaves). */
static int no_vulkan_main(void)
{
    if (!memory_init())
        return 2;
    nv2a_vk_init_from_env();
    puts("still running");
    return 0;
}

/* Flips, each after `frame`, until the quality asked for is drawn or for a minute. */
static int until_drawn(void (*frame)(void))
{
    int done, count, i, compiled = 0;

    for (i = 0; i < 6000; i++) {
        if (frame)
            frame();
        flip();
        compiled |= nv2a_vk_preparing(&done, &count) && count;
        if (nv2a_vk_quality_drawn())
            return compiled;
        Sleep(10);
    }
    CHECK(!"drawn within a minute");
    return compiled;
}

/* In depth, its alpha tested, then blended: states no other test leaves. */
static void next_scene(void)
{
    clear(0xFF000000u);
    method(0x030C, 1);
    method(0x0300, 1);
    method(0x033C, 0x204);
    method(0x0340, 0x21);
    rect(0, 0, 10, 10, 0x80FF8040u);
    method(0x0300, 0);
    method(0x0304, 1);
    method(0x0344, 0x302);
    method(0x0348, 0x303);
    rect(20, 0, 30, 10, 0x80FF8040u);
    method(0x0304, 0);
    method(0x030C, 0);
}

/* The same where several samples are kept (takes_samples()). */
static void next_scene_many(void)
{
    many_surface();
    depths(1);
    next_scene();
    depths(0);
}

/* Five states a few pixels large, then one as large as the surface: alpha tests.
 * `logic`: others, with the logic operation that copies. */
static void small_and_large(int with_small, uint32_t logic)
{
    static const uint32_t func[5] = { 0x201, 0x202, 0x203, 0x205, 0x206 };
    uint32_t i;

    main_surface();
    method(0x0300, 1);
    method(0x17BC, logic);
    method(0x17C0, 0x1503);
    method(0x0340, 0x21);
    for (i = 0; with_small && i < 5; i++) {
        method(0x033C, func[i]);
        rect((float)(4 * i), 0, (float)(4 * i + 2), 2, 0x80FF8040u);
    }
    method(0x033C, 0x207);
    rect(0, 0, W, H, 0x80FF8040u);
    method(0x17BC, 0);
    method(0x0300, 0);
}

/* Until no state's own pipeline is to come. */
static void settle(void)
{
    Nv2aVkStats st;
    int i;

    for (i = 0; i < 1000; i++) {
        flip();
        nv2a_vk_stats(&st);
        if (!st.specialized_due)
            return;
        Sleep(10);
    }
    CHECK(!"settled");
}

/* The state that covers the most is compiled first, though queued last, however long a
 * frame takes. */
static void test_large_first(uint32_t logic, DWORD frame_ms)
{
    Nv2aVkStats was, st;
    int i;

    flip();
    nv2a_vk_stats(&was);
    for (i = 0; i < 1000; i++) {
        small_and_large(1, logic);
        flip();
        nv2a_vk_stats(&st);
        if (st.specialized_pipelines != was.specialized_pipelines)
            break;
        Sleep(frame_ms);
    }
    CHECK(was.specialized_due == 0 && i < 1000);
    nv2a_vk_stats(&was);
    small_and_large(0, logic);
    nv2a_vk_stats(&st);
    CHECK(st.draws - was.draws == 1 && st.specialized_draws - was.specialized_draws == 1);
}

/* A title's run: the general pipelines are there before it starts; another quality is
 * drawn only once its own are there and the scene's, so that no draw waits for one; the
 * last one asked for wins. */
static int prepare_main(void)
{
    int done = 0, count = 0;
    Nv2aVkStats was, st;

    if (!memory_init())
        return 2;
    if (!nv2a_vk_init()) {
        puts("no Vulkan 1.3 device: skipped");
        return 77;
    }
    nv2a_vk_init_from_env();
    CHECK(!nv2a_vk_preparing(&done, &count) && count > 0 && done == count);
    setup();
    next_scene();
    flip();
    nv2a_vk_samples(8);                         /* changed again before it is there */
    flip();
    nv2a_vk_samples(2);
    CHECK(until_drawn(next_scene));
    nv2a_vk_shade_samples(1);
    nv2a_vk_stats(&was);
    CHECK(until_drawn(next_scene));
    nv2a_vk_stats(&st);
    CHECK(st.waits == was.waits);
    was = st;
    next_scene();                               /* the first frame with it */
    flip();
    nv2a_vk_stats(&st);
    CHECK(st.waits == was.waits && st.draws - was.draws == 2);
    CHECK(st.specialized_draws - was.specialized_draws == 2);
    nv2a_vk_shade_samples(0);                   /* there already */
    CHECK(!until_drawn(next_scene));
    nv2a_vk_samples(4);                         /* a state's own are for as many samples */
    until_drawn(next_scene_many);
    nv2a_vk_stats(&was);
    next_scene_many();
    flip();
    nv2a_vk_stats(&st);
    CHECK(st.specialized_pipelines + st.specialized_due
          == was.specialized_pipelines + was.specialized_due);
    CHECK(st.specialized_draws - was.specialized_draws == 2);
    if (nv2a_vk_pipelines_by_pixels()) {
        test_large_first(0, 5);
        settle();
        test_large_first(1, 120);
    }
    if (!s_fail)
        puts("NV2A Vulkan pipelines compiled ahead: ok");
    return s_fail;
}

/* The window closed while pipelines are compiled: what is ready is in the file, and
 * nothing is written again for nothing. */
static int quit_main(void)
{
    const char *path = nv2a_vk_pipeline_cache_path();
    Nv2aVkStats st;
    FILE *f;
    int i;

    remove(path);
    if (!memory_init())
        return 2;
    if (!nv2a_vk_init()) {
        puts("no Vulkan 1.3 device: skipped");
        return 77;
    }
    nv2a_vk_init_from_env();
    setup();
    for (i = 0; i < 1000; i++) {
        small_and_large(1, 0);
        flip();
        nv2a_vk_stats(&st);
        if (st.specialized_pipelines)
            break;
        Sleep(5);
    }
    CHECK(i < 1000);
    recomp_exit_hook_run("window");
    f = fopen(path, "rb");
    CHECK(f != NULL);
    if (f)
        fclose(f);
    settle();
    recomp_exit_hook_run("window");
    CHECK(remove(path) == 0);
    recomp_exit_hook_run("window");
    f = fopen(path, "rb");
    CHECK(f == NULL);
    if (f)
        fclose(f);
    if (!s_fail)
        puts("NV2A Vulkan pipelines saved on quitting: ok");
    return s_fail;
}

/* Every test's draws with the pipelines that read the state only: one with the same
 * shaders was compiled before the start, whatever is drawn. The pictures are other
 * tests' business. */
static int listed_main(void)
{
    Nv2aVkStats st;

    if (!memory_init())
        return 2;
    if (!nv2a_vk_init()) {
        puts("no Vulkan 1.3 device: skipped");
        return 77;
    }
    nv2a_vk_init_from_env();
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    test_all();
    nv2a_vk_stats(&st);
    s_fail = 0;
    CHECK(st.draws > 300 && st.waits_unlike == 0);
    if (!s_fail)
        puts("NV2A Vulkan pipelines listed: ok");
    return s_fail;
}

static void variable(const char *name, const char *value)
{
#if defined(_WIN32)
    _putenv_s(name, value);                     /* "" removes it */
#else
    if (*value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

/* A folder for the larger textures, this run's own; or its end. */
static const char *upscaled_folder(int make)
{
    static char path[64];

#if defined(_WIN32)
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.upscaled", (unsigned long)GetCurrentProcessId());
#else
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.upscaled", (unsigned long)getpid());
#endif
    variable("RECOMP_NV2A_VK_UPSCALED", make ? path : "");
    if (!make)
#if defined(_WIN32)
        RemoveDirectoryA(path);
#else
        rmdir(path);
#endif
    return path;
}

static const char *upscaled_path(uint64_t id)
{
    static char path[128];

    snprintf(path, sizeof path, "%s/%016llx.xup", upscaled_folder(1), (unsigned long long)id);
    return path;
}

/* Its byte half way another. */
static void damaged(const char *path)
{
    FILE *f = fopen(path, "r+b");
    long half;
    int was;

    CHECK(f != NULL);
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    half = ftell(f) / 2;
    fseek(f, half, SEEK_SET);
    was = fgetc(f);
    fseek(f, half, SEEK_SET);
    fputc(was ^ 1, f);
    fclose(f);
}

/* The larger textures' files: the same texels again, or nothing. */
static void test_upscaled_file(void)
{
    const size_t bytes = nv2a_vk_upscaled_bytes(64, 32, 7);
    Nv2aVkUpscaled k = { 0, 64, 32, 7, 16, 0 }, other;
    uint8_t *was = (uint8_t *)malloc(bytes + 16), *got = (uint8_t *)malloc(bytes + 32);
    uint32_t seed = 1, kind, n;
    uint8_t named[128];
    char path[160];
    size_t i;
    FILE *f;

    /* A name is for good: with another for the same texture, everyone's files are lost. */
    for (i = 0; i < 128; i++)
        named[i] = (uint8_t)(i * 7);
    CHECK(nv2a_vk_upscaled_id(nv2a_vk_hash(named, 128), 0x0C, 1, 16, 16)
          == 0x6514FDE59010B8E4ull);

    CHECK(was && got && bytes == (64 * 32 + 32 * 16 + 16 * 8 + 8 * 4 + 4 * 2 + 2 + 1) * 4);
    if (!was || !got)
        return;
    upscaled_folder(1);
    CHECK(nv2a_vk_upscaled_open() == 0);        /* not even a folder */
    CHECK(set_open(7) == NULL && nv2a_vk_upscaled_open() == 0 && !nv2a_vk_upscaled_has(1));
    for (kind = 0; kind < 6; kind++) {          /* each way there is to pack a texel */
        for (i = 0; i < bytes; i++) {
            const uint32_t texel = (uint32_t)i / 4, part = (uint32_t)i % 4;

            seed = seed * 1103515245u + 12345u;
            was[16 + i] = (uint8_t)(kind == 0 ? 0
                        : kind == 1 ? (part == 3 ? 255 : 0)
                        : kind == 2 ? seed >> 16
                        : kind == 3 ? (part == 3 ? 255 : texel * (part + 1) / 3 + (seed >> 16 & 1))
                        : kind == 4 ? (part == 3 ? 255 : texel * 9 + (seed >> 16 & 7))
                                    : texel / 70 * 40 + part);
        }
        k.id = kind + 1;
        CHECK(set_write(&k, was + 16));
        memset(got, 0xEE, bytes + 32);
        k.ok = 0;
        nv2a_vk_upscaled_read(&k, got);
        CHECK(k.ok && memcmp(got + 16, was + 16, bytes) == 0);
        CHECK(got[15] == 0xEE && got[16 + bytes] == 0xEE);
    }
    snprintf(path, sizeof path, "%s.new", upscaled_path(0x63));         /* one cut off */
    f = fopen(path, "wb");
    CHECK(f != NULL);
    if (f)
        fclose(f);
    CHECK(set_total(6, 0));                     /* no texture either */
    CHECK(nv2a_vk_upscaled_open() == 6);
    remove(path);
    snprintf(path, sizeof path, "%s/set.txt", upscaled_folder(1));
    f = fopen(path, "r");
    CHECK(f && fscanf(f, "%u textures", &n) == 1 && n == 6);
    CHECK(f && fscanf(f, " version %x", &n) != 1);
    if (f)
        fclose(f);
    CHECK(set_total(6, 0xAB00000000000005ull)); /* all made */
    f = fopen(path, "r");
    if (f) {
        char line[2][40] = { "", "" };

        CHECK(fgets(line[0], 40, f) && fgets(line[1], 40, f));
        CHECK(strcmp(line[0], "6 textures\n") == 0);
        CHECK(strcmp(line[1], "version ab00000000000005\n") == 0);
        fclose(f);
    }
    remove(path);
    for (n = 1; n <= 6; n++)
        CHECK(nv2a_vk_upscaled_has(n));
    CHECK(!nv2a_vk_upscaled_has(7) && !nv2a_vk_upscaled_has(0x63));

    CHECK(set_has(&k));
    set_open(8);                                /* another maker: to be made again, */
    CHECK(!set_has(&k));
    nv2a_vk_upscaled_read(&k, got);             /* and as good as any to the renderer */
    CHECK(k.ok);
    set_open(7);
    other = k;
    other.width = 32;                           /* not its size */
    nv2a_vk_upscaled_read(&other, got);
    CHECK(!other.ok && !set_has(&other));
    other = k;
    other.id = 50;                              /* not there */
    nv2a_vk_upscaled_read(&other, got);
    CHECK(!other.ok && !set_has(&other));

    k.id = 3;
    damaged(upscaled_path(3));
    nv2a_vk_upscaled_read(&k, got);
    CHECK(!k.ok);
    CHECK(set_write(&k, was + 16));             /* over it */
    nv2a_vk_upscaled_read(&k, got);
    CHECK(k.ok);
    f = fopen(upscaled_path(3), "rb");          /* cut short */
    n = f ? (uint32_t)fread(got, 1, 100, f) : 0;
    if (f)
        fclose(f);
    f = fopen(upscaled_path(3), "wb");
    if (f) {
        fwrite(got, 1, n, f);
        fclose(f);
    }
    nv2a_vk_upscaled_read(&k, got);
    CHECK(!k.ok && !set_has(&k));

    for (n = 1; n <= 6; n++)
        remove(upscaled_path(n));
    upscaled_folder(0);
    variable("RECOMP_NV2A_VK_UPSCALED", "0");   /* none wanted */
    CHECK(nv2a_vk_upscaled_open() == 0 && set_open(7) != NULL);
    variable("RECOMP_NV2A_VK_UPSCALED", "");
    free(was);
    free(got);
}

/* 16 by 16, swizzled, of one colour; its name as the renderer has it. */
static uint64_t one_colour(uint32_t at, uint32_t color)
{
    uint32_t i;

    for (i = 0; i < 256; i++)
        memcpy(s_mem + at + 4 * i, &color, 4);
    return nv2a_vk_upscaled_id(nv2a_vk_hash(s_mem + at, 1024), 0x06, 1, 16, 16);
}

static void side_by_side(uint32_t n)
{
    uint32_t i;

    clear(0xFF000000u);
    pass(8);
    for (i = 0; i < n; i++) {
        bind_texture(TEX_AT + i * 0x1000u, 0x06, 4, 4);
        quad((float)(20 * i), 0, (float)(20 * i + 16), 16, 0, 1, 1);
    }
    flip();
}

/* Larger textures from their files, which are of other colours, to tell: a texture with a
 * file, one without and one with a damaged file; then a car's colours gone through, one
 * place in memory with other contents each frame. */
static void test_upscaled_drawn(void)
{
    static const uint32_t color[7] = { 0xFFFF0000u, 0xFF0000FFu, 0xFFFFFFFFu, 0xFFFFFF00u,
                                       0xFFFF00FFu, 0xFF00FFFFu, 0xFF808080u };
    static const uint32_t larger = 0xFF00FF00u;
    const size_t bytes = nv2a_vk_upscaled_bytes(32, 32, 2);
    uint8_t *texels = (uint8_t *)malloc(bytes);
    Nv2aVkUpscaled k = { 0, 32, 32, 2, 0, 0 };
    uint64_t id[7];
    uint32_t i, n;
    size_t j;

    CHECK(texels != NULL);
    if (!texels)
        return;
    for (j = 0; j < bytes; j++)
        texels[j] = j % 4 == 1 || j % 4 == 3 ? 255 : 0;         /* green */
    upscaled_folder(1);
    CHECK(set_open(7) == NULL);
    for (i = 0; i < 7; i++) {
        k.id = id[i] = one_colour(TEX_AT + (i < 3 ? i : 0) * 0x1000u, color[i]);
        if (i != 1)
            CHECK(set_write(&k, texels));
    }
    one_colour(TEX_AT, color[0]);
    damaged(upscaled_path(id[2]));

    side_by_side(3);
    CHECK(pixel(5, 5) == color[0]);             /* off: the title's own */
    nv2a_vk_texture_upscale(1);
    side_by_side(3);
    CHECK(pixel(5, 5) == color[0]);             /* on, but not read yet */
    CHECK(nv2a_vk_texture_upscale_can());
    for (n = 0; n < 2000 && pixel(5, 5) != larger; n++) {
        CHECK(pixel(5, 5) == color[0]);
        side_by_side(3);
        Sleep(1);
    }
    CHECK(pixel(5, 5) == larger && pixel(25, 5) == color[1] && pixel(45, 5) == color[2]);

    for (n = 0, i = 0; n < 2000 && i != 15; n++) {      /* round and round, until all are read */
        one_colour(TEX_AT, color[3 + n % 4]);
        side_by_side(1);
        CHECK(pixel(5, 5) == color[3 + n % 4] || pixel(5, 5) == larger);
        i |= (uint32_t)(pixel(5, 5) == larger) << n % 4;
        Sleep(1);
    }
    CHECK(i == 15);
    for (n = 0; n < 8; n++) {                   /* and now each from its first frame */
        one_colour(TEX_AT, color[3 + n % 4]);
        side_by_side(1);
        CHECK(pixel(5, 5) == larger);
    }
    nv2a_vk_texture_upscale(0);
    side_by_side(1);
    CHECK(pixel(5, 5) == color[6]);

    k.id = id[2];                               /* made again: seen when it is next on */
    one_colour(TEX_AT, color[2]);
    CHECK(set_write(&k, texels));
    nv2a_vk_texture_upscale(1);
    for (n = 0; n < 2000 && (!n || pixel(5, 5) != larger); n++) {
        side_by_side(1);
        Sleep(1);
    }
    CHECK(pixel(5, 5) == larger);
    nv2a_vk_texture_upscale(0);
    method(0x1E70, 0);
    pass(4);
    free(texels);
    for (i = 0; i < 7; i++)
        remove(upscaled_path(id[i]));
    upscaled_folder(0);
}

/* The same for a linear one, 40 by 20 in rows of 192 bytes, drawn whole: red on the title's left
 * half, blue on its right; green and white in the file, on both levels. Its coordinates are still texels. */
static void test_upscaled_linear(void)
{
    const size_t bytes = nv2a_vk_upscaled_bytes(80, 40, 2);
    uint32_t *texels = (uint32_t *)malloc(bytes);
    Nv2aVkUpscaled k = { 0, 80, 40, 2, 0, 0 };
    uint32_t i, x, y;

    CHECK(texels != NULL);
    if (!texels)
        return;
    memset(s_mem + TEX_AT, 0, 192 * 20);
    for (y = 0; y < 20; y++)
        for (x = 0; x < 40; x++) {
            const uint32_t color = x < 20 ? 0xFFFF0000u : 0xFF0000FFu;

            memcpy(s_mem + TEX_AT + y * 192 + 4 * x, &color, 4);
        }
    for (i = 0; i < bytes / 4; i++)
        texels[i] = (i < 80 * 40 ? i % 80 < 40 : i % 40 < 20) ? 0xFF00FF00u : 0xFFFFFFFFu;
    upscaled_folder(1);
    CHECK(set_open(7) == NULL);
    k.id = nv2a_vk_upscaled_id(nv2a_vk_hash(s_mem + TEX_AT, 192 * 20), 0x12, 1, 40, 20);
    CHECK(set_write(&k, (const uint8_t *)texels));
    for (i = 0; i < 2000 && (!i || pixel(5, 5) != 0xFF00FF00u); i++) {
        nv2a_vk_texture_upscale(i != 0);
        clear(0xFF000000u);
        pass(8);
        bind_linear(TEX_AT, 0x12, 40, 20, 192);
        quad(0, 0, 40, 20, 0, 40, 20);
        flip();
        CHECK(pixel(5, 5) == 0xFFFF0000u || pixel(5, 5) == 0xFF00FF00u);
        CHECK(pixel(30, 15) == (pixel(5, 5) == 0xFFFF0000u ? 0xFF0000FFu : 0xFFFFFFFFu));
        Sleep(1);
    }
    CHECK(pixel(5, 5) == 0xFF00FF00u && pixel(19, 19) == 0xFF00FF00u
          && pixel(20, 0) == 0xFFFFFFFFu && pixel(39, 19) == 0xFFFFFFFFu);
    nv2a_vk_texture_upscale(0);
    method(0x1E70, 0);
    pass(4);
    free(texels);
    remove(upscaled_path(k.id));
    upscaled_folder(0);
}

/* The pipelines' file: whole and this card's, or nothing. */
static void test_cache_file(void)
{
    char path[64];
    Nv2aVkPipelineCacheOf of = {
        0x10DE, 0x2206, { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 } };
    Nv2aVkPipelineCacheOf other = of;
    uint32_t first[4] = { 32, 1, 0x10DE, 0x2206 };
    uint8_t data[100], *got;
    size_t n;
    FILE *f;
    int i;

#if defined(_WIN32)                             /* this run's own, beside others */
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.cache", (unsigned long)GetCurrentProcessId());
#else
    snprintf(path, sizeof path, "nv2a_vk_test_%lu.cache", (unsigned long)getpid());
#endif
    memset(data, 0xA5, sizeof data);
    memcpy(data, first, 16);
    memcpy(data + 16, of.uuid, 16);
    remove(path);
    CHECK(nv2a_vk_pipeline_cache_read(path, &of, &n) == NULL && n == 0);
    CHECK(nv2a_vk_pipeline_cache_write(path, data, sizeof data));
    data[99] = 0x5A;
    CHECK(nv2a_vk_pipeline_cache_write(path, data, sizeof data));   /* over the old one */
    got = (uint8_t *)nv2a_vk_pipeline_cache_read(path, &of, &n);
    CHECK(got && n == sizeof data && memcmp(got, data, n) == 0);
    free(got);
    other.device++;
    CHECK(!nv2a_vk_pipeline_cache_read(path, &other, &n));
    other = of;
    other.vendor++;
    CHECK(!nv2a_vk_pipeline_cache_read(path, &other, &n));
    other = of;
    other.uuid[15]++;                           /* another driver */
    CHECK(!nv2a_vk_pipeline_cache_read(path, &other, &n) && n == 0);
    for (i = 0; i < 2; i++) {                   /* damaged, then cut short */
        f = fopen(path, "r+b");
        CHECK(f != NULL);
        if (f) {
            fseek(f, i ? 0 : 60, SEEK_SET);
            for (n = 0; n < (i ? 8u : 1u); n++)
                fputc(0x11, f);
            fclose(f);
        }
        CHECK(!nv2a_vk_pipeline_cache_read(path, &of, &n));
        CHECK(nv2a_vk_pipeline_cache_write(path, data, sizeof data));
    }
    f = fopen(path, "wb");
    if (f) {
        fwrite(data, 1, 50, f);
        fclose(f);
    }
    CHECK(!nv2a_vk_pipeline_cache_read(path, &of, &n));
    CHECK(!nv2a_vk_pipeline_cache_write("", data, sizeof data));
    CHECK(!nv2a_vk_pipeline_cache_read("", &of, &n));
    CHECK(!nv2a_vk_pipeline_cache_write(path, data, 31));
    remove(path);
}

/* Pipelines of a state's own: there after a while, at once or never. */
static void test_shader_compile(void)
{
    Nv2aVkStats was, st;
    unsigned i;

    nv2a_vk_shader_compile(NV2A_VK_COMPILE_ASYNC);
    method(0x0300, 1);
    method(0x033C, 0x205);                      /* an alpha test nothing else has */
    method(0x0340, 0x55);
    nv2a_vk_stats(&was);
    for (i = 0; i < 1000; i++) {
        clear(0xFF000000u);
        rect(0, 0, 10, 10, 0x80FF8040u);
        rect(20, 0, 30, 10, 0x55FF8040u);       /* killed */
        flip();
        CHECK((pixel(5, 5) & 0xFFFFFF) == 0xFF8040u && (pixel(25, 5) & 0xFFFFFF) == 0);
        nv2a_vk_stats(&st);
        if (st.specialized_draws > was.specialized_draws)
            break;
        Sleep(10);
    }
    CHECK(st.specialized_draws > was.specialized_draws && st.specialized_pipelines > 0);
    for (i = 0; i < 1000 && st.specialized_due; i++) {
        Sleep(10);
        nv2a_vk_stats(&st);
    }
    CHECK(!st.specialized_due);

    nv2a_vk_shader_compile(NV2A_VK_COMPILE_OFF);
    was = st;
    rect(0, 0, 10, 10, 0x80FF8040u);
    flip();
    nv2a_vk_stats(&st);
    CHECK(st.specialized_draws == was.specialized_draws && st.draws > was.draws);

    nv2a_vk_shader_compile(NV2A_VK_COMPILE_SYNC);
    method(0x033C, 0x202);                      /* another */
    was = st;
    clear(0xFF000000u);
    rect(0, 0, 10, 10, 0x55FF8040u);
    flip();
    nv2a_vk_stats(&st);
    CHECK(st.specialized_draws - was.specialized_draws == st.draws - was.draws);
    CHECK(st.specialized_pipelines > was.specialized_pipelines);
    CHECK((pixel(5, 5) & 0xFFFFFF) == 0xFF8040u);
    method(0x0300, 0);
    method(0x033C, 0x207);
    for (i = 1; i <= NV2A_VK_SCALES; i++) {     /* one for every scale */
        nv2a_vk_scale((int)i);
        flip();
        nv2a_vk_stats(&was);
        textured(1, 0x40000000u, 0x02022000u);
        nv2a_vk_stats(&st);
        CHECK(st.specialized_draws > was.specialized_draws);
        CHECK(i == 1 || st.specialized_pipelines == was.specialized_pipelines);
    }
    nv2a_vk_scale(1);
    flip();
}

int main(int argc, char **argv)
{
    Nv2aVkStats st;

    snprintf(s_ini, sizeof s_ini, "nv2a-vk-draw-test-%lu.ini", (unsigned long)GetCurrentProcessId());
    {
        /* A small ring, whose thread stops now and then: always full, or behind. */
        const char *ring = getenv("TEST_RECORD_RING"), *seed = getenv("TEST_RECORD_SEED");

        nv2a_vk_record_test(ring ? (uint32_t)atoi(ring) : 0, seed ? (uint32_t)atoi(seed) : 0);
        nv2a_vk_test_one_queue(getenv("TEST_ONE_QUEUE") != NULL);
    }
#if defined(_WIN32)
    if (argc > 1 && strcmp(argv[1], "present") == 0)
        return present_main();
#endif
    if (argc > 1 && strcmp(argv[1], "no-vulkan") == 0)
        return no_vulkan_main();
    if (argc > 1 && strcmp(argv[1], "prepare") == 0)
        return prepare_main();
    if (argc > 1)
        s_only = argv[1];
    if (!getenv("RECOMP_NV2A_VK_RECORD_THREAD"))    /* nv2a-vk-recorded.* have it */
        _putenv_s("RECOMP_NV2A_VK_RECORD_THREAD", "0");
    if (!getenv("RECOMP_NV2A_VK_WRITTEN"))          /* and nv2a-vk-written.* this */
        _putenv_s("RECOMP_NV2A_VK_WRITTEN", "0");
    {
        /* Every test runs with the submit switches off (0), answering each
         * report when the walk catches up, as the tests were written; the
         * switches' own tests turn theirs on, and test_report_quiet leaves
         * both unset, so it runs with the defaults. */
        static const char *const names[] = {
            "RECOMP_NV2A_REPORT_QUIET_US", "RECOMP_NV2A_SUBMIT_AGE_US", "RECOMP_NV2A_SUBMIT_DRAWS",
        };
        static const struct { const char *test, *name, *value; } switches[] = {
            { "test_report_quiet", "RECOMP_NV2A_REPORT_QUIET_US", NULL },
            { "test_report_quiet", "RECOMP_NV2A_SUBMIT_AGE_US", NULL },
            { "test_rhythm_age", "RECOMP_NV2A_SUBMIT_AGE_US", "50" },
            { "test_rhythm_draws", "RECOMP_NV2A_SUBMIT_DRAWS", "4" },
            { "test_depth_writers", "RECOMP_NV2A_SUBMIT_DRAWS", "1" },
        };
        unsigned i, j;

        for (i = 0; i < sizeof names / sizeof names[0]; i++) {
            const char *value = "0";

            for (j = 0; j < sizeof switches / sizeof switches[0]; j++)
                if (s_only && strcmp(s_only, switches[j].test) == 0 && strcmp(names[i], switches[j].name) == 0)
                    value = switches[j].value;
#if defined(_WIN32)
            _putenv_s(names[i], value ? value : "");    /* "" removes it */
#else
            if (value)
                setenv(names[i], value, 1);
            else
                unsetenv(names[i]);
#endif
        }
    }
    if (s_only && strcmp(s_only, "quit") == 0) {
        s_only = NULL;
        return quit_main();
    }
    if (s_only && strcmp(s_only, "listed") == 0) {
        s_only = NULL;
        return listed_main();
    }
    RUN(test_cache_file);
    RUN(test_upscaled_file);
#if defined(_WIN32)
    /* ctest gives each test a file of its own (CMakeLists.txt); none by hand. */
    if (!getenv("RECOMP_NV2A_VK_PIPELINE_CACHE"))
        _putenv_s("RECOMP_NV2A_VK_PIPELINE_CACHE", "0");
#endif
    if (!memory_init()) {
        puts("no guest memory: skipped");
        return 77;
    }
    if (!nv2a_vk_init()) {
        puts("no Vulkan here: skipped");
        return 77;
    }
    nv2a_vk_copyback(NV2A_VK_COPYBACK_NEVER);       /* the default */
    setup();
    RUN(test_blits);
    RUN(test_title_over_depth);
    RUN(test_refused);
    nv2a_vk_copyback(NV2A_VK_COPYBACK_ALWAYS);
    RUN(test_window_claimed);
    RUN(test_upscaled_drawn);
    RUN(test_upscaled_linear);
    test_all();
    RUN(test_late);
    nv2a_vk_scale(2);
    flip();
    RUN(test_late);
    nv2a_vk_scale(1);
    flip();
    RUN(test_touch);
#if defined(_WIN32)
    s_touch = 1;
    nv2a_vk_copyback(NV2A_VK_COPYBACK_TOUCH);
    test_all();
#endif
    RUN(test_shader_compile);
    nv2a_vk_stats(&st);
    CHECK(st.refused == s_refusals && (s_only || st.draws > 400));  /* all else drawn */
    if (st.checked)                                         /* RECOMP_NV2A_VK_CHECK */
        printf("checked %u passes, %u not as through guest memory\n", st.checked,
               st.check_differ);
    CHECK(st.check_differ == 0);
    if (getenv("RECOMP_NV2A_VK_SHRINK"))                    /* 1: every state's own, 0: none */
        CHECK(st.specialized_pipelines > 0
              && st.shrunk == (*getenv("RECOMP_NV2A_VK_SHRINK") == '0' ? 0
                                                                      : st.specialized_pipelines));
    nv2a_vk_pipeline_cache_flush();
    if (!s_fail)
        puts("NV2A Vulkan draws: ok");
    return s_fail;
}
