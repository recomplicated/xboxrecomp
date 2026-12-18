/* Settings kept in a file (nv2a_vk_settings.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernel.h"
#include "../video/host_window.h"
#include "nv2a_vk.h"
#include "nv2a_vk_present.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"
#include "nv2a_backend_services.h"
#if defined(_WIN32) && defined(XBOXRECOMP_IMGUI)
#include "nv2a_vk_panel.h"
#endif

static int s_wide = 1;                  /* the console's setting, at the start: on */
static volatile int s_menu_opened;

static int  scale_is(void)       { return nv2a_vk_scale_is(); }
static void scale_set(int v)     { nv2a_vk_scale(v); }
static int  aspect_is(void)      { return (int)nv2a_vk_aspect_is(); }
static void aspect_set(int v)    { nv2a_vk_aspect((Nv2aVkAspect)v); }
static int  wide_is(void)        { return s_wide; }
static void wide_set(int v)      { s_wide = v; }
static int  full_is(void)        { return xbox_FramebufferWindowFullscreen(-1) != 0; }
static void full_set(int v)      { xbox_FramebufferWindowFullscreen(v); }

static int  menu_opened_is(void)  { return s_menu_opened; }
static void menu_opened_set(int v) { s_menu_opened = v; }

static int log2_of(int n)
{
    int v = 0;

    while (n > 1 << v)
        v++;
    return v;
}

static int aa_is(void)
{
    int n = log2_of(nv2a_vk_samples_is());

    return n && nv2a_vk_shade_samples_is() ? n + 3 : n;
}

static void aa_set(int v)
{
    nv2a_vk_samples(1 << (v > 3 ? v - 3 : v));
    nv2a_vk_shade_samples(v > 3);
}

static int  alpha_test_aa_is(void) { return (int)nv2a_vk_alpha_test_aa_is(); }
static void alpha_test_aa_set(int v) { nv2a_vk_alpha_test_aa((Nv2aVkAlphaTestAa)v); }
static int  filter_is(void)      { return !nv2a_vk_present_filter_is(); }
static void filter_set(int v)    { nv2a_vk_present_filter(!v); }
static int  aniso_is(void)       { return log2_of(nv2a_vk_anisotropy_is()); }
static void aniso_set(int v)     { nv2a_vk_anisotropy(1 << v); }
static int  exact_depth_is(void)  { return nv2a_vk_exact_depth_is(); }
static void exact_depth_set(int v) { nv2a_vk_exact_depth(v); }
static int  sharp_2d_is(void)    { return nv2a_vk_sharp_2d_is(); }
static void sharp_2d_set(int v)  { nv2a_vk_sharp_2d(v); }
static int  overscan_is(void)    { return (int)nv2a_vk_present_overscan_is(); }
static void overscan_set(int v)  { nv2a_vk_present_overscan((unsigned)v); }
static int  interval_is(void)    { return (int)nv2a_pb_flip_interval(); }
static void interval_set(int v)  { nv2a_pb_flip_interval_set((unsigned)v); }

#if defined(_WIN32) && defined(XBOXRECOMP_IMGUI)
static int  panel_is(void)       { return nv2a_vk_panel_mode(); }
static void panel_set(int v)     { nv2a_vk_panel_set(v); }
#else
static int  panel_is(void)       { return 0; }
static void panel_set(int v)     { (void)v; }
#endif

static const char *const kCaptureFrames[] = { "1", "10", "30", "60", "120", "240", "480", NULL };
static const char *const kCaptureEvery[] = { "1", "2", "5", "10", "30", "60", NULL };

/* The value's place in the list; one set otherwise (RECOMP_FRAME_CAPTURE_FRAMES)
 * shows as the largest below it. */
static int listed(const char *const *values, int n)
{
    int i = 0;

    while (values[i + 1] && atoi(values[i + 1]) <= n)
        i++;
    return i;
}

