/* own_colours: a wrong colour goes, the detail the network added stays. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "colours.h"

#define W 32u
#define H 16u

static int s_bad;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); s_bad = 1; } } while (0)

static uint8_t s_own[W * H * 4], s_larger[4 * W * H * 4], s_was[4 * W * H * 4];

/* How far a texel is from the average of its four. */
static double off(uint32_t x, uint32_t y, uint32_t k)
{
    const uint8_t *q = s_larger + (2 * y * 2 * W + 2 * x) * 4 + k;

    return (q[0] + q[4] + q[8 * W] + q[8 * W + 4]) / 4.0 - s_own[(y * W + x) * 4 + k];
}

/* In the colours: alpha has its own limits. */
static double furthest(void)
{
    double most = 0;
    uint32_t x, y, k;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            for (k = 0; k < 3; k++) {
                const double d = off(x, y, k);

                most = d > most ? d : -d > most ? -d : most;
            }
    return most;
}

/* The title's picture enlarged, `shift` off in red; `fine`: with detail within each four,
 * `coarse`: with detail from texel to texel, which the title's does not have. */
static void picture(int shift, int fine, int coarse)
{
    uint32_t x, y, k;

    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            for (k = 0; k < 4; k++)
                s_own[(y * W + x) * 4 + k] = (uint8_t)(40 + 4 * x + 2 * y + 10 * k);
    for (y = 0; y < 2 * H; y++)
        for (x = 0; x < 2 * W; x++)
            for (k = 0; k < 4; k++)
                s_larger[(y * 2 * W + x) * 4 + k] = (uint8_t)
                    (s_own[(y / 2 * W + x / 2) * 4 + k] + (k == 0 ? shift : 0)
                     + ((x ^ y) & 1 ? fine : -fine) + ((x / 2 ^ y / 2) & 1 ? coarse : -coarse));
}

