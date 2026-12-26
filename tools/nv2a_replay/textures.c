/* --textures: the title's textures as files, and how they are sampled (nv2a-replay.md). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk.h"
#include "replay.h"

static const char *s_out;               /* the folder */
static uint32_t s_seen;
static int s_failed;

/* How a texture was sampled: a line of textures.txt. */
typedef struct { uint64_t id; uint32_t address, filter, draws, depth_draws; } Use;
static Use *s_uses;
static uint32_t s_use_count, s_use_room;

/* "XTEX", width, height, levels, block, and the texels as Nv2aVkTitleTexture has them. */
static void save(const Nv2aVkTitleTexture *t)
{
    uint32_t head[5] = { 0x58455458u, t->width, t->height, t->levels, t->block };
    char name[1024];
    FILE *f;
    int ok;

    snprintf(name, sizeof name, "%s/%016llx.tex", s_out, (unsigned long long)t->id);
    f = fopen(name, "wb");
    ok = f && fwrite(head, sizeof head, 1, f) == 1 && fwrite(t->texels, t->bytes, 1, f) == 1;

    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok && !s_failed++)
        fprintf(stderr, "%s: cannot write its textures\n", s_out);
}

static void upload(const Nv2aVkTitleTexture *t)
{
    s_seen++;
    save(t);
}

static void sampled(uint64_t id, uint32_t address, uint32_t filter, int depth_test)
{
    uint32_t i;

    for (i = 0; i < s_use_count; i++)
        if (s_uses[i].id == id && s_uses[i].address == address && s_uses[i].filter == filter)
            break;
    if (i == s_use_count) {
        if (i == s_use_room) {
            Use *more = (Use *)realloc(s_uses, (s_use_room += 256) * sizeof *more);

            if (!more)
                exit(2);
            s_uses = more;
        }
        memset(&s_uses[i], 0, sizeof s_uses[i]);
        s_uses[i].id = id;
        s_uses[i].address = address;
        s_uses[i].filter = filter;
        s_use_count++;
    }
    s_uses[i].draws++;
    s_uses[i].depth_draws += depth_test != 0;
}

static const Nv2aVkTextureHooks s_hooks = { upload, sampled };

void textures_out(const char *folder) { s_out = folder; }
int textures_on(void) { return s_out != NULL; }
void textures_start(void)
{
    if (textures_on())
        nv2a_vk_texture_hooks(&s_hooks);
}

int textures_end(void)
{
    char name[1024];
    uint32_t i;
    FILE *f;

    if (!textures_on())
        return 1;
    printf("textures: %u uploads\n", s_seen);
    snprintf(name, sizeof name, "%s/textures.txt", s_out);
    f = fopen(name, "w");
    for (i = 0; f && i < s_use_count; i++)
        fprintf(f, "%016llx %08x %08x %u %u\n", (unsigned long long)s_uses[i].id,
                s_uses[i].address, s_uses[i].filter, s_uses[i].draws, s_uses[i].depth_draws);
    if (!f || fclose(f) != 0) {
        fprintf(stderr, "cannot write %s\n", name);
        s_failed = 1;
    }
    return !s_failed;
}