static int  capture_frames_is(void) { return listed(kCaptureFrames, nv2a_capture_frames()); }
static void capture_frames_set(int v)
{
    nv2a_capture_span(atoi(kCaptureFrames[v]), nv2a_capture_every());
}
static int  capture_every_is(void) { return listed(kCaptureEvery, nv2a_capture_every()); }
static void capture_every_set(int v)
{
    nv2a_capture_span(nv2a_capture_frames(), atoi(kCaptureEvery[v]));
}

static const char *const kScale[] = { "fit", "1", "2", "3", "4", NULL };
static const char *const kAa[] = { "off", "msaa2", "msaa4", "msaa8", "ssaa2", "ssaa4", "ssaa8",
                                   NULL };
static const char *const kAlphaTestAa[] = { "pixel", "soft", "sharp", "sample", NULL };
static const char *const kAniso[] = { "title", "2", "4", "8", "16", NULL };
static const char *const kAspect[] = { "auto", "4:3", "16:9", NULL };
static const char *const kOff[]   = { "off", "on", NULL };
static const char *const kFilter[] = { "point", "linear", NULL };
static const char *const kSmooth[] = { "off", "fxaa", "smaa", NULL };
static const char *const kVsync[] = { "mailbox", "fifo", "adaptive", "immediate", NULL };
static const char *const kPanel[] = { "off", "line", "graph", "full", NULL };
static const char *const kOpened[] = { "no", "key", "pad", NULL };
static const char *const kInterval[] = { "0", "1", "2", "3", NULL };
/* Percent at each edge, in tenths. */
static const char *const kOverscan[] = {
    "0", "0.1", "0.2", "0.3", "0.4", "0.5", "0.6", "0.7", "0.8", "0.9", "1", "1.1", "1.2",
    "1.3", "1.4", "1.5", "1.6", "1.7", "1.8", "1.9", "2", "2.1", "2.2", "2.3", "2.4", "2.5",
    "2.6", "2.7", "2.8", "2.9", "3", "3.1", "3.2", "3.3", "3.4", "3.5", "3.6", "3.7", "3.8",
    "3.9", "4", "4.1", "4.2", "4.3", "4.4", "4.5", "4.6", "4.7", "4.8", "4.9", "5", NULL };

static const struct {
    const char *name, *env[2];
    const char *const *values;
    int  (*is)(void);
    void (*set)(int value);
} k[NV2A_VK_SETTINGS] = {
    { "scale", { "RECOMP_NV2A_VK_SCALE" }, kScale, scale_is, scale_set },
    { "antialiasing", { "RECOMP_NV2A_VK_AA" }, kAa, aa_is, aa_set },
    { "alpha_test_aa", { "RECOMP_NV2A_VK_ALPHA_TEST_AA" }, kAlphaTestAa, alpha_test_aa_is,
      alpha_test_aa_set },
    { "anisotropy", { "RECOMP_NV2A_VK_ANISO" }, kAniso, aniso_is, aniso_set },
    { "aspect", { "RECOMP_NV2A_VK_ASPECT" }, kAspect, aspect_is, aspect_set },
    { "widescreen", { "RECOMP_VIDEO_WIDESCREEN", "RECOMP_VIDEO" }, kOff, wide_is, wide_set },
    { "filter", { "RECOMP_PRESENT_FILTER" }, kFilter, filter_is, filter_set },
    { "vsync", { "RECOMP_PRESENT_VSYNC" }, kVsync, nv2a_vk_present_vsync_is,
      nv2a_vk_present_vsync },
    { "fullscreen", { "RECOMP_FULLSCREEN" }, kOff, full_is, full_set },
    { "panel", { "RECOMP_NV2A_VK_PANEL" }, kPanel, panel_is, panel_set },
    { "capture_frames", { "RECOMP_FRAME_CAPTURE_FRAMES" }, kCaptureFrames, capture_frames_is,
      capture_frames_set },
    { "capture_every", { "RECOMP_FRAME_CAPTURE_EVERY" }, kCaptureEvery, capture_every_is,
      capture_every_set },
    { "flip_interval", { "RECOMP_FLIP_INTERVAL" }, kInterval, interval_is, interval_set },
    { "exact_depth", { "RECOMP_NV2A_VK_EXACT_DEPTH" }, kOff, exact_depth_is,
      exact_depth_set },
    { "sharp_2d", { "RECOMP_NV2A_VK_SHARP_2D" }, kOff, sharp_2d_is, sharp_2d_set },
    { "edge_smoothing", { "RECOMP_PRESENT_SMOOTHING" }, kSmooth, nv2a_vk_present_smooth_is,
      nv2a_vk_present_smooth },
    { "overscan", { "RECOMP_NV2A_VK_OVERSCAN" }, kOverscan, overscan_is, overscan_set },
    { "menu_opened", { NULL }, kOpened, menu_opened_is, menu_opened_set } };

