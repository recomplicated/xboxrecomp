/*
 * Draws a captured frame again, offline, with the executor's own code
 * (RECOMP_FRAME_CAPTURE, src/kernel/nv2a_capture.c). How to use it:
 * docs/technical/nv2a-replay.md, or --help. The parts: replay.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_capture.h"
#if defined(XBOXRECOMP_NV2A_VK)
#include "nv2a_vk.h"
#include "nv2a_vk_pipelines.h"
#endif
#include "nv2a_perf.h"
#include "replay.h"

static const char *s_frames;            /* --frames: where each shown frame goes */
static int s_full;                      /* --full: pictures at the drawing scale */
static int s_last;                      /* in the last pass: pictures and --watch */
static int s_failed;                    /* a frame's picture could not be saved */

static void frame_start(uint32_t frame)
{
    watch_frame(frame, !s_last);
    list_frame(frame, s_last);
}
static void frame_shown(uint32_t frame)
{
    watch_shown();
    if (s_frames && s_last && !picture_frame(s_frames, frame, s_full))
        s_failed = 1;
}
static const PlayHooks s_play = { frame_start, frame_shown, watch_after };

/* The executor's capture hooks: the targets of draws and clears, for the
 * pictures, --watch and --list. Installed only when one is asked for, so timings are
 * as before. */
static void hook_word(uint32_t subch, uint32_t method, uint32_t param)
{
    list_word(subch, method, param);
}
static void hook_resolved(uint32_t offset, uint32_t va) { (void)offset; (void)va; }
static void hook_batch(const Nv2aRawBatch *b)
{
    picture_target(b->target);
    list_batch(b);
    watch_before(b->target, b->regs[0x0304 / 4] & 1 ? 3 : 1);  /* SET_BLEND_ENABLE */
}
static void hook_clear(const Nv2aTarget *t)
{
    picture_target(t);
    list_clear(t);
    watch_before(t, 2);
}
static void hook_flip(void) {}
static int  hook_saving(void) { return 0; }
static const Nv2aCaptureHooks s_hooks = {
    hook_word, hook_resolved, hook_batch, hook_clear, hook_flip, NULL, hook_saving, 0
};

#if defined(XBOXRECOMP_NV2A_VK)
/* What the renderer did, a pass on average; why surfaces went back, in all. */
static void vulkan_stats(int repeat)
{
    Nv2aVkStats st;
    int i;

    nv2a_vk_stats(&st);
    printf("vulkan: refused draws and clears: %u\n", st.refused);
    {
        unsigned dropped = 0;

        for (i = 0; i < NV2A_VK_DROPPED_REASONS; i++)
            dropped += st.dropped_by[i];
        printf("vulkan: batches not drawn, vertices the card cannot transform: %u\n",
               dropped);
        for (i = 0; i < NV2A_VK_DROPPED_REASONS; i++)
            if (st.dropped_by[i])
                printf("vulkan: not drawn, %s: %u\n", nv2a_vk_dropped_name((unsigned)i),
                       st.dropped_by[i]);
    }
    printf("vulkan: a pass: %.1f waits, %.1f surfaces back, %.1f touches\n",
           (double)st.flushes / repeat, (double)st.readbacks / repeat,
           (double)st.touches / repeat);
    printf("vulkan: a pass: %.1f copied on the card, %.1f placed, %.1f resolved,"
           " %.1f spread, %.1f surfaces up, %.1f textures up; gpu %.2f ms\n",
           (double)st.card_copies / repeat, (double)st.rearranged / repeat,
           (double)st.resolved / repeat, (double)st.spread / repeat,
           (double)st.surface_uploads / repeat, (double)st.texture_uploads / repeat,
           st.gpu_ms / repeat);
    printf("vulkan: 2D copies: %u on the card, %u in guest memory\n", st.blits_card,
           st.blits_memory);
    for (i = 0; i < NV2A_VK_BLIT_REASONS; i++)
        if (st.blit_by[i])
            printf("vulkan: 2D copy in guest memory, %s: %u\n", nv2a_vk_blit_name((unsigned)i),
                   st.blit_by[i]);
    for (i = 0; i < NV2A_VK_BACK_CAUSES; i++)
        if (st.back_by[i])
            printf("vulkan: back, %s: %u\n", nv2a_vk_back_name((unsigned)i), st.back_by[i]);
    for (i = 0; i < NV2A_VK_REFUSALS; i++)
        if (st.refused_by[i])
            printf("vulkan: refused, %s: %u\n", nv2a_vk_refusal_name((unsigned)i),
                   st.refused_by[i]);
    if (st.checked)                     /* RECOMP_NV2A_VK_CHECK */
        printf("vulkan: checked %u passes, %u not as through guest memory\n", st.checked,
               st.check_differ);
}
#endif

