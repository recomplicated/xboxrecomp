/* The larger textures made: read, through the network a sheet at a time, and written. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "colours.h"
#include "net.h"
#include "set.h"
#include "work.h"

#define PAD 36u                 /* what the network sees around a tile: it reaches 34 */
#define TILE 256u               /* a tile's side */
#define AHEAD 64u               /* textures read before their turn */
#define THREADS_MOST 8u

/* One that is worked on. */
typedef struct {
    Texture t;
    volatile LONG ready;        /* 1, or -1 if it could not be read */
    uint8_t *all;               /* the larger one's levels: its own largest is still to come */
    uint32_t *seen[2];          /* colours and transparency, with PAD around them */
    uint32_t left;              /* tiles not back from the card */
    int wrap_x, wrap_y;         /* it goes on past its edge */
} Job;

typedef struct { Job *of; uint32_t pass, x, y, w, h, at_x, at_y; } Tile;

static struct {
    Job *job;
    uint32_t count;

    SRWLOCK lock;
    CONDITION_VARIABLE more, readied;
    uint32_t next, taken;       /* to be read next; whose turn it is on the card */
    Job **finish;               /* back from the card, to be written */
    uint32_t finish_first, finish_count;
    int no_more, stop, unwritten;
    uint32_t written, failed;
    double work, worked;        /* texels the network sees, of all of them and of those written */
} p = { .lock = SRWLOCK_INIT, .more = CONDITION_VARIABLE_INIT,
        .readied = CONDITION_VARIABLE_INIT };

/* The largest come first, so counting textures would promise far too long. */
static double work_of(const Texture *t)
{
    return (double)(t->info.width + 2 * PAD) * (t->info.height + 2 * PAD);
}

/* ---- one of them --------------------------------------------------------- */

Nv2aVkUpscaled upscaled_of(const Texture *t)
{
    const Nv2aVkUpscaled k = { t->id, 2 * t->info.width, 2 * t->info.height,
                               t->info.levels + 1, 0, 0 };

    return k;
}

/* A block of BC1 to BC3 as 4 x 4 texels of RGBA. */
static void block_decode(const uint8_t *b, Nv2aVkTexFormat format, uint8_t out[16][4])
{
    const uint8_t *c = format == NV2A_VK_BC1 ? b : b + 8;
    const uint32_t c0 = c[0] | (uint32_t)c[1] << 8, c1 = c[2] | (uint32_t)c[3] << 8;
    const int four = c0 > c1 || format != NV2A_VK_BC1;
    uint32_t color[4][4], alpha[8], i, k;

    for (i = 0; i < 2; i++) {
        const uint32_t v = i ? c1 : c0, r = v >> 11, g = v >> 5 & 63, l = v & 31;

        color[i][0] = r << 3 | r >> 2;
        color[i][1] = g << 2 | g >> 4;
        color[i][2] = l << 3 | l >> 2;
        color[i][3] = 255;
    }
    for (k = 0; k < 3; k++) {
        const uint32_t u = color[0][k], v = color[1][k];

        color[2][k] = four ? (2 * u + v + 1) / 3 : (u + v) / 2;
        color[3][k] = four ? (u + 2 * v + 1) / 3 : 0;
    }
    color[2][3] = 255;
    color[3][3] = four ? 255 : 0;
    for (i = 0; i < 16; i++)
        for (k = 0; k < 4; k++)
            out[i][k] = (uint8_t)color[c[4 + i / 4] >> i % 4 * 2 & 3][k];
    if (format == NV2A_VK_BC2) {
        for (i = 0; i < 16; i++)
            out[i][3] = (uint8_t)((b[i / 2] >> i % 2 * 4 & 15) * 17);
    } else if (format == NV2A_VK_BC3) {
        uint64_t bits = 0;

        alpha[0] = b[0];
        alpha[1] = b[1];
        for (i = 1; i < 7; i++)
            alpha[i + 1] = b[0] > b[1] ? ((7 - i) * b[0] + i * b[1] + 3) / 7
                         : i < 5 ? ((5 - i) * b[0] + i * b[1] + 2) / 5 : i == 5 ? 0 : 255;
        for (i = 0; i < 6; i++)
            bits |= (uint64_t)b[2 + i] << 8 * i;
        for (i = 0; i < 16; i++)
            out[i][3] = (uint8_t)alpha[bits >> 3 * i & 7];
    }
}