static SRWLOCK s_lock = SRWLOCK_INIT;
static char s_path[1024];
static int s_saved[NV2A_VK_SETTINGS];   /* the file's value, and one more; 0: none */
static int s_full, s_panel, s_windowed; /* as last seen */
static int s_start[NV2A_VK_SETTINGS];   /* before the first file was read */
static int s_started;

/* A player's, where what is built in is the console's: with no file yet, and
 * for nv2a_vk_setting_default(). They are then in the file like the chosen. */
static const struct { int which, value; } kPlayer[] = {
    { NV2A_VK_SET_SCALE, 3 },           /* 3x */
    { NV2A_VK_SET_ANISO, 4 },           /* 16x */
    { NV2A_VK_SET_SMOOTH, 1 } };          /* fxaa */
#define PLAYERS (int)(sizeof kPlayer / sizeof *kPlayer)

/* As s_saved; 0: what is built in. */
static int player(int which)
{
    int i;

    for (i = 0; i < PLAYERS; i++)
        if (kPlayer[i].which == which)
            return kPlayer[i].value + 1;
    return 0;
}

static int valid(int which) { return which >= 0 && which < NV2A_VK_SETTINGS; }

const char *nv2a_vk_setting_name(int which) { return valid(which) ? k[which].name : NULL; }