/* ---- the options -------------------------------------------------------- */

typedef struct {
    const char *path, *mode, *bmp, *raw, *expect, *mem_out, *sample;
    uint32_t mem_va, mem_bytes;
    int repeat;
} Options;

/* --sample: where the replay's thread is, 4000 times a second, for a profile
 * without a profiler. The sampling thread spins a core of its own. */
#if defined(_WIN32) && defined(_M_X64)
#include <windows.h>
#define SAMPLES_MAX (1u << 22)
static HANDLE s_sampled, s_sampler;
static volatile LONG s_sampling;
static uint64_t *s_pc;
static uint32_t s_pcs;

static DWORD WINAPI sampler(void *arg)
{
    LARGE_INTEGER f, t0, t;

    (void)arg;
    QueryPerformanceFrequency(&f);
    while (s_sampling && s_pcs < SAMPLES_MAX) {
        CONTEXT c;

        QueryPerformanceCounter(&t0);
        do
            QueryPerformanceCounter(&t);
        while ((t.QuadPart - t0.QuadPart) * 4000 < f.QuadPart);
        if (SuspendThread(s_sampled) == (DWORD)-1)
            break;
        c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(s_sampled, &c))
            s_pc[s_pcs++] = c.Rip;
        ResumeThread(s_sampled);
    }
    return 0;
}

static int by_pc(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int sample_start(const char *path)
{
    if (!path)
        return 1;
    s_pc = (uint64_t *)malloc(SAMPLES_MAX * sizeof *s_pc);
    if (!s_pc || !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                  &s_sampled, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return 0;
    s_sampling = 1;
    s_sampler = CreateThread(NULL, 0, sampler, NULL, 0, NULL);
    return s_sampler != NULL;
}

/* One line per address: how many samples, and where: an address relative to
 * the exe's image (add the image base its .pdb was linked at), or a DLL's
 * name and the address relative to it. */
static int sample_end(const char *path)
{
    uint64_t base = (uint64_t)GetModuleHandleA(NULL);
    uint32_t i, n;
    FILE *f;

    if (!path)
        return 1;
    s_sampling = 0;
    WaitForSingleObject(s_sampler, INFINITE);
    CloseHandle(s_sampler);
    qsort(s_pc, s_pcs, sizeof s_pc[0], by_pc);
    f = fopen(path, "w");
    for (i = 0; f && i < s_pcs; i += n) {
        for (n = 1; i + n < s_pcs && s_pc[i + n] == s_pc[i]; n++)
            ;
        HMODULE m = NULL;
        char name[MAX_PATH], *last;

        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                               | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)s_pc[i], &m)
            && (uint64_t)m != base && GetModuleFileNameA(m, name, sizeof name)) {
            last = strrchr(name, '\\');
            fprintf(f, "%u %s+0x%llx\n", n, last ? last + 1 : name,
                    (unsigned long long)(s_pc[i] - (uint64_t)m));
        } else {
            fprintf(f, "%u 0x%llx\n", n, (unsigned long long)(s_pc[i] - base));
        }
    }
    if (!f || fclose(f) != 0) {
        fprintf(stderr, "%s: cannot write\n", path);
        return 0;
    }
    printf("%u samples to %s\n", s_pcs, path);
    return 1;
}
#else
static int sample_start(const char *path) { return !path; }
static int sample_end(const char *path) { (void)path; return 1; }
#endif