int main(void)
{
    uint32_t i, x, y;
    int least = 255;

    picture(12, 9, 0);                          /* a tint goes */
    CHECK(furthest() == 12);
    CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
    CHECK(furthest() <= 0.75);
    for (y = 0; y < 2 * H; y++)                 /* the detail is still there */
        for (x = 0; x < 2 * W; x += 2) {
            const uint8_t *q = s_larger + (y * 2 * W + x) * 4;
            const int d = abs(q[4] - q[0]);

            least = d < least ? d : least;
        }
    CHECK(least >= 16);

    picture(12, 0, 8);                          /* so is detail as wide as a texel */
    CHECK(own_colours(s_larger, s_own, W, H, 1, 1));
    for (y = 2; y < H - 2; y++)
        for (x = 2; x < W - 2; x++)
            CHECK(abs((int)off(x, y, 0)) >= 6 && abs((int)off(x, y, 0)) <= 9);

    picture(0, 0, 0);                           /* nothing wrong: nothing changes */
    memcpy(s_was, s_larger, sizeof s_was);
    CHECK(own_colours(s_larger, s_own, W, H, 0, 1));
    CHECK(memcmp(s_was, s_larger, sizeof s_was) == 0);

    for (i = 0; i < sizeof s_own; i++)          /* what clips does not wrap round */
        s_own[i] = 255;
    memset(s_larger, 250, sizeof s_larger);
    CHECK(own_colours(s_larger, s_own, W, H, 1, 0));
    CHECK(furthest() <= 1);

    memset(s_own, 0, sizeof s_own);             /* clear stays clear, and solid solid */
    for (y = 0; y < H; y++)
        for (x = W / 2; x < W; x++)
            s_own[(y * W + x) * 4 + 3] = 255;
    for (i = 0; i < sizeof s_larger; i++)
        s_larger[i] = i / 4 % (2 * W) < W ? 3 : 252;
    CHECK(own_colours(s_larger, s_own, W, H, 1, 1));
    for (y = 0; y < 2 * H; y++)
        for (x = 0; x < 2 * W; x++) {
            const uint8_t a = s_larger[(y * 2 * W + x) * 4 + 3];

            CHECK(x >= W - 2 || a == 0);
            CHECK(x < W + 2 || a == 255);
        }

    for (y = 0; y < H; y++)                     /* a leaf gets no hole, an edge may move */
        for (x = 0; x < W; x++)
            s_own[(y * W + x) * 4 + 3] = x < W / 2 ? 0 : x & 1 ? 180 : 250;
    for (i = 0; i < sizeof s_larger; i++)
        s_larger[i] = i / 4 % 2 ? 40 : 255;
    CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
    for (y = 0; y < 2 * H; y++)
        for (x = W + 2; x < 2 * W; x++) {
            const uint8_t a = s_larger[(y * 2 * W + x) * 4 + 3];

            CHECK(a >= 180 && a <= 250);
        }

    /* A wire a texel wide. Faint alpha beside it goes, or it is drawn thicker wherever all
     * above 0 is; not where the title's own is as wide, a shadow's edge. */
    for (i = 0; i < 2; i++) {
        memset(s_own, 0, sizeof s_own);
        for (y = 0; y < H; y++) {
            s_own[(y * W + 10) * 4 + 3] = 255;
            if (i)
                s_own[(y * W + 9) * 4 + 3] = s_own[(y * W + 11) * 4 + 3] = 10;
        }
        for (y = 0; y < 2 * H; y++)
            for (x = 0; x < 2 * W; x++) {
                uint8_t *q = s_larger + (y * 2 * W + x) * 4;

                q[0] = q[1] = q[2] = 0;
                q[3] = x == 20 || x == 21 ? 255 : x >= 18 && x <= 23 ? 10 : 0;
            }
        CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
        for (y = 0; y < 2 * H; y++) {
            CHECK(s_larger[(y * 2 * W + 20) * 4 + 3] >= 240);
            CHECK(s_larger[(y * 2 * W + 19) * 4 + 3] == (i ? 10 : 0));
            CHECK(s_larger[(y * 2 * W + 23) * 4 + 3] == (i ? 10 : 0));
        }
    }

    /* A glow made a disc is a glow again, in colour (0) and in alpha (1). A disc of the title's
     * own keeps its new edge (2). */
    for (i = 0; i < 3; i++) {
        const uint32_t k = i == 1 ? 3 : 0;
        uint32_t most = 0;

        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                const int dx = (int)x - 16, dy = 2 * ((int)y - 8), d = 255 - (dx * dx + dy * dy);
                uint8_t *q = s_own + (y * W + x) * 4;

                q[0] = q[1] = q[2] = 0;
                q[3] = 255;
                q[k] = (uint8_t)(i == 2 ? (d > 127 ? 255 : 0) : d > 0 ? d : 0);
            }
        for (y = 0; y < 2 * H; y++)
            for (x = 0; x < 2 * W; x++) {
                uint8_t *q = s_larger + (y * 2 * W + x) * 4;
                const uint8_t *o = s_own + (y / 2 * W + x / 2) * 4;

                memcpy(q, o, 4);
                q[k] = o[k] > 127 || (i == 2 && x % 2 && x + 2 < 2 * W && o[k + 4] > 127) ? 255 : 0;
            }
        memcpy(s_was, s_larger, sizeof s_was);
        CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
        for (y = 0; y < 2 * H; y++)
            for (x = 0; x + 1 < 2 * W; x++) {
                const uint8_t *q = s_larger + (y * 2 * W + x) * 4 + k;
                const uint32_t step = (uint32_t)abs(q[4] - q[0]);

                most = step > most ? step : most;
            }
        CHECK(i == 2 ? most > 180 : most < 40);
    }

    /* A disc whose colours fade to black with its alpha is not filled: added without its
     * alpha, that would be seen. With colours brighter than its alpha it is. */
    for (i = 0; i < 2; i++) {
        uint8_t *seen;

        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                const uint8_t a = x < 14 ? 255 : x < 18 ? (uint8_t)(255 - 60 * (x - 13)) : 0;

                memset(s_own + (y * W + x) * 4, i && a ? 255 : a, 3);
                s_own[(y * W + x) * 4 + 3] = a;
            }
        seen = own_filled(s_own, W, H);
        CHECK(seen && seen[4 * (W - 1)] == (i ? 255 : 0));
        free(seen);
    }

    /* White beside what is clear and black: white to its edge, seen as white by the network,
     * and black again beyond. Two colours in the clear are a picture, and stay. */
    for (i = 0; i < 2; i++) {
        uint8_t *seen;

        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++)
                memset(s_own + (y * W + x) * 4, x < W / 2 ? 255 : 0, 4);
        if (i)
            s_own[4 * (W - 1)] = 9;
        seen = own_filled(s_own, W, H);
        CHECK(seen && seen[4 * (W - 1) + 1] == (i ? 0 : 255) && seen[4 * (W - 1) + 3] == 0);
        free(seen);
        if (i)
            break;
        for (y = 0; y < 2 * H; y++)
            for (x = 0; x < 2 * W; x++) {
                uint8_t *q = s_larger + (y * 2 * W + x) * 4;

                q[0] = q[1] = q[2] = (uint8_t)(252 + (x & 3));
                q[3] = x < W ? 255 : 0;
            }
        CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
        for (x = 0; x < 2 * W; x++)
            CHECK(s_larger[4 * x + 1] == (s_larger[4 * x + 3] ? 255 : 0));
    }

    /* Directions are drawn smoothly whatever the network makes of them. */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint8_t *q = s_own + (y * W + x) * 4;

            q[0] = x & 1 ? 150 : 106;
            q[1] = 128;
            q[2] = 253;
            q[3] = 255;
        }
    for (i = 0; i < 4 * W * H; i++)
        memcpy(s_larger + 4 * i, s_own + 4 * (i / (4 * W) * W + i % (2 * W) / 2), 4);
    CHECK(own_colours(s_larger, s_own, W, H, 0, 0));
    CHECK(s_larger[4 * 5] > 110 && s_larger[4 * 5] < 146);

    CHECK(own_colours(s_larger, s_own, 1, 1, 1, 1));    /* narrower than the reach */
    printf(s_bad ? "FAILED\n" : "ok\n");
    return s_bad;
}
