/* The network's picture with the title's own colours (colours.h). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "colours.h"

#define PASSES 2                /* what clipping and the smooth step leave gets less each time */
#define SIGMA  2                /* texels: how wide a wrong colour has to be */
#define REACH  (3 * SIGMA)
#define NEAR   3                /* texels: a blur of 1, for soft() */
#define FAINT  16               /* the most alpha that is taken for none */
#define FADED  8                /* how far a colour is over its alpha by the title's rounding */

static int32_t past(int32_t i, int32_t n, int wrap)
{
    return wrap ? (i % n + n) % n : i < 0 ? 0 : i >= n ? n - 1 : i;
}

/* e, blurred. `t`: room for it. */
static void blur(float *e, float *t, int32_t w, int32_t h, int wrap_x, int wrap_y,
                 const float *weight, int32_t reach)
{
    int32_t i, x, y;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            float sum = 0;

            for (i = -reach; i <= reach; i++)
                sum += weight[i + reach] * e[y * w + past(x + i, w, wrap_x)];
            t[y * w + x] = sum;
        }
    for (i = 0; i < w * h; i++)
        e[i] = 0;
    for (y = 0; y < h; y++)
        for (i = -reach; i <= reach; i++) {
            const float *from = t + (size_t)past(y + i, h, wrap_y) * w;

            for (x = 0; x < w; x++)
                e[y * w + x] += weight[i + reach] * from[x];
        }
}

static void weights(float *weight, int32_t reach, float sigma)
{
    float sum = 0;
    int32_t i;

    for (i = -reach; i <= reach; i++)
        sum += weight[i + reach] = expf(-(float)(i * i) / (2 * sigma * sigma));
    for (i = 0; i <= 2 * reach; i++)
        weight[i] /= sum;
}

/* A channel. `s`: the larger picture's, `e`: what the title's has more, `t`: room for it. */
static void channel(uint8_t *larger, const uint8_t *own, int32_t w, int32_t h, int wrap_x,
                    int wrap_y, const float *weight, float *s, float *e, float *t)
{
    const int32_t row = 2 * w;
    int32_t i, x, y, pass;

    for (i = 0; i < 4 * w * h; i++)
        s[i] = larger[4 * i];
    for (pass = 0; pass < PASSES; pass++) {
        for (y = 0; y < h; y++) {
            const float *a = s + (size_t)2 * y * row, *b = a + row;

            for (x = 0; x < w; x++)
                e[y * w + x] = own[4 * (y * w + x)]
                             - (a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1]) * 0.25f;
        }
        blur(e, t, w, h, wrap_x, wrap_y, weight, REACH);
        for (y = 0; y < 2 * h; y++) {
            const float *near_ = e + (size_t)(y / 2) * w;
            const float *far_ = e + (size_t)past(y / 2 + (y & 1 ? 1 : -1), h, wrap_y) * w;
            float *to = s + (size_t)y * row;

            for (x = 0; x < row; x++) {
                const int32_t q = x / 2, r = past(q + (x & 1 ? 1 : -1), w, wrap_x);
                const float v = to[x] + (near_[q] * 9 + (near_[r] + far_[q]) * 3 + far_[r]) / 16;

                to[x] = v < 0 ? 0 : v > 255 ? 255 : v;
            }
        }
    }
    for (i = 0; i < 4 * w * h; i++)
        larger[4 * i] = (uint8_t)(s[i] + 0.5f);
}

/* Whether it holds directions: as colours, 128 is 0 and each is as long as the next. Shifted a
 * little they bend the light, and the frames of moving water have to be treated alike. */
static int directions(const uint8_t *own, int32_t n)
{
    int32_t i, k, unit = 0;

    for (i = 0; i < n; i++) {
        float sum = 0;

        for (k = 0; k < 3; k++) {
            const float v = own[4 * i + k] / 127.5f - 1;

            sum += v * v;
        }
        unit += sum > 0.88f * 0.88f && sum < 1.12f * 1.12f;
    }
    return unit > n / 5 * 4;
}

/* The network draws edges into a glow or a sky's gradient, where the title has none: a soft
 * light becomes a disc. Where the title's picture is soft itself and the larger one strays
 * from it, the `count` channels from `first` on become the title's own, drawn larger smoothly.
 * One with edges (a sign, a letter) strays by them, and is better for it. A map of directions
 * is no picture: always. `e`, `t`: room for
 * a w x h each. Both limits are from comparing whole discs' textures by eye. */