static const char *const kModes[] = { "draw", "vulkan", "transform", "walk", NULL };

/* Each takes its values, or says on stderr what is wrong with them. */
static int take_mode(Options *o, char **v)
{
    int i;

    for (i = 0; kModes[i]; i++)
        if (!strcmp(v[0], kModes[i])) {
            o->mode = kModes[i];
            return 1;
        }
    fprintf(stderr, "--mode: draw, vulkan, transform or walk, not %s\n", v[0]);
    return 0;
}

static int take_repeat(Options *o, char **v)
{
    char *end;
    long n = strtol(v[0], &end, 10);

    if (end == v[0] || *end || n < 1 || n > 100000) {
        fprintf(stderr, "--repeat: a number of passes from 1, not %s\n", v[0]);
        return 0;
    }
    o->repeat = (int)n;
    return 1;
}

static int take_bmp(Options *o, char **v) { o->bmp = v[0]; return 1; }
static int take_frames(Options *o, char **v) { (void)o; s_frames = v[0]; return 1; }
static int take_full(Options *o, char **v) { (void)o; (void)v; s_full = 1; return 1; }
#if defined(XBOXRECOMP_NV2A_VK)
static int take_textures(Options *o, char **v) { (void)o; textures_out(v[0]); return 1; }
#endif
static int take_raw(Options *o, char **v) { o->raw = v[0]; return 1; }
static int take_sample(Options *o, char **v) { o->sample = v[0]; return 1; }
static int take_expect(Options *o, char **v) { o->expect = v[0]; return 1; }

static int take_mem(Options *o, char **v)
{
    char *end_va, *end_bytes;
    unsigned long va = strtoul(v[0], &end_va, 16), bytes = strtoul(v[1], &end_bytes, 0);

    if (end_va == v[0] || *end_va || end_bytes == v[1] || *end_bytes || !bytes
        || va > 0xFFFFFFFFul || bytes > 0x100000000ull - va) {
        fprintf(stderr, "--mem: a hex address and a byte count inside 4 GB, not %s %s\n",
                v[0], v[1]);
        return 0;
    }
    o->mem_va = (uint32_t)va;
    o->mem_bytes = (uint32_t)bytes;
    o->mem_out = v[2];
    return 1;
}

static int take_words(Options *o, char **v) { (void)o; (void)v; g_play_words = 1; return 1; }

/* --skip and --watch count draws by their words: those are played one by one. */
static int take_skip(Options *o, char **v)
{
    (void)o;
    g_play_words = 1;
    if (play_skip(v[0]))
        return 1;
    fprintf(stderr, "--skip: frame:first[-last],... (64 at most), not %s\n", v[0]);
    return 0;
}

static int take_watch(Options *o, char **v)
{
    (void)o;
    g_play_words = 1;
    if (watch_region_arg(v[0]))
        return 1;
    fprintf(stderr, "--watch: x,y,w,h or x,y,w,h,hex va, inside 4096 x 4096, not %s\n", v[0]);
    return 0;
}

static int take_watch_frames(Options *o, char **v)
{
    (void)o;
    if (watch_frames_arg(v[0]))
        return 1;
    fprintf(stderr, "--watch-frames: frame numbers, n,... (16 at most), not %s\n", v[0]);
    return 0;
}

static int take_list(Options *o, char **v)
{
    (void)o;
    g_play_words = 1;
    if (list_frame_arg(v[0]))
        return 1;
    fprintf(stderr, "--list: a frame number, not %s\n", v[0]);
    return 0;
}

