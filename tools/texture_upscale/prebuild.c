/* A game's textures drawn larger ahead of playing: the program (prebuild.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <shellapi.h>

#include "net.h"
#include "platform/xr_settings.h"
#include "set.h"
#include "work.h"

/* A whole set's: another `maker` makes every file again, another list those it changes. */
static uint64_t version_of(uint64_t maker, const uint64_t *leave)
{
    uint32_t n = 0;

    while (leave && leave[n])
        n++;
    return maker ^ (uint64_t)LOOK << 32 ^ (n ? nv2a_vk_hash(leave, n * sizeof *leave) : 0);
}

static int usage(const char *title)
{
    printf("Makes %s's textures sharper ahead of playing, once: every texture in the\n"
           "game's files twice as large, for the game to pick up.\n\n"
           "    <this program> <the game's unpacked files> [--to <folder>] [--gpu <name>]\n"
           "    <this program> --version\n\n"
           "--to: where they go; the folder `upscaled` beside this program if not said.\n"
           "--gpu: part of the graphics card's name, where there is more than one.\n"
           "--version: that of the sets it makes, which a whole one has in its set.txt.\n"
           "Stopped half way, it goes on from there the next time.\n", title);
    return 2;
}

/* upscale.bin, beside the program. NULL, said: it cannot be read. */
static uint8_t *network_read(size_t *bytes)
{
    char path[1024];
    uint8_t *file = NULL;
    long size;
    FILE *f;

    *bytes = 0;
    xr_exe_dir(path, sizeof path - sizeof "upscale.bin");
    strcat(path, "upscale.bin");
    f = xr_fopen(path, "rb");
    if (f && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0) {
        rewind(f);
        file = (uint8_t *)malloc((size_t)size);
        if (file)
            *bytes = fread(file, 1, (size_t)size, f);
    }
    if (f)
        fclose(f);
    if (*bytes)
        return file;
    fprintf(stderr, "%s: cannot be read\n", path);
    free(file);
    return NULL;
}

/* Those there already go from the list; how many. */
static uint32_t made_before(Texture *t, uint32_t *count)
{
    uint32_t n, kept = 0;

    for (n = 0; n < *count; n++) {
        const Nv2aVkUpscaled k = upscaled_of(&t[n]);

        if (set_has(&k))
            kept++;
        else
            t[n - kept] = t[n];
    }
    *count -= kept;
    return kept;
}

int prebuild_main(const char *title, const char *const *skip, const uint64_t *leave,
                  PrebuildLook look)
{
    int argc = 0, i, ask = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc), *folder = NULL;
    uint32_t count, all, kept, written = 0, failed = 0;
    uint64_t maker, version;
    char gpu[256] = "";
    const char *why;
    uint8_t *network;
    double began;
    size_t bytes;
    Texture *t;

    setvbuf(stdout, NULL, _IONBF, 0);       /* in step with the errors, in a pipe too */
    for (i = 1; argv && i < argc; i++) {
        if (wcscmp(argv[i], L"--to") == 0 && i + 1 < argc) {
            _wputenv_s(L"RECOMP_NV2A_VK_UPSCALED", argv[++i]);
        } else if (wcscmp(argv[i], L"--gpu") == 0 && i + 1 < argc) {
            WideCharToMultiByte(CP_UTF8, 0, argv[++i], -1, gpu, sizeof gpu - 1, NULL, NULL);
        } else if (wcscmp(argv[i], L"--version") == 0) {
            ask = 1;
        } else if (argv[i][0] != L'-' && !folder) {
            folder = argv[i];
        } else {
            return usage(title);
        }
    }
    if (!folder && !ask)
        return usage(title);
    network = network_read(&bytes);
    if (!network)
        return 1;
    maker = nv2a_vk_hash(network, (uint32_t)bytes) ^ WAY;
    version = version_of(maker, leave);
    if (ask) {
        printf("version %016llx\n", (unsigned long long)version);
        return 0;
    }

    began = now_s();
    printf("Looking for %s's textures...\n", title);
    t = textures_find(folder, skip, leave, look, &count);
    if (!count) {
        fprintf(stderr, "%ls: no textures there. It has to be the game's unpacked files.\n",
                folder);
        return 1;
    }
    why = set_open(maker);
    if (why) {
        fprintf(stderr, "%s: cannot be made, there is no folder to keep them in\n", why);
        return 1;
    }
    all = count;
    if (!set_total(all, 0)) {
        fprintf(stderr, "The files cannot be written, is the disk full?\n");
        return 1;
    }
    for (; leave && *leave; leave++)
        set_drop(*leave);               /* made before it was listed */
    kept = made_before(t, &count);
    printf("%u textures, %u of them made before (%.1f s)\n", all, kept, now_s() - began);
    if (!count)
        return set_total(all, version) ? 0 : 1;
    why = net_open(network, bytes, *gpu ? gpu : NULL);
    if (why) {
        fprintf(stderr, "%s\n", why);
        return 1;
    }
    printf("On the %s\n", net_gpu());

    /* Beside whatever else the computer does. */
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    why = textures_make(t, count, &written, &failed);
    printf("%u textures made in %.0f s", written, now_s() - began);
    if (failed)
        printf(", %u could not be", failed);
    printf("\n");
    if (why)
        fprintf(stderr, "Stopped before the end: %s. Started again, it goes on from here.\n", why);
    return !why && !failed && set_total(all, version) ? 0 : 1;
}