static void soft(uint8_t *larger, const uint8_t *own, int32_t w, int32_t h, int wrap_x, int wrap_y,
                 int32_t first, int32_t count, float *e, float *t)
{
    const int32_t n = w * h, row = 2 * w;
    double detail = 0, strays = 0, sum = 0, squared = 0;
    float weight[2 * NEAR + 1];
    int32_t i, k, x, y;

    weights(weight, NEAR, 1);
    for (k = first; k < first + count; k++) {
        for (i = 0; i < n; i++) {
            const float v = e[i] = own[4 * i + k];

            sum += v;
            squared += (double)v * v;
        }
        blur(e, t, w, h, wrap_x, wrap_y, weight, NEAR);
        for (i = 0; i < n; i++)
            detail += fabsf(own[4 * i + k] - e[i]);
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                const uint8_t *q = larger + 4 * (2 * y * row + 2 * x) + k;

                e[y * w + x] = (q[0] + q[4] + q[4 * row] + q[4 * row + 4]) * 0.25f
                             - own[4 * (y * w + x) + k];
            }
        blur(e, t, w, h, wrap_x, wrap_y, weight, NEAR);
        for (i = 0; i < n; i++)
            strays += fabsf(e[i]);
    }
    {
        const double all = (double)n * count, mean = sum / all;
        const double spread = sqrt(fmax(squared / all - mean * mean, 0));

        detail /= all;
        if ((strays / all <= 0.225 * (detail + 1) || detail > 0.11 * (spread + 1))
            && (count != 3 || !directions(own, n)))
            return;
    }
    for (y = 0; y < 2 * h; y++) {
        const uint8_t *near_ = own + (size_t)4 * (y / 2) * w;
        const uint8_t *far_ = own + (size_t)4 * past(y / 2 + (y & 1 ? 1 : -1), h, wrap_y) * w;

        for (x = 0; x < row; x++) {
            const int32_t q = 4 * (x / 2), r = 4 * past(x / 2 + (x & 1 ? 1 : -1), w, wrap_x);

            for (k = first; k < first + count; k++)
                larger[4 * (y * row + x) + k] = (uint8_t)
                    ((near_[q + k] * 9 + (near_[r + k] + far_[q + k]) * 3 + far_[r + k] + 8) / 16);
        }
    }
}

/* Where a texel and the eight around it are one colour, so is the larger picture: the network
 * leaves a faint grey about letters on white. */
static void flat(uint8_t *larger, const uint8_t *own, int32_t w, int32_t h)
{
    int32_t x, y, i, j;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const uint8_t *a = own + 4 * (y * w + x);
            int same = 1;

            for (j = -1; same && j <= 1; j++)
                for (i = -1; same && i <= 1; i++)
                    same = memcmp(a, own + 4 * (past(y + j, h, 0) * w + past(x + i, w, 0)), 3) == 0;
            for (i = 0; same && i < 4; i++)
                memcpy(larger + 4 * ((2 * y + i / 2) * 2 * w + 2 * x + i % 2), a, 3);
        }
}

/* No alpha outside those of the title's texel and the eight around it. */
static void limit(uint8_t *larger, const uint8_t *own, int32_t w, int32_t h)
{
    int32_t x, y, i, j;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint8_t least = 255, most = 0;

            for (j = -1; j <= 1; j++)
                for (i = -1; i <= 1; i++) {
                    const uint8_t a = own[4 * (past(y + j, h, 0) * w + past(x + i, w, 0)) + 3];

                    least = a < least ? a : least;
                    most = a > most ? a : most;
                }
            for (i = 0; i < 4; i++) {
                uint8_t *a = larger + 4 * ((2 * y + i / 2) * 2 * w + 2 * x + i % 2) + 3;

                *a = *a < least ? least : *a > most ? most : *a;
            }
        }
}

/* Whether the title has an alpha of 0 there or in the eight around it. */
static int near_none(const uint8_t *own, int32_t w, int32_t h, int32_t x, int32_t y)
{
    int32_t i, j;

    for (j = -1; j <= 1; j++)
        for (i = -1; i <= 1; i++)
            if (!own[4 * (past(y + j, h, 0) * w + past(x + i, w, 0)) + 3])
                return 1;
    return 0;
}

/* most[a]: the squares between four texels whose largest alpha is a. A bilinear sample in
 * one is above 0 where any of the four is. */
static void squares(const uint8_t *alpha, int32_t w, int32_t h, uint32_t most[256])
{
    int32_t x, y;

    for (x = 0; x < 256; x++)
        most[x] = 0;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const int32_t r = x + 1 < w ? x + 1 : 0, d = y + 1 < h ? y + 1 : 0;
            const uint8_t a = alpha[y * w + x], b = alpha[y * w + r], c = alpha[d * w + x],
                          e = alpha[d * w + r], ab = a > b ? a : b, ce = c > e ? c : e;

            most[ab > ce ? ab : ce]++;
        }
}

/* The network leaves faint alpha beside an edge. Blended it is not seen, but a title that
 * draws whatever is above 0 gets a fence with thicker wires. As much of it goes as makes the
 * picture cover no more than the title's does, and none where that is so already: soft
 * shadows and smoke keep their edges. `t`: room for the larger one's alpha. */