static int take_list_methods(Options *o, char **v) { (void)o; (void)v; list_methods(); return 1; }

static const struct {
    const char *name;
    int values;
    int (*take)(Options *o, char **v);
    const char *spelt, *help;           /* for --help */
} kOptions[] = {
    { "--mode", 1, take_mode, "M",
      "walk: commands only; transform: and vertices on the\n"
      "CPU; draw: the CPU rasteriser (default, in a build\n"
      "that has it); vulkan: the Vulkan one" },
    { "--repeat", 1, take_repeat, "N",
      "N passes, for timing; read the mean (all but the\n"
      "first two)" },
    { "--bmp", 1, take_bmp, "F", "the frame shown by the last flip, from guest memory" },
    { "--frames", 1, take_frames, "P",
      "every frame shown, as P0000.bmp, P0001.bmp, ...\n"
      "(the folder must exist)" },
    { "--full", 0, take_full, "",
      "--bmp's and --frames' pictures at the drawing scale,\n"
      "from the card (vulkan)" },
    { "--raw", 1, take_raw, "F", "the last frame's pixels from guest memory, raw" },
    { "--sample", 1, take_sample, "F",
      "where the replay is, 4000 times a second, over all\n"
      "passes: lines of a count and an address in the exe\n"
      "(x64 Windows)" },
    { "--expect", 1, take_expect, "F", "fails if a pixel differs from that --raw file" },
    { "--mem", 3, take_mem, "VA BYTES F", "guest memory at VA (hex) after the last pass" },
    { "--words", 0, take_words, "",
      "the executed commands one by one, not the pushbuffer\n"
      "through the game's walk (captures since the walk was\n"
      "saved; --skip and --watch imply it)" },
    { "--skip", 1, take_skip, "F:A[-B],...",
      "leave out draws A to B of frame F ('*': every\n"
      "frame); 64 at most" },
    { "--watch", 1, take_watch, "X,Y,W,H[,VA]",
      "which draws made each pixel of that region, for the\n"
      "pixels that end otherwise than in the first of the\n"
      "--watch-frames; of the surface shown, or the one at\n"
      "VA (hex)" },
    { "--watch-frames", 1, take_watch_frames, "N,...", "the frames to --watch, 16 at most" },
    { "--list", 1, take_list, "N",
      "what each draw and clear of frame N was given: the\n"
      "surface, textures, blending, depth, combiners" },
    { "--list-methods", 0, take_list_methods, "",
      "with --list: every command too, less vertex data and\n"
      "program constants" },
#if defined(XBOXRECOMP_NV2A_VK)
    { "--textures", 1, take_textures, "D",
      "the title's textures into the folder D, and how they\n"
      "are sampled into D/textures.txt (vulkan)" },
#endif
};
#define OPTIONS (sizeof kOptions / sizeof kOptions[0])

static void help(void)
{
    size_t i;

    puts("usage: nv2a-replay <file.nvcap> [options]\n\n"
         "Draws a captured frame's commands again (docs/technical/nv2a-replay.md).\n");
    for (i = 0; i < OPTIONS; i++) {
        const char *h = kOptions[i].help;
        int col = printf("  %s %s", kOptions[i].name, kOptions[i].spelt);

        while (*h) {                    /* each line of it in the second column */
            const char *nl = strchr(h, '\n');
            int n = nl ? (int)(nl - h) : (int)strlen(h);

            printf("%*s%.*s\n", col < 24 ? 24 - col : 1, "", n, h);
            col = 0;
            h += n + (nl != NULL);
        }
    }
    puts("\nFrames count flips from 0, draws SET_BEGIN_END from 0 in each frame. Pictures\n"
         "and --watch come from the last pass, and slow it down: read times without them.\n"
         "Exit: 0 done, 1 nothing shown, a picture not saved or a pixel differs, 2 bad\n"
         "arguments or file, 77 no Vulkan.\n"
         "Build it from the toolkit the game was built with.");
}

