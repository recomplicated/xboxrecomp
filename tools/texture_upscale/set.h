/* The files of nv2a_vk_upscaled.h, written. */
#ifndef TEXTURE_UPSCALE_SET_H
#define TEXTURE_UPSCALE_SET_H

#include "nv2a_vk_upscaled.h"

/* Makes the folder. `maker`: of the files to come; those of another are made again. NULL,
 * or the folder that cannot be made. */
const char *set_open(uint64_t maker);

/* How many the game has, in set.txt beside them ("2830 textures"): whether they are all
 * there can then be seen by counting, without the game's files. `version`: what made them,
 * on a line of its own ("version <16 hex digits>"), only once all are its; 0 until then.
 * 0: not written. */
int set_total(uint32_t textures, uint64_t version);

/* Whether it is there, made by the same, and whole by its head and size. */
int set_has(const Nv2aVkUpscaled *k);

/* It is not to be there. */
void set_drop(uint64_t id);

/* Whole or not at all; 0: not. From several threads at once, for different ids. */
int set_write(const Nv2aVkUpscaled *k, const uint8_t *texels);

#endif
