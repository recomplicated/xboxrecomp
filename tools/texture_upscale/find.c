/* Where a game's textures are in its files (prebuild.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "platform/xr_settings.h"
#include "work.h"

#define SMALLEST 16u            /* the sides the renderer enlarges */
#define LARGEST 1024u
#define UNPACKED UINT32_MAX     /* a Texture's file: p.unpacked */

static struct {
    wchar_t **file;             /* the game's, by number */
    uint32_t files, file_room;
    const uint8_t *now;         /* the one being looked at */
    size_t now_bytes;
    int now_unpacked;           /* it is not the file's own bytes */
    HANDLE unpacked;            /* the textures of such, or NULL: none yet */
    uint64_t unpacked_bytes;

    Texture *t;
    uint32_t count, room;
    uint64_t *known;            /* a table of ids, 0 where empty */
    uint32_t known_room, distinct;
    const uint64_t *leave;      /* ids, 0 after the last */
} p;

void *grown(void *old, uint32_t count, uint32_t *room, size_t size)
{
    if (count < *room)
        return old;
    *room = *room ? 2 * *room : 1024;
    old = realloc(old, *room * size);
    if (!old) {
        fprintf(stderr, "no memory\n");
        exit(1);
    }
    return old;
}

/* ---- textures of packed files -------------------------------------------- */

static int at_place(HANDLE f, uint64_t at, void *bytes, size_t n, int write)
{
    OVERLAPPED o = { 0 };
    DWORD done = 0;

    o.Offset = (DWORD)at;
    o.OffsetHigh = (DWORD)(at >> 32);
    return (write ? WriteFile(f, bytes, (DWORD)n, &done, &o) : ReadFile(f, bytes, (DWORD)n, &done, &o))
        && done == n;
}

/* Beside the files to come, where there is room for them. Windows deletes it however this
 * ends. */
static void unpacked_open(void)
{
    char folder[1024];
    wchar_t path[1100];

    nv2a_vk_upscaled_folder(folder, sizeof folder);
    if (folder[0])
        xr_folder_make(folder);
    if (!MultiByteToWideChar(CP_UTF8, 0, folder, -1, path, 1024))
        path[0] = 0;
    wcscat(path, L"unpacked.tmp");
    p.unpacked = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
}

/* Where they are now. */
static uint64_t unpacked_keep(const uint8_t *bytes, size_t n)
{
    const uint64_t at = p.unpacked_bytes;

    if (!p.unpacked)
        unpacked_open();
    if (p.unpacked == INVALID_HANDLE_VALUE || !at_place(p.unpacked, at, (void *)bytes, n, 1)) {
        fprintf(stderr, "The unpacked textures cannot be written, is the disk full?\n");
        exit(1);
    }
    p.unpacked_bytes += n;
    return at;
}

void prebuild_unpacked(const uint8_t *data, size_t bytes)
{
    p.now = data;
    p.now_bytes = bytes;
    p.now_unpacked = 1;
}

/* ---- finding them -------------------------------------------------------- */

static int left_alone(uint64_t id)
{
    const uint64_t *l = p.leave;

    while (l && *l && *l != id)
        l++;
    return l && *l;
}

/* 1 if it was not known yet. */
static int known_add(uint64_t id)
{
    uint32_t i;

    if (2 * (p.distinct + 1) > p.known_room) {
        const uint32_t was = p.known_room;
        uint64_t *old = p.known;

        p.known_room = was ? 2 * was : 8192;
        p.known = (uint64_t *)calloc(p.known_room, sizeof *p.known);
        if (!p.known)
            exit(1);
        p.distinct = 0;
        for (i = 0; i < was; i++)
            if (old[i])
                known_add(old[i]);
        free(old);
    }
    for (i = (uint32_t)(id ^ id >> 32) & (p.known_room - 1); p.known[i];
         i = (i + 1) & (p.known_room - 1))
        if (p.known[i] == id)
            return 0;
    p.known[i] = id;
    p.distinct++;
    return 1;
}

static size_t found(const Nv2aBatchTexture *b, uint32_t format_word, int linear, size_t texels,
                    size_t palette)
{
    const uint32_t color = b->t.color;
    Nv2aVkTexInfo i;
    Texture *t;
    uint64_t hash;

    if (!nv2a_vk_tex_info(b, format_word, 0, &i) || i.linear != linear
        || texels > p.now_bytes || i.guest_bytes > p.now_bytes - texels)
        return 0;
    if (i.faces != 1 || i.format > NV2A_VK_BC3 || i.width < SMALLEST || i.height < SMALLEST
        || i.width > LARGEST || i.height > LARGEST)
        return i.guest_bytes;
    hash = nv2a_vk_hash(p.now + texels, i.guest_bytes);
    if (color == 0x0B) {
        if (palette > p.now_bytes || p.now_bytes - palette < 1024)
            return i.guest_bytes;
        hash ^= nv2a_vk_hash(p.now + palette, 1024) * 3;
    }
    hash = nv2a_vk_upscaled_id(hash, color, i.levels, i.width, i.height);
    if (!hash || left_alone(hash) || !known_add(hash))
        return i.guest_bytes;
    p.t = (Texture *)grown(p.t, p.count, &p.room, sizeof *p.t);
    t = &p.t[p.count];
    memset(t, 0, sizeof *t);
    t->id = hash;
    t->file = p.files - 1;
    t->color = color;
    t->pitch = b->t.pitch;
    t->order = p.count++;
    t->texels = texels;
    t->palette = palette;
    t->info = i;
    if (p.now_unpacked) {
        t->file = UNPACKED;
        t->texels = unpacked_keep(p.now + texels, i.guest_bytes);
        if (palette != PREBUILD_NO_PALETTE)
            t->palette = unpacked_keep(p.now + palette, 1024);
    }
    return i.guest_bytes;
}