/* 0 and a reason on stderr if they are not options that go together. */
static int parse(int argc, char **argv, Options *o)
{
    int i;
    size_t k;

#if defined(XBOXRECOMP_NV2A_SOFT)
    o->mode = "draw";
#else
    o->mode = "vulkan";
#endif
    o->repeat = 1;
    for (i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) {
            if (o->path) {
                fprintf(stderr, "one capture file: %s or %s\n", o->path, argv[i]);
                return 0;
            }
            o->path = argv[i];
            continue;
        }
        for (k = 0; k < OPTIONS && strcmp(argv[i], kOptions[k].name); k++)
            ;
        if (k == OPTIONS) {
            fprintf(stderr, "no option %s\n", argv[i]);
            return 0;
        }
        if (argc - 1 - i < kOptions[k].values) {
            fprintf(stderr, "%s %s: not enough values\n", argv[i], kOptions[k].spelt);
            return 0;
        }
        if (!kOptions[k].take(o, argv + i + 1))
            return 0;
        i += kOptions[k].values;
    }
    if (!o->path) {
        fprintf(stderr, "no capture file\n");
        return 0;
    }
    if (watch_on() != watch_frames_given()) {
        fprintf(stderr, "--watch and --watch-frames go together\n");
        return 0;
    }
    if (list_methods_on() && !list_on()) {
        fprintf(stderr, "--list-methods goes with --list\n");
        return 0;
    }
    if (s_full && strcmp(o->mode, "vulkan")) {
        fprintf(stderr, "--full needs --mode vulkan\n");
        return 0;
    }
#if defined(XBOXRECOMP_NV2A_VK)
    if (textures_on() && strcmp(o->mode, "vulkan")) {
        fprintf(stderr, "--textures needs --mode vulkan\n");
        return 0;
    }
#endif
    if (s_full && !o->bmp && !s_frames) {
        fprintf(stderr, "--full is for the pictures of --bmp and --frames\n");
        return 0;
    }
    return 1;
}

/* ---- after the passes --------------------------------------------------- */

static int write_mem(const Options *o)
{
    FILE *f = fopen(o->mem_out, "wb");
    int ok = f && fwrite(g_mem + o->mem_va, o->mem_bytes, 1, f) == 1;

    if (f)
        fclose(f);
    if (!ok)
        fprintf(stderr, "cannot write %s\n", o->mem_out);
    return ok;
}

/* The last frame shown, from guest memory: rows whole, padding too. */
static int write_raw(const char *path, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    uint32_t y;
    int ok = f != NULL;

    for (y = 0; ok && y < h; y++)
        ok = fwrite(picture_row(y), g_shown_pitch, 1, f) == 1;
    if (f)
        fclose(f);
    if (!ok)
        fprintf(stderr, "cannot write %s\n", path);
    return ok;
}

