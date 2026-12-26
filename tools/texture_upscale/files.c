/* What the games' programs share (files.h), and textures under D3D's resource header
 * (prebuild.h). */
#include "files.h"
#include "nv2a_vk_tex.h"
#include "prebuild.h"

/* 16 if v is no power of two. */
static uint32_t power(uint32_t v)
{
    uint32_t n = 0;

    while (n < 16 && 1u << n != v)
        n++;
    return n;
}

uint32_t texture_format(uint32_t color, uint32_t levels, uint32_t width, uint32_t height)
{
    const uint32_t u = power(width), v = power(height);

    if (u > 12 || v > 12 || !levels || levels > (u > v ? u : v) + 1)
        return 0;
    return 0x28 | color << 8 | levels << 16 | u << 20 | v << 24;    /* 2D, no border */
}

size_t texture_level_bytes(uint32_t color, uint32_t width, uint32_t height)
{
    const size_t blocks = (size_t)((width + 3) / 4) * ((height + 3) / 4);

    return color == 0x0C ? 8 * blocks : color == 0x0E || color == 0x0F ? 16 * blocks
         : (size_t)width * height * (color == 0x0B ? 1 : 4);
}

uint64_t data_hash(const void *data, uint32_t bytes)
{
    return nv2a_vk_hash(data, bytes);
}

/* ---- resources ----------------------------------------------------------- */

/*   0  one reference, and what it is
 *   4  where its texels or colours are, from the header
 *   8  0 (its lock)
 *  12  a texture's format word */
#define TEXTURE 0x00040001u
#define PALETTE 0x00030001u

static int is_texture(const uint8_t *file, size_t bytes, size_t at)
{
    return bytes - at >= 20 && word_at(file + at) == TEXTURE && word_at(file + at + 8) == 0;
}

void prebuild_resources(const uint8_t *file, size_t bytes)
{
    size_t at, texels, size, q;

    if (bytes < 20)
        return;
    for (at = 0; at <= bytes - 20; at += 4) {
        const uint32_t format = is_texture(file, bytes, at) ? word_at(file + at + 12) : 0;

        if (!format)
            continue;
        texels = at + word_at(file + at + 4);
        if ((format >> 8 & 0xFF) != 0x0B) {
            prebuild_texture(format, texels, PREBUILD_NO_PALETTE);
            continue;
        }
        size = prebuild_texture(format, texels, bytes);     /* no palette yet: its size */
        if (!size)
            continue;
        for (q = texels + size; q <= bytes - 12 && !is_texture(file, bytes, q); q += 4)
            if (word_at(file + q) == PALETTE && word_at(file + q + 8) == 0)
                prebuild_texture(format, texels, at + word_at(file + q + 4));
    }
}