/* The title's levels as RGBA, one after the other. */
static void levels_decode(const Texture *t, const uint8_t *guest, const uint32_t *palette,
                          uint8_t *host, uint8_t *out)
{
    const Nv2aVkTexInfo *i = &t->info;
    uint32_t level, x, y, k;

    nv2a_vk_tex_decode(guest, palette, t->color, t->pitch, 0, i, host);
    for (level = 0; level < i->levels; level++) {
        const uint32_t w = i->width >> level ? i->width >> level : 1;
        const uint32_t h = i->height >> level ? i->height >> level : 1;
        const uint8_t *from = host + nv2a_vk_tex_level_offset(i, 0, level);

        if (i->format == NV2A_VK_BGRA8) {
            for (k = 0; k < w * h; k++) {
                out[4 * k] = from[4 * k + 2];
                out[4 * k + 1] = from[4 * k + 1];
                out[4 * k + 2] = from[4 * k];
                out[4 * k + 3] = from[4 * k + 3];
            }
        } else {
            for (y = 0; y < h; y += 4)
                for (x = 0; x < w; x += 4) {
                    uint8_t block[16][4];

                    block_decode(from, i->format, block);
                    from += i->format == NV2A_VK_BC1 ? 8 : 16;
                    for (k = 0; k < 16; k++)
                        if (y + k / 4 < h && x + k % 4 < w)
                            memcpy(out + ((y + k / 4) * w + x + k % 4) * 4, block[k], 4);
                }
        }
        out += (size_t)w * h * 4;
    }
}

/* Whether the picture goes on past its edge, across (dx 1) or down: the step over it is
 * like the steps beside it. The game says so only when it draws. */
static int wraps(const uint8_t *a, uint32_t w, uint32_t h, int dx)
{
    const uint32_t n = dx ? w : h, other = dx ? h : w, step = dx ? 4 : 4 * w,
                   along = dx ? 4 * w : 4;
    uint64_t over = 0, beside = 0;
    uint32_t i, k;

    for (i = 0; i < other; i++)
        for (k = 0; k < 3; k++) {
            const uint8_t *q = a + (size_t)i * along + k;

            over += (uint64_t)abs(q[0] - q[(size_t)(n - 1) * step]);
            beside += (uint64_t)abs(q[step] - q[0])
                    + (uint64_t)abs(q[(size_t)(n - 1) * step] - q[(size_t)(n - 2) * step]);
        }
    return over <= beside + 2ull * other * 3;
}

static uint32_t past(int32_t at, uint32_t size, int wrap)
{
    return wrap ? (uint32_t)(at + (int32_t)size) % size
                : at < 0 ? 0 : at >= (int32_t)size ? size - 1 : (uint32_t)at;
}

