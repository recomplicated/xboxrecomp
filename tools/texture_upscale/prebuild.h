/*
 * Every texture of a game drawn larger ahead of playing, as the files the renderer
 * looks for (nv2a_vk_upscaled.h). A program apart from the game: the game's
 * repository has its main(), and knows where the textures are in its files; all else is
 * here. The files hold the title's own pictures: never to be passed on.
 */
#ifndef TEXTURE_UPSCALE_PREBUILD_H
#define TEXTURE_UPSCALE_PREBUILD_H

#include <stddef.h>
#include <stdint.h>

#define PREBUILD_NO_PALETTE SIZE_MAX

/* Of a file of the game: called by prebuild_main for each, with all its contents. */
typedef void (*PrebuildLook)(const uint8_t *file, size_t bytes);

/* From PrebuildLook, a texture is there: its D3D format word (NV097_SET_TEXTURE_FORMAT's
 * layout), where its texels start and, if it has one, its palette of 256 colours. One
 * that does not fit the file, or that the renderer would not enlarge, is left out: returns
 * the bytes of its texels, 0 if it is no texture. */
size_t prebuild_texture(uint32_t format_word, size_t texels, size_t palette);

/* The same for a linear one, in rows of `pitch` bytes and of any size: its D3D format
 * (NV097_SET_TEXTURE_FORMAT_COLOR). Pictures of menus and the like are. */
size_t prebuild_linear(uint32_t color, uint32_t width, uint32_t height, uint32_t pitch,
                       size_t texels);

/* From PrebuildLook, for a file that is packed: from here to the next call or its return, the
 * offsets given to prebuild_texture are in these bytes, which it unpacked. They need to stay only
 * that long: the textures are kept in a temporary file, gone when the program ends. */
void prebuild_unpacked(const uint8_t *data, size_t bytes);

/* A PrebuildLook for files that hold uncompressed textures under the header D3D gives a
 * resource, each to be found from there. A texture of 256 colours has its palettes, with a
 * header of their own, before the next texture: a car's colours are one picture with several. */
void prebuild_resources(const uint8_t *file, size_t bytes);

/* The program. A launcher that runs it shows its lines as they come, one a second from "<n>
 * of <all> textures" on, all those still to make; ended at any time, it leaves whole files
 * and goes on from there the next time. With --version it says that of its sets, for the
 * launcher to see a set made by another (set.h). `skip`: endings of files with no textures
 * (".xmv"), NULL after the last. `leave`: textures the title must have as they are, by name
 * (a meter whose shades are how full it is), 0 after the last; NULL for none. */
int prebuild_main(const char *title, const char *const *skip, const uint64_t *leave,
                  PrebuildLook look);

#endif