/* As a player reads them: the in-game menu's and a launcher's. */
static const struct {
    const char *label, *tip;
    const char *values[51];     /* as a player reads them; none: the file's words */
} kText[NV2A_VK_SETTINGS] = {
    { "Internal resolution",
      "How many times as wide and high as the game's own its pictures are drawn.",
      { "Fit the window", "1x", "2x", "3x", "4x" } },
    { "Antialiasing",
      "Of the game's 3D scenes.\n"
      "MSAA: several samples of each pixel, for smooth edges.\n"
      "SSAA: each of them shaded too, for smooth and sharp textures; much slower.",
      { "Off", "MSAA 2x", "MSAA 4x", "MSAA 8x", "SSAA 2x", "SSAA 4x", "SSAA 8x" } },
    { "Cut-out edges",
      "Of leaves, fences and wires cut out of a texture, with MSAA or SSAA.\n"
      "Per pixel: the game's test once for a pixel, as on the console.\n"
      "Alpha to coverage, soft: as many samples as alpha says, so as faint as the texture.\n"
      "Alpha to coverage, sharp: an edge a pixel wide, where the game's test has it.\n"
      "Per sample: the game's test for each sample.",
      { "Per pixel (as the console)", "Alpha to coverage, soft", "Alpha to coverage, sharp",
        "Per sample" } },
    { "Anisotropic filtering",
      "Keeps textures sharp at a slant. Off: as the game asks for.",
      { "Off", "2x", "4x", "8x", "16x" } },
    { "Aspect ratio",
      "Auto: 16:9 when the game set a widescreen mode, else 4:3.",
      { "Auto", "4:3", "16:9" } },
    { "Widescreen",
      "The console's widescreen setting, for games that offer it. From the next start.",
      { "Off", "On" } },
    { "Scaling to the window",
      "How a picture that is not the window's size is fitted to it.",
      { "Nearest", "Linear" } },
    { "Vsync",
      "Mailbox: no tearing, and the display never holds the game up.\n"
      "Fifo: no tearing, and each picture has a refresh of its own. The most even.\n"
      "Adaptive: as fifo, but a late picture is shown at once and may tear.\n"
      "Off: at once, and may tear.",
      { "Mailbox", "Fifo", "Adaptive", "Off" } },
    { "Fullscreen", "F11 or Alt+Enter.", { "Off", "On" } },
    { "Performance panel", "F10 goes round them.", { "Off", "Line", "Frame graph", "All graphs" } },
    { "Capture saves",
      "How many frames F8 saves, from the next flip on, into one file for nv2a-replay.",
      { "1 frame", "10 frames", "30 frames", "60 frames", "120 frames", "240 frames",
        "480 frames" } },
    { "One in every",
      "The gap between the frames saved: 10 frames one in every 30 is 9 seconds of a game "
      "at 30 fps. Each one after a gap starts with the state again.",
      { "Frame", "2nd frame", "5th frame", "10th frame", "30th frame", "60th frame" } },
    { "Frame rate",
      "Each frame is shown for this many screen refreshes, whatever the game asks the "
      "console for: 60 fps runs a game that asks for 30 at up to 60, 30 fps one that asks "
      "for 60 at up to 30. A game that times itself by counting frames then runs fast or "
      "slow.",
      { "As the game asks", "60 fps", "30 fps", "20 fps" } },
    { "Exact depth",
      "Works out depth in double precision, for surfaces so close together that the "
      "graphics card's own precision makes them flicker through each other. Costs GPU time."
      "\nOnly on cards with double precision and fragment shader barycentrics.",
      { "Off", "On" } },
    { "Sharp 2D",
      "At a scale of 2 or more, text, icons and menus drawn one texel to a game pixel look "
      "as at 1x, only larger: sharp, without the faint lines a smoothed edge takes in from "
      "what lies next to it in the game's picture (another letter, another icon).",
      { "Off", "On" } },
    { "Edge smoothing",
      "Of the finished picture, text and menus too, before it is fitted to the window; with "
      "any antialiasing or none. It only sees the pixels: much cheaper than MSAA, but thin "
      "lines still break up and shimmer.\n"
      "FXAA: the cheapest, and softens textures and text a little.\n"
      "SMAA: finds the shape of each edge, and leaves the rest sharper.",
      { "Off", "FXAA", "SMAA" } },
    { "Overscan crop",
      "Leaves out this much of the picture at each edge, as a TV of the time did, and "
      "enlarges the rest: the same share of the width and of the height, so nothing is "
      "stretched. For black bands a game leaves at the edges.",
      { "Off", "0.1%", "0.2%", "0.3%", "0.4%", "0.5%", "0.6%", "0.7%", "0.8%", "0.9%", "1%",
        "1.1%", "1.2%", "1.3%", "1.4%", "1.5%", "1.6%", "1.7%", "1.8%", "1.9%", "2%", "2.1%",
        "2.2%", "2.3%", "2.4%", "2.5%", "2.6%", "2.7%", "2.8%", "2.9%", "3%", "3.1%", "3.2%",
        "3.3%", "3.4%", "3.5%", "3.6%", "3.7%", "3.8%", "3.9%", "4%", "4.1%", "4.2%", "4.3%",
        "4.4%", "4.5%", "4.6%", "4.7%", "4.8%", "4.9%", "5%" } } };

const char *nv2a_vk_setting_label(int which) { return valid(which) ? kText[which].label : NULL; }
const char *nv2a_vk_setting_tip(int which) { return valid(which) ? kText[which].tip : NULL; }

const char *nv2a_vk_setting_value_label(int which, int value)
{
    const char *word = nv2a_vk_setting_value(which, value);

    if (!word || !kText[which].values[0] || value >= (int)(sizeof kText[which].values
                                                            / sizeof *kText[which].values)
        || !kText[which].values[value])
        return word;
    return kText[which].values[value];
}

int nv2a_vk_setting_offered(int which, int value)
{
    if (which == NV2A_VK_SET_SCALE)
        return value != 0;                      /* fit the window */
    if (which == NV2A_VK_SET_AA)
        return value != 3 && value != 6;        /* MSAA 8x, SSAA 8x */
    return 1;
}