/* Reads it, and lays it out as the network is to see it. */
static int texture_ready(Job *j)
{
    const uint32_t w = j->t.info.width, h = j->t.info.height, row = w + 2 * PAD;
    const Nv2aVkUpscaled k = upscaled_of(&j->t);
    const size_t larger = (size_t)k.width * k.height * 4;
    uint8_t *guest = (uint8_t *)malloc(j->t.info.guest_bytes);
    uint8_t *host = (uint8_t *)malloc(j->t.info.host_bytes);
    uint32_t palette[256], x, y, pass;
    int ok, alpha = 0;
    uint8_t *filled = NULL;
    const uint8_t *a;

    memset(palette, 0, sizeof palette);
    ok = guest && host && texture_read(&j->t, guest, palette)
      && (j->all = (uint8_t *)malloc(nv2a_vk_upscaled_bytes(k.width, k.height, k.levels)));
    if (ok) {
        levels_decode(&j->t, guest, palette, host, j->all + larger);
        a = j->all + larger;
        for (x = 1; x < w * h && !alpha; x++)
            alpha = a[4 * x + 3] != a[3];
        j->wrap_x = !j->t.info.linear && wraps(a, w, h, 1);   /* those cannot repeat */
        j->wrap_y = !j->t.info.linear && wraps(a, w, h, 0);
        filled = own_filled(a, w, h);
        ok = filled != NULL;
        for (pass = 0; ok && pass < 1u + (uint32_t)alpha; pass++) {
            uint32_t *to = j->seen[pass] = (uint32_t *)malloc((size_t)row * (h + 2 * PAD) * 4);

            ok = to != NULL;
            for (y = 0; ok && y < h + 2 * PAD; y++) {
                const uint8_t *line = filled + (size_t)past((int32_t)(y - PAD), h, j->wrap_y) * w * 4;

                for (x = 0; x < row; x++) {
                    const uint8_t *q = line + 4 * past((int32_t)(x - PAD), w, j->wrap_x);

                    *to++ = pass ? q[3] * 0x010101u | 0xFF000000u
                                 : q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | 0xFF000000u;
                }
            }
        }
        j->left = ((w + TILE - 1) / TILE) * ((h + TILE - 1) / TILE) * (1u + (uint32_t)alpha);
        if (!alpha)                     /* the same all over: it stays */
            for (x = 0; x < k.width * k.height; x++)
                j->all[4 * x + 3] = a[3];
    }
    free(filled);
    free(guest);
    free(host);
    return ok;
}

static void texture_free(Job *j)
{
    free(j->all);
    free(j->seen[0]);
    free(j->seen[1]);
    j->all = NULL;
    j->seen[0] = j->seen[1] = NULL;
}

static void texture_write(Job *j)
{
    const Nv2aVkUpscaled k = upscaled_of(&j->t);
    const int ok = own_colours(j->all, j->all + (size_t)k.width * k.height * 4, j->t.info.width,
                               j->t.info.height, j->wrap_x, j->wrap_y)
                && set_write(&k, j->all);

    texture_free(j);
    AcquireSRWLockExclusive(&p.lock);
    if (ok) {
        p.written++;
        p.worked += work_of(&j->t);
    } else {                            /* the disk is full, or the like */
        p.failed++;
        p.unwritten = p.stop = 1;
    }
    ReleaseSRWLockExclusive(&p.lock);
}

/* Reads textures a little ahead of the card, and writes what comes back from it. */
static DWORD WINAPI worker(void *arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&p.lock);
    for (;;) {
        if (p.finish_count) {
            Job *j = p.finish[p.finish_first++];

            p.finish_count--;
            ReleaseSRWLockExclusive(&p.lock);
            texture_write(j);
            AcquireSRWLockExclusive(&p.lock);
        } else if (p.next < p.count && p.next < p.taken + AHEAD && !p.stop) {
            Job *j = &p.job[p.next++];
            int ok;

            ReleaseSRWLockExclusive(&p.lock);
            ok = texture_ready(j);
            AcquireSRWLockExclusive(&p.lock);
            j->ready = ok ? 1 : -1;
            WakeAllConditionVariable(&p.readied);
        } else if (p.no_more) {
            break;
        } else {
            SleepConditionVariableSRW(&p.more, &p.lock, INFINITE, 0);
        }
    }
    ReleaseSRWLockExclusive(&p.lock);
    return 0;
}

/* ---- the card ------------------------------------------------------------ */

