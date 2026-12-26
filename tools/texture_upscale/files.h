/* For a game's own program (prebuild.h): what most of them need to read its files. */
#ifndef TEXTURE_UPSCALE_FILES_H
#define TEXTURE_UPSCALE_FILES_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Little endian, at any address. */
static inline uint32_t half_at(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t word_at(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return v;
}

/* prebuild_texture's format word for `color` (NV097_SET_TEXTURE_FORMAT_COLOR: 0x0C, 0x0E and
 * 0x0F are DXT1, 3 and 5); 0 where a side is no power of two up to 4096, or for no levels or more
 * than it can have. */
uint32_t texture_format(uint32_t color, uint32_t levels, uint32_t width, uint32_t height);

/* Bytes of a level: DXT1, 3 and 5, 0x0B (256 colours), 32 bits for any other. */
size_t texture_level_bytes(uint32_t color, uint32_t width, uint32_t height);

/* A zlib stream (RFC 1950) unpacked: how many bytes it made; 0 if it is damaged, cut short or
 * makes more than `room`. Its checksum is not looked at, nor what comes after it. */
size_t inflate_zlib(const uint8_t *in, size_t bytes, uint8_t *out, size_t room);

/* The renderer's hash: a program knows a piece of the game's data by it, without having it. */
uint64_t data_hash(const void *data, uint32_t bytes);

#endif