const int nv2a_vk_basic_rows[NV2A_VK_BASIC_ROWS] = {
    NV2A_VK_SET_FULLSCREEN, NV2A_VK_SET_WIDESCREEN, NV2A_VK_SET_VSYNC,
    NV2A_VK_SET_SCALE, NV2A_VK_SET_SHARP_2D,
    NV2A_VK_SET_AA, NV2A_VK_SET_ALPHA_TEST_AA, NV2A_VK_SET_SMOOTH,
    NV2A_VK_SET_ANISO, NV2A_VK_SET_EXACT_DEPTH };

int nv2a_vk_basic_group_starts(int which)
{
    return which == NV2A_VK_SET_FULLSCREEN || which == NV2A_VK_SET_SCALE
        || which == NV2A_VK_SET_AA || which == NV2A_VK_SET_ANISO;
}

const char *nv2a_vk_setting_value(int which, int value)
{
    int i;

    if (!valid(which) || value < 0)
        return NULL;
    for (i = 0; k[which].values[i]; i++)
        if (i == value)
            return k[which].values[i];
    return NULL;
}

int nv2a_vk_setting_is(int which) { return valid(which) ? k[which].is() : 0; }

const char *nv2a_vk_setting_forced(int which)
{
    int i;

    for (i = 0; valid(which) && i < 2 && k[which].env[i]; i++) {
        const char *e = getenv(k[which].env[i]);

        if (e && *e)
            return k[which].env[i];
    }
    return NULL;
}

/* With the lock. Whole, or the old one. */
static void save(void)
{
    char part[1040];
    FILE *f;
    int i, ok;

    if (!s_path[0])
        return;
    snprintf(part, sizeof part, "%s.new", s_path);
    f = fopen(part, "wb");
    if (!f) {
        static int said;

        if (!said++)
            fprintf(stderr, "[NV2A-VK] settings not saved: cannot write %s\n", part);
        return;
    }
    fprintf(f, "# The renderer's settings, written when one changes in the game.\n"
               "# Their environment variables win over them.\n");
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        if (s_saved[i])
            fprintf(f, "%s=%s\n", k[i].name, k[i].values[s_saved[i] - 1]);
    ok = !ferror(f);
    ok = !fclose(f) && ok;
#if defined(_WIN32)
    if (!ok || !MoveFileExA(part, s_path, MOVEFILE_REPLACE_EXISTING))
#else
    if (!ok || rename(part, s_path))
#endif
        remove(part);
}

static void keep(int which, int value)
{
    AcquireSRWLockExclusive(&s_lock);
    if (s_saved[which] != value + 1) {
        s_saved[which] = value + 1;
        save();
    }
    ReleaseSRWLockExclusive(&s_lock);
}

void nv2a_vk_setting_choose(int which, int value)
{
    if (!nv2a_vk_setting_value(which, value))
        return;
    k[which].set(value);
    keep(which, value);
}

void nv2a_vk_setting_default(int which)
{
    if (!valid(which))
        return;
    k[which].set(nv2a_vk_setting_default_is(which));
    if (which == NV2A_VK_SET_PANEL)
        s_panel = panel_is();           /* or the poll saves it again */
    if (which == NV2A_VK_SET_FULLSCREEN)
        s_full = full_is();
    AcquireSRWLockExclusive(&s_lock);
    if (s_saved[which] != player(which)) {
        s_saved[which] = player(which);
        save();
    }
    ReleaseSRWLockExclusive(&s_lock);
}

int nv2a_vk_settings_kept(void) { return s_path[0] != 0; }

int nv2a_vk_setting_default_is(int which)
{
    if (!valid(which))
        return 0;
    return player(which) && !nv2a_vk_setting_forced(which) ? player(which) - 1 : s_start[which];
}

static void line_read(char *line)
{
    char *value = strchr(line, '=');
    int i, v;

    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == '#' || !value)
        return;
    *value++ = 0;
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        for (v = 0; strcmp(line, k[i].name) == 0 && k[i].values[v]; v++)
            if (strcmp(value, k[i].values[v]) == 0)
                s_saved[i] = v + 1;
}