static void faint(uint8_t *larger, const uint8_t *own, int32_t w, int32_t h, uint8_t *t)
{
    uint32_t most[256], covers;
    int32_t x, y, cut = 0;

    for (x = 0; x < w * h; x++)
        t[x] = own[4 * x + 3];
    squares(t, w, h, most);
    covers = 4 * ((uint32_t)(w * h) - most[0]);
    for (y = 0; y < 2 * h; y++)
        for (x = 0; x < 2 * w; x++) {
            const uint8_t a = larger[4 * (y * 2 * w + x) + 3];

            t[y * 2 * w + x] = a && a <= FAINT && !near_none(own, w, h, x / 2, y / 2) ? 255 : a;
        }
    squares(t, 2 * w, 2 * h, most);
    for (y = 4 * w * h - (int32_t)most[0]; cut < FAINT && y > (int32_t)covers; )
        y -= (int32_t)most[++cut];
    for (x = 0; cut && x < 4 * w * h; x++)
        if (t[x] <= cut)
            larger[4 * x + 3] = 0;
}

uint8_t *own_filled(const uint8_t *own, uint32_t w, uint32_t h)
{
    const uint32_t n = w * h;
    uint8_t *to = (uint8_t *)malloc((size_t)n * 4);
    uint32_t *next = (uint32_t *)malloc((size_t)n * 4 * sizeof *next);
    uint32_t i, k, first = n, count = 0, from = 0, edge = 0, over = 0;

    if (!to || !next) {
        free(to);
        free(next);
        return NULL;
    }
    memcpy(to, own, (size_t)n * 4);
    for (i = 0; i < n && first <= n; i++)
        if (own[4 * i + 3])
            next[count++] = i;
        else if (first == n)
            first = i;
        else if (memcmp(own + 4 * i, own + 4 * first, 3) != 0)
            first = n + 1;                      /* a picture there too: it may be shown */
    for (i = 0; i < n; i++) {
        const uint8_t *q = own + 4 * i;
        const uint8_t most = q[0] > q[1] ? (q[0] > q[2] ? q[0] : q[2]) : q[1] > q[2] ? q[1] : q[2];

        edge += q[3] && q[3] < 255;
        over += q[3] && q[3] < 255 && most > q[3] + FADED;
    }
    /* Fading to black as it clears, it is whole without its alpha: a title that only adds the
     * colours would show what is filled here. */
    if (first < n && edge > n / 500 && over <= edge / 100
        && !own[4 * first] && !own[4 * first + 1] && !own[4 * first + 2])
        first = n + 1;
    if (first < n && count) {
        uint8_t *done = (uint8_t *)calloc(n, 1);

        for (i = 0; done && i < count; i++)
            done[next[i]] = 1;
        for (; done && from < count; from++) {      /* from texel to texel, outwards */
            const int32_t x = (int32_t)(next[from] % w), y = (int32_t)(next[from] / w);

            for (k = 0; k < 4; k++) {
                const int32_t u = x + (k == 0) - (k == 1), v = y + (k == 2) - (k == 3);

                i = (uint32_t)v * w + (uint32_t)u;
                if (u < 0 || v < 0 || u >= (int32_t)w || v >= (int32_t)h || done[i])
                    continue;
                done[i] = 1;
                memcpy(to + 4 * i, to + 4 * next[from], 3);
                next[count++] = i;
            }
        }
        free(done);
    }
    free(next);
    return to;
}

int own_colours(uint8_t *larger, const uint8_t *title, uint32_t w, uint32_t h, int wrap_x,
                int wrap_y)
{
    uint8_t *own = own_filled(title, w, h);
    const size_t n = (size_t)w * h;
    float *s = (float *)malloc(n * 6 * sizeof *s);
    float weight[2 * REACH + 1];
    uint32_t x, y;
    int32_t i;

    if (!s || !own) {
        free(s);
        free(own);
        return 0;
    }
    weights(weight, REACH, SIGMA);
    for (i = 0; i < 4; i++)
        channel(larger + i, own + i, (int32_t)w, (int32_t)h, wrap_x, wrap_y, weight, s, s + 4 * n,
                s + 5 * n);
    soft(larger, own, (int32_t)w, (int32_t)h, wrap_x, wrap_y, 0, 3, s, s + n);
    soft(larger, own, (int32_t)w, (int32_t)h, wrap_x, wrap_y, 3, 1, s, s + n);
    limit(larger, own, (int32_t)w, (int32_t)h);
    faint(larger, own, (int32_t)w, (int32_t)h, (uint8_t *)s);
    flat(larger, own, (int32_t)w, (int32_t)h);
    for (y = 0; y < 2 * h; y++)                 /* what was clear has the title's filler again */
        for (x = 0; x < 2 * w; x++) {
            const uint32_t at = y / 2 * w + x / 2;
            uint8_t *to = larger + 4 * ((size_t)y * 2 * w + x);

            if (!to[3] && !title[4 * at + 3] && memcmp(own + 4 * at, title + 4 * at, 3) != 0)
                memcpy(to, title + 4 * at, 3);
        }
    free(own);
    free(s);
    return 1;
}