static struct {
    Tile *tile[NET_SHEETS];
    uint32_t tiles[NET_SHEETS], room[NET_SHEETS];
    uint32_t now, x, y, row;            /* the sheet being filled, and where */
    int under_way[NET_SHEETS];
    double began, said;
} c;

double now_s(void)
{
    LARGE_INTEGER t, f;

    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart / (double)f.QuadPart;
}

static void progress(uint32_t done, uint32_t all)
{
    const double t = now_s();
    const int left = done ? (int)((t - c.began) / p.worked * (p.work - p.worked) + 0.5) : 0;

    if (!done || t - c.said < 1.0)
        return;
    c.said = t;
    if (t - c.began < 3.0) {            /* too early to tell */
        printf("%u of %u textures\n", done, all);
        return;
    }
    printf("%u of %u textures, about %d:%02d left\n", done, all, left / 60, left % 60);
}

/* The larger tiles out of a sheet that is done. 0: the card failed. */
static int sheet_back(uint32_t n)
{
    const uint32_t wide = net_side() * 2;
    const uint32_t *from = net_done(n);
    uint32_t i, x, y;

    c.under_way[n] = 0;
    if (!from)
        return 0;
    for (i = 0; i < c.tiles[n]; i++) {
        const Tile *q = &c.tile[n][i];
        Job *j = q->of;
        const uint32_t row = j->t.info.width * 2;

        for (y = 0; y < 2 * q->h; y++) {
            const uint32_t *f = from + (size_t)(2 * (q->at_y + PAD) + y) * wide + 2 * (q->at_x + PAD);
            uint8_t *to = j->all + ((size_t)(2 * q->y + y) * row + 2 * q->x) * 4;

            for (x = 0; x < 2 * q->w; x++, f++, to += 4) {
                const uint32_t r = *f & 255, g = *f >> 8 & 255, b = *f >> 16 & 255;

                if (q->pass) {
                    to[3] = (uint8_t)((r + g + b + 1) / 3);
                } else {
                    to[0] = (uint8_t)r;
                    to[1] = (uint8_t)g;
                    to[2] = (uint8_t)b;
                }
            }
        }
        if (--j->left == 0) {
            AcquireSRWLockExclusive(&p.lock);
            p.finish[p.finish_first + p.finish_count++] = j;
            ReleaseSRWLockExclusive(&p.lock);
            WakeConditionVariable(&p.more);
        }
    }
    c.tiles[n] = 0;
    return 1;
}

/* The one being filled goes, and the next is made free. */
static int sheet_go(void)
{
    if (!net_go(c.now))
        return 0;
    c.under_way[c.now] = 1;
    c.now = (c.now + 1) % NET_SHEETS;
    c.x = c.y = c.row = 0;
    return !c.under_way[c.now] || sheet_back(c.now);
}

static int tile_place(Job *j, uint32_t pass, uint32_t x, uint32_t y)
{
    const uint32_t side = net_side(), from_row = j->t.info.width + 2 * PAD;
    const uint32_t w = j->t.info.width - x < TILE ? j->t.info.width - x : TILE;
    const uint32_t h = j->t.info.height - y < TILE ? j->t.info.height - y : TILE;
    const uint32_t all_w = w + 2 * PAD, all_h = h + 2 * PAD;
    uint32_t i;
    Tile *q;

    if (c.x + all_w > side || (c.x && all_h != c.row)) {
        c.x = 0;
        c.y += c.row;
        c.row = 0;
    }
    if (c.y + all_h > side && !sheet_go())
        return 0;
    for (i = 0; i < all_h; i++)
        memcpy(net_sheet(c.now) + (size_t)(c.y + i) * side + c.x,
               j->seen[pass] + (size_t)(y + i) * from_row + x, all_w * 4);
    c.tile[c.now] = (Tile *)grown(c.tile[c.now], c.tiles[c.now], &c.room[c.now], sizeof *q);
    q = &c.tile[c.now][c.tiles[c.now]++];
    q->of = j;
    q->pass = pass;
    q->x = x;
    q->y = y;
    q->w = w;
    q->h = h;
    q->at_x = c.x;
    q->at_y = c.y;
    c.x += all_w;
    c.row = all_h > c.row ? all_h : c.row;
    return 1;
}