/* 0 the same, 1 a pixel differs, 2 the file cannot be read. */
static int expect_raw(const char *path, uint32_t h, uint32_t bytes)
{
    FILE *f = fopen(path, "rb");
    size_t n = (size_t)g_shown_pitch * h, k, bad = 0;
    uint8_t *want = (uint8_t *)malloc(n ? n : 1);

    if (!f || !want || fread(want, 1, n, f) != n) {
        fprintf(stderr, "cannot read %s\n", path);
        if (f)
            fclose(f);
        free(want);
        return 2;
    }
    fclose(f);
    for (k = 0; k + bytes <= n; k += bytes)
        bad += memcmp(want + k, picture_row((uint32_t)(k / g_shown_pitch))
                      + k % g_shown_pitch, bytes) != 0;
    free(want);
    printf("%zu pixels differ\n", bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    Options o = { 0 };
    int i, status = 0;
    uint32_t words = 0, w, h, format, bytes;
    double best = 0.0, sum = 0.0;

    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            help();
            return 0;
        }
    if (!parse(argc, argv, &o)) {
        fputs("nv2a-replay --help: what each option does\n", stderr);
        return 2;
    }
    if (!replay_memory_init() || !capture_load(o.path)) {
        fprintf(stderr, "cannot read %s\n", o.path);
        return 2;
    }
    if (!strcmp(o.mode, "vulkan")) {
#if defined(XBOXRECOMP_NV2A_VK)
        if (!nv2a_vk_init())
            return 77;                  /* no Vulkan here: a skipped test */
        g_vulkan = 1;
        textures_start();
#else
        fprintf(stderr, "built without XBOXRECOMP_NV2A_VK\n");
        return 77;
#endif
    } else if (strcmp(o.mode, "draw")) {
        play_take_batches(!strcmp(o.mode, "transform"));
    } else {
#if defined(XBOXRECOMP_NV2A_SOFT)
        nv2a_backend_register(nv2a_backend_software());
#else
        fprintf(stderr, "built without the CPU rasteriser (nv2a_soft.c)\n");
        return 77;
#endif
    }
    if (o.bmp || o.raw || o.expect || s_frames || watch_on() || list_on())
        nv2a_pb_exec_set_capture(&s_hooks);
    nv2a_perf_phase(NV2A_PERF_WORK);    /* RECOMP_PERF_LOG: there is no title */
    if (!sample_start(o.sample)) {
        fprintf(stderr, "--sample: cannot sample here\n");
        return 2;
    }
    for (i = 0; i < o.repeat; i++) {
        double ms;

        s_last = i == o.repeat - 1;
        ms = play(&s_play, &words);
        printf("%s pass %d: %.2f ms\n", o.mode, i + 1, ms);
        if (i == 0 || ms < best)
            best = ms;
        if (i > 1)
            sum += ms;
    }
    if (!sample_end(o.sample))
        return 1;
#if defined(XBOXRECOMP_NV2A_VK)
    if (g_vulkan) {
        double from = now_ms();

        nv2a_vk_wait();
        sum += now_ms() - from;
        vulkan_stats(o.repeat);
        nv2a_vk_store();                /* for picture_row() */
        nv2a_vk_pipeline_cache_flush();
        status |= !textures_end();
    }
#endif
    printf("%s: best %.2f ms, ", o.mode, best);
    if (o.repeat > 2)
        printf("mean %.2f ms, ", sum / (o.repeat - 2));
    printf("%u words%s, %u flips", words,
           capture_walked() && !g_play_words ? " walked" : "", g_flips);
    if (g_walk_splits)
        printf(", %u walks cut short for memory saved in them", g_walk_splits);
    if (g_batches)
        printf(", %u batches, %u vertices", g_batches, g_vertices);
    printf("\n");
    if (watch_on())
        watch_report();
    if (o.mem_out && !write_mem(&o))
        status = 1;
    status |= s_failed;
    if (!o.bmp && !o.raw && !o.expect)
        return status;
    format = picture_size(&w, &h, &bytes);
    printf("shown 0x%08X, %u bytes a row, %u x %u, colour format %u (%u bytes a pixel)\n",
           g_shown_va, g_shown_pitch, w, h, format, bytes);
    if (!g_shown_va || !h) {
        fprintf(stderr, "nothing was shown\n");
        return 1;
    }
    if (o.bmp) {
        int got = picture_save(o.bmp, s_full);

        if (s_full && got == PICTURE_SAVED) {
            uint32_t fw, fh, scale;

            picture_card_size(&fw, &fh, &scale);
            printf("full size %u x %u, scale %u\n", fw, fh, scale);
        }
        status |= !picture_said(o.bmp, got);
    }
    if (o.raw && !write_raw(o.raw, h))
        status = 1;
    if (o.expect) {
        int differ = expect_raw(o.expect, h, bytes);

        if (differ == 2)
            return 2;
        status |= differ;
    }
    return status;
}
