/*
 * The network that draws textures larger, run over whole sheets of them on a Vulkan device
 * of its own: Real-ESRGAN's small one, convolutions of 64 channels, 4 times the size
 * averaged down to 2.
 */
#ifndef TEXTURE_UPSCALE_NET_H
#define TEXTURE_UPSCALE_NET_H

#include <stddef.h>
#include <stdint.h>

#define NET_SHEETS 2            /* under way at once at most */

/* `file`: upscale.bin's contents. `gpu`: part of a card's name, or NULL for the first
 * graphics card. NULL, or why it cannot. */
const char *net_open(const uint8_t *file, size_t bytes, const char *gpu);

const char *net_gpu(void);      /* its name */
uint32_t net_side(void);        /* of a sheet, texels */

/* A sheet's texels, side x side of RGBA8, to be written while it is not under way. */
uint32_t *net_sheet(uint32_t n);

/* It goes to the card; and its picture, twice as large, until it goes again. 0, NULL: the
 * card failed. */
int net_go(uint32_t n);
const uint32_t *net_done(uint32_t n);

#endif