size_t prebuild_texture(uint32_t format_word, size_t texels, size_t palette)
{
    Nv2aBatchTexture b;

    memset(&b, 0, sizeof b);
    b.valid = 1;
    b.cube = format_word >> 2 & 1;
    b.t.color = format_word >> 8 & 0xFF;
    b.t.levels = format_word >> 16 & 15;
    b.t.width = 1u << (format_word >> 20 & 15);
    b.t.height = 1u << (format_word >> 24 & 15);
    if ((format_word >> 4 & 15) != 2 || !(format_word & 8) || !b.t.levels)
        return 0;
    return found(&b, format_word, 0, texels, palette);
}

size_t prebuild_linear(uint32_t color, uint32_t width, uint32_t height, uint32_t pitch,
                       size_t texels)
{
    Nv2aBatchTexture b;

    memset(&b, 0, sizeof b);
    b.valid = 1;
    b.t.color = color;
    b.t.levels = 1;
    b.t.width = width;
    b.t.height = height;
    b.t.pitch = pitch;
    return found(&b, 0x28, 1, texels, PREBUILD_NO_PALETTE);
}

static int skipped(const wchar_t *name, const char *const *skip)
{
    const size_t n = wcslen(name);
    size_t i, m;

    for (; *skip; skip++) {
        m = strlen(*skip);
        for (i = 0; n >= m && i < m; i++)
            if ((name[n - m + i] | 32) != ((*skip)[i] | 32))
                break;
        if (n >= m && i == m)
            return 1;
    }
    return 0;
}

static uint8_t *file_read(const wchar_t *path, size_t *bytes)
{
    FILE *f = _wfopen(path, L"rb");
    uint8_t *b = NULL;
    long long n;

    if (!f)
        return NULL;
    n = _fseeki64(f, 0, SEEK_END) == 0 ? _ftelli64(f) : -1;
    if (n >= 0 && _fseeki64(f, 0, SEEK_SET) == 0 && (b = (uint8_t *)malloc((size_t)n + 1)) != NULL
        && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *bytes = (size_t)n;
    return b;
}

static void folder_look(const wchar_t *folder, const char *const *skip, PrebuildLook look)
{
    const size_t n = wcslen(folder);
    WIN32_FIND_DATAW d;
    wchar_t *path = (wchar_t *)malloc((n + MAX_PATH + 3) * sizeof *path);
    HANDLE h;

    if (!path)
        return;
    swprintf(path, n + MAX_PATH + 3, L"%ls\\*", folder);
    h = FindFirstFileW(path, &d);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(d.cFileName, L".") == 0 || wcscmp(d.cFileName, L"..") == 0)
                continue;
            swprintf(path, n + MAX_PATH + 3, L"%ls\\%ls", folder, d.cFileName);
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                folder_look(path, skip, look);
            } else if (!skipped(d.cFileName, skip)) {
                uint8_t *all = file_read(path, &p.now_bytes);

                if (!all) {
                    fprintf(stderr, "%ls: cannot be read, left out\n", path);
                    continue;
                }
                p.file = (wchar_t **)grown(p.file, p.files, &p.file_room, sizeof *p.file);
                p.file[p.files++] = _wcsdup(path);
                p.now = all;
                p.now_unpacked = 0;
                look(all, p.now_bytes);
                free(all);
            }
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    free(path);
}

int texture_read(const Texture *t, uint8_t *guest, uint32_t palette[256])
{
    const int one = t->palette == PREBUILD_NO_PALETTE;
    FILE *f;
    int ok;

    if (t->file == UNPACKED)
        return at_place(p.unpacked, t->texels, guest, t->info.guest_bytes, 0)
            && (one || at_place(p.unpacked, t->palette, palette, 1024, 0));
    f = _wfopen(p.file[t->file], L"rb");
    ok = f && _fseeki64(f, (long long)t->texels, SEEK_SET) == 0
      && fread(guest, 1, t->info.guest_bytes, f) == t->info.guest_bytes
      && (one || (_fseeki64(f, (long long)t->palette, SEEK_SET) == 0
                  && fread(palette, 1, 1024, f) == 1024));
    if (f)
        fclose(f);
    return ok;
}

Texture *textures_find(const wchar_t *folder, const char *const *skip, const uint64_t *leave,
                       PrebuildLook look, uint32_t *count)
{
    p.leave = leave;
    folder_look(folder, skip, look);
    *count = p.count;
    return p.t;
}