static int all_through(void)
{
    uint32_t n, pass, x, y;
    int ok = 1;

    c.began = now_s();
    for (n = 0; ok && n < p.count; n++) {
        Job *j = &p.job[n];

        AcquireSRWLockExclusive(&p.lock);
        p.taken = n;
        WakeAllConditionVariable(&p.more);
        while (!j->ready && !p.stop)
            SleepConditionVariableSRW(&p.readied, &p.lock, INFINITE, 0);
        if (j->ready < 0)
            p.failed++;
        ok = !p.stop;
        progress(p.written, p.count);
        ReleaseSRWLockExclusive(&p.lock);
        if (!ok || j->ready < 0)
            continue;
        for (pass = 0; pass < 2 && j->seen[pass]; pass++)
            for (y = 0; y < j->t.info.height; y += TILE)
                for (x = 0; x < j->t.info.width; x += TILE)
                    if (ok && !tile_place(j, pass, x, y))
                        ok = 0;
        free(j->seen[0]);
        free(j->seen[1]);
        j->seen[0] = j->seen[1] = NULL;
    }
    if (ok && c.tiles[c.now])
        ok = sheet_go();
    for (n = 0; n < NET_SHEETS; n++, c.now = (c.now + 1) % NET_SHEETS)
        if (c.under_way[c.now])
            ok = sheet_back(c.now) && ok;
    return ok;
}

/* The largest first: textures of a height side by side fill the sheets. */
static int by_size(const void *a, const void *b)
{
    const Texture *s = &((const Job *)a)->t, *t = &((const Job *)b)->t;

    if (s->info.height != t->info.height)
        return s->info.height > t->info.height ? -1 : 1;
    if (s->info.width != t->info.width)
        return s->info.width > t->info.width ? -1 : 1;
    return s->order < t->order ? -1 : 1;
}

/* How many threads there are for it now. */
static uint32_t workers_start(HANDLE thread[THREADS_MOST])
{
    SYSTEM_INFO si;
    uint32_t n, wanted;

    GetSystemInfo(&si);
    wanted = si.dwNumberOfProcessors > 3 ? si.dwNumberOfProcessors - 2 : 1;
    if (wanted > THREADS_MOST)
        wanted = THREADS_MOST;
    for (n = 0; n < wanted; n++)
        if (!(thread[n] = CreateThread(NULL, 0, worker, NULL, 0, NULL)))
            break;
    return n;
}

const char *textures_make(const Texture *t, uint32_t count, uint32_t *written, uint32_t *failed)
{
    HANDLE thread[THREADS_MOST];
    uint32_t n, threads;
    int ok;

    p.job = (Job *)calloc(count, sizeof *p.job);
    p.finish = (Job **)calloc(count, sizeof *p.finish);
    if (!p.job || !p.finish)
        return "no memory";
    p.count = count;
    for (n = 0; n < count; n++) {
        p.job[n].t = t[n];
        p.work += work_of(&t[n]);
    }
    qsort(p.job, count, sizeof *p.job, by_size);
    threads = workers_start(thread);
    if (!threads)
        return "no threads";
    ok = all_through();
    AcquireSRWLockExclusive(&p.lock);
    p.no_more = 1;
    if (!ok)
        p.stop = 1;
    ReleaseSRWLockExclusive(&p.lock);
    WakeAllConditionVariable(&p.more);
    WaitForMultipleObjects(threads, thread, TRUE, INFINITE);
    *written = p.written;
    *failed = p.failed;
    return ok ? NULL : p.unwritten ? "the files cannot be written, is the disk full?"
                                   : "the graphics card failed";
}
