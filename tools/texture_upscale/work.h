/* What the parts of the program share: find.c, make.c and prebuild.c (prebuild.h). */
#ifndef TEXTURE_UPSCALE_WORK_H
#define TEXTURE_UPSCALE_WORK_H

#include "nv2a_vk_tex.h"
#include "nv2a_vk_upscaled.h"
#include "prebuild.h"

typedef struct {
    uint64_t id;
    uint32_t file, color, pitch, order;
    size_t texels, palette;
    Nv2aVkTexInfo info;
} Texture;

/* The file for it: twice the size, and the title's own levels below that. */
Nv2aVkUpscaled upscaled_of(const Texture *t);

/* Room for one more than `count` of `size` bytes each; ends the program without memory. */
void *grown(void *old, uint32_t count, uint32_t *room, size_t size);

/* ---- find.c -------------------------------------------------------------- */

#define LOOK 2u                 /* how they are found: another, a set is looked through again */

/* Every texture in the folder's files that is to be made, each once: prebuild_main's
 * arguments. */
Texture *textures_find(const wchar_t *folder, const char *const *skip, const uint64_t *leave,
                       PrebuildLook look, uint32_t *count);

/* Its bytes as they are in the file, all levels (info.guest_bytes), and its colours if it has
 * a palette. 0: they cannot be read. Any thread. */
int texture_read(const Texture *t, uint8_t *guest, uint32_t palette[256]);

/* ---- make.c -------------------------------------------------------------- */

#define WAY 9u                  /* how a picture is made of the network's: another, another maker */

/* Makes them all, after net_open() and set_open(), and says how far it is. How many were
 * written, and how many could not be. NULL, or why it stopped before the end. */
const char *textures_make(const Texture *t, uint32_t count, uint32_t *written, uint32_t *failed);

double now_s(void);

#endif
