/* The files prebuild.c makes (set.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_tex.h"
#include "platform/xr_settings.h"
#include "set.h"

static struct {
    char folder[1024];
    uint64_t maker;
} s;

const char *set_open(uint64_t maker)
{
    s.maker = maker;
    nv2a_vk_upscaled_folder(s.folder, sizeof s.folder);
    return s.folder[0] && xr_folder_make(s.folder) ? NULL : s.folder;
}

int set_total(uint32_t textures, uint64_t version)
{
    char path[sizeof s.folder + 32];
    FILE *f;
    int ok;

    snprintf(path, sizeof path, "%sset.txt", s.folder);
    f = xr_fopen(path, "wb");
    if (!f)
        return 0;
    ok = fprintf(f, "%u textures\n", textures) > 0;
    if (version)
        ok = fprintf(f, "version %016llx\n", (unsigned long long)version) > 0 && ok;
    return fclose(f) == 0 && ok;
}

static void path_of(char *out, size_t n, uint64_t id, const char *end)
{
    snprintf(out, n, "%s%016llx.xup%s", s.folder, (unsigned long long)id, end);
}

int set_has(const Nv2aVkUpscaled *k)
{
    char path[sizeof s.folder + 32];
    Nv2aVkUpscaledHead h;
    FILE *f;
    int ok;

    path_of(path, sizeof path, k->id, "");
    f = xr_fopen(path, "rb");
    if (!f)
        return 0;
    ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == NV2A_VK_UPSCALED_MAGIC
      && h.maker == s.maker && h.width == k->width && h.height == k->height
      && h.levels == k->levels && fseek(f, 0, SEEK_END) == 0
      && ftell(f) == (long)(sizeof h + h.bytes);
    fclose(f);
    return ok;
}

void set_drop(uint64_t id)
{
    char path[sizeof s.folder + 32];

    path_of(path, sizeof path, id, "");
    xr_remove(path);
}

/* ---- packing: QOI's chunks ------------------------------------------------ */

enum { INDEX = 0x00, DIFF = 0x40, LUMA = 0x80, RUN = 0xC0, RGB = 0xFE, RGBA = 0xFF };

#define PLACE(p) (((p)[0] * 3u + (p)[1] * 5u + (p)[2] * 7u + (p)[3] * 11u) & 63u)

/* At most five bytes a texel. */
static size_t pack(const uint8_t *from, size_t texels, uint8_t *out)
{
    uint8_t seen[64][4], was[4] = { 0, 0, 0, 255 }, *o = out;
    uint32_t run = 0;
    size_t i;

    memset(seen, 0, sizeof seen);
    for (i = 0; i < texels; i++, from += 4) {
        uint8_t p[4];
        uint32_t at;

        memcpy(p, from, 4);
        if (memcmp(p, was, 4) == 0) {
            if (++run == 62) {
                *o++ = (uint8_t)(RUN | (run - 1));
                run = 0;
            }
            continue;
        }
        if (run) {
            *o++ = (uint8_t)(RUN | (run - 1));
            run = 0;
        }
        at = PLACE(p);
        if (memcmp(seen[at], p, 4) == 0) {
            *o++ = (uint8_t)(INDEX | at);
        } else {
            const int r = (int8_t)(p[0] - was[0]), g = (int8_t)(p[1] - was[1]),
                      b = (int8_t)(p[2] - was[2]), rg = r - g, bg = b - g;

            memcpy(seen[at], p, 4);
            if (p[3] != was[3]) {
                *o++ = RGBA;
                memcpy(o, p, 4);
                o += 4;
            } else if (r >= -2 && r < 2 && g >= -2 && g < 2 && b >= -2 && b < 2) {
                *o++ = (uint8_t)(DIFF | (r + 2) << 4 | (g + 2) << 2 | (b + 2));
            } else if (g >= -32 && g < 32 && rg >= -8 && rg < 8 && bg >= -8 && bg < 8) {
                *o++ = (uint8_t)(LUMA | (g + 32));
                *o++ = (uint8_t)((rg + 8) << 4 | (bg + 8));
            } else {
                *o++ = RGB;
                memcpy(o, p, 3);
                o += 3;
            }
        }
        memcpy(was, p, 4);
    }
    if (run)
        *o++ = (uint8_t)(RUN | (run - 1));
    return (size_t)(o - out);
}

int set_write(const Nv2aVkUpscaled *k, const uint8_t *texels)
{
    const size_t bytes = nv2a_vk_upscaled_bytes(k->width, k->height, k->levels);
    Nv2aVkUpscaledHead h = { NV2A_VK_UPSCALED_MAGIC, k->width, k->height, k->levels, s.maker,
                             0, 0, 0 };
    char path[sizeof s.folder + 32], fresh[sizeof s.folder + 32];
    uint8_t *packed = (uint8_t *)malloc(bytes / 4 * 5);
    FILE *f;
    int ok = 0;

    if (!packed)
        return 0;
    path_of(path, sizeof path, k->id, "");
    path_of(fresh, sizeof fresh, k->id, ".new");
    h.bytes = (uint32_t)pack(texels, bytes / 4, packed);
    h.sum = nv2a_vk_hash(packed, h.bytes);
    f = xr_fopen(fresh, "wb");
    if (f) {
        ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(packed, 1, h.bytes, f) == h.bytes;
        ok = fclose(f) == 0 && ok;
        ok = ok && xr_replace(fresh, path);
        if (!ok)
            xr_remove(fresh);
    }
    free(packed);
    return ok;
}