void nv2a_vk_settings_load_from(const char *path)
{
    char line[256];
    FILE *f;
    int i;

    AcquireSRWLockExclusive(&s_lock);
    memset(s_saved, 0, sizeof s_saved);
    s_wide = 1;                         /* widescreen unless chosen off */
    if (!path || strlen(path) >= sizeof s_path)
        path = "";
    strcpy(s_path, path);
    f = s_path[0] ? fopen(s_path, "rb") : NULL;
    if (f) {
        while (fgets(line, sizeof line, f))
            line_read(line);
        fclose(f);
    } else if (s_path[0]) {
        for (i = 0; i < NV2A_VK_SETTINGS; i++)
            s_saved[i] = player(i);
    }
    ReleaseSRWLockExclusive(&s_lock);
    for (i = 0; !s_started && i < NV2A_VK_SETTINGS; i++)
        s_start[i] = k[i].is();
    s_started = 1;
    for (i = 0; i < NV2A_VK_SETTINGS; i++)
        if (s_saved[i] && i != NV2A_VK_SET_FULLSCREEN && !nv2a_vk_setting_forced(i))
            k[i].set(s_saved[i] - 1);
    if (!nv2a_vk_setting_forced(NV2A_VK_SET_WIDESCREEN))
        xbox_SetVideoWidescreen(s_wide);
    s_full = full_is();
    s_panel = panel_is();
    s_windowed = 0;
}

static void escaped(FILE *f, const char *s)
{
    for (; *s; s++)
        if (*s == '\n')
            fputs("\\n", f);
        else
            fputc(*s, f);
}

void nv2a_vk_settings_describe(FILE *f)
{
    int i, v;

    nv2a_vk_settings_load_from(NULL);   /* the defaults, as with no file */
    fputs("xr-settings 1\n", f);
    for (i = 0; i < NV2A_VK_BASIC_ROWS; i++) {
        int which = nv2a_vk_basic_rows[i];
        const char *forced = nv2a_vk_setting_forced(which);

        if (nv2a_vk_basic_group_starts(which))
            fputs("group\n", f);
        fprintf(f, "setting\t%s\t%s\t%s\t%s\t", k[which].name, forced ? forced : "-",
                k[which].values[nv2a_vk_setting_default_is(which)], player(which) ? "first" : "-");
        escaped(f, kText[which].label);
        fputc('\t', f);
        escaped(f, kText[which].tip);
        for (v = 0; k[which].values[v]; v++)
            if (nv2a_vk_setting_offered(which, v))
                fprintf(f, "\t%s=%s", k[which].values[v], nv2a_vk_setting_value_label(which, v));
        fputc('\n', f);
    }
    fflush(f);
}

void nv2a_vk_settings_load(void)
{
    const char *e = getenv("RECOMP_NV2A_VK_SETTINGS");
    char path[1024] = "nv2a.ini";

    if (e && strcmp(e, "0") == 0)
        path[0] = 0;
    else if (e && *e)
        snprintf(path, sizeof path, "%s", e);
#if defined(_WIN32)
    else {
        char *end;
        DWORD n = GetModuleFileNameA(NULL, path, sizeof path - sizeof "nv2a.ini");

        path[n < sizeof path ? n : 0] = 0;
        end = strrchr(path, '\\');
        strcpy(end ? end + 1 : path, "nv2a.ini");
    }
#endif
    nv2a_vk_settings_load_from(path);
}

void nv2a_vk_settings_window(void)
{
    if (s_saved[NV2A_VK_SET_FULLSCREEN] && !nv2a_vk_setting_forced(NV2A_VK_SET_FULLSCREEN))
        full_set(s_saved[NV2A_VK_SET_FULLSCREEN] - 1);
    s_full = full_is();
    s_windowed = 1;
}

void nv2a_vk_settings_poll(void)
{
    int full = full_is(), panel = panel_is();

    if (!s_windowed)
        return;
    if (full != s_full)
        keep(NV2A_VK_SET_FULLSCREEN, full);
    if (panel != s_panel)
        keep(NV2A_VK_SET_PANEL, panel);
    s_full = full;
    s_panel = panel;
}
