/* zlib streams unpacked, from memory to memory (files.h; RFC 1950, RFC 1951). */
#include <string.h>

#include "files.h"

#define QUICK 10                /* bits of a code looked up at once; longer ones bit by bit */
#define LONGEST 15

typedef struct {
    const uint8_t *at, *end;
    uint64_t bits;              /* the next ones, lowest first */
    uint32_t held, past;        /* how many; bytes of 0 made up after the end */
} Bits;

typedef struct {
    uint16_t quick[1 << QUICK];                         /* symbol << 4 | length, 0: longer, or none */
    uint16_t count[LONGEST + 1], symbol[288];           /* of each length; in the order of their codes */
} Codes;

/* At least 57 bits: a length and its distance take 48 at most. */
static inline void fill(Bits *b)
{
    if (b->end - b->at >= 8) {
        uint64_t v;

        memcpy(&v, b->at, 8);
        b->bits |= v << b->held;
        b->at += (63 - b->held) >> 3;
        b->held |= 56;
        return;
    }
    while (b->held <= 56) {
        if (b->at < b->end)
            b->bits |= (uint64_t)*b->at++ << b->held;
        else
            b->past++;
        b->held += 8;
    }
}

static inline uint32_t take(Bits *b, uint32_t n)
{
    const uint32_t v = (uint32_t)b->bits & ((1u << n) - 1);

    b->bits >>= n;
    b->held -= n;
    return v;
}

/* 0 if there are more codes than their lengths have room for. */
static int codes_make(Codes *c, const uint8_t *length, uint32_t symbols)
{
    uint16_t next[LONGEST + 1], first[LONGEST + 1];
    uint32_t i, k, n, code = 0, at = 0;
    int room = 1;

    memset(c, 0, sizeof *c);
    for (i = 0; i < symbols; i++)
        c->count[length[i]]++;
    c->count[0] = 0;
    for (n = 1; n <= LONGEST; n++) {
        room = 2 * room - c->count[n];
        if (room < 0)
            return 0;
        code = (code + c->count[n - 1]) << 1;
        next[n] = (uint16_t)code;
        first[n] = (uint16_t)at;
        at += c->count[n];
    }
    for (i = 0; i < symbols; i++) {
        uint32_t turned = 0;            /* codes come highest bit first, all else lowest */

        n = length[i];
        if (!n)
            continue;
        c->symbol[first[n]++] = (uint16_t)i;
        code = next[n]++;
        if (n > QUICK)
            continue;
        for (k = 0; k < n; k++)
            turned |= (code >> k & 1) << (n - 1 - k);
        for (; turned < 1u << QUICK; turned += 1u << n)
            c->quick[turned] = (uint16_t)(i << 4 | n);
    }
    return 1;
}

/* The next symbol, -1 for a code there is none of. */
static inline int symbol(Bits *b, const Codes *c)
{
    const uint32_t q = c->quick[b->bits & ((1u << QUICK) - 1)];
    int code = 0, first = 0, at = 0;
    uint32_t n;

    if (q) {
        take(b, q & 15);
        return (int)(q >> 4);
    }
    for (n = 1; n <= LONGEST; n++) {
        code |= (int)take(b, 1);
        if (code - first < c->count[n])
            return c->symbol[at + code - first];
        at += c->count[n];
        first = (first + c->count[n]) << 1;
        code <<= 1;
    }
    return -1;
}

static int codes_read(Bits *b, Codes *literal, Codes *distance)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14,
                                       1, 15 };
    uint8_t length[288 + 32] = { 0 };
    uint32_t literals, all, n, i;

    literals = take(b, 5) + 257;
    all = literals + take(b, 5) + 1;
    n = take(b, 4) + 4;
    if (literals > 286)
        return 0;
    for (i = 0; i < n; i++) {
        fill(b);
        length[order[i]] = (uint8_t)take(b, 3);
    }
    if (!codes_make(literal, length, 19))
        return 0;
    memset(length, 0, sizeof length);
    for (i = 0; i < all;) {
        uint32_t again;
        uint8_t value = 0;
        int s;

        fill(b);
        s = symbol(b, literal);
        if (s < 0)
            return 0;
        if (s < 16) {
            length[i++] = (uint8_t)s;
            continue;
        }
        if (s == 16) {
            if (!i)
                return 0;
            value = length[i - 1];
        }
        again = s == 16 ? 3 + take(b, 2) : s == 17 ? 3 + take(b, 3) : 11 + take(b, 7);
        if (again > all - i)
            return 0;
        memset(length + i, value, again);
        i += again;
    }
    return codes_make(literal, length, literals)
        && codes_make(distance, length + literals, all - literals);
}

static void codes_fixed(Codes *literal, Codes *distance)
{
    uint8_t length[288];

    memset(length, 8, 144);
    memset(length + 144, 9, 112);
    memset(length + 256, 7, 24);
    memset(length + 280, 8, 8);
    codes_make(literal, length, 288);
    memset(length, 5, 30);
    codes_make(distance, length, 30);
}

/* A block as it is, from out + *put on, which is moved past it. 0: damaged. */
static int stored(Bits *b, uint8_t *out, size_t *put, size_t room)
{
    uint32_t n = b->held / 8;           /* whole bytes read ahead, the made up ones last */

    if (n < b->past)
        return 0;
    b->at -= n - b->past;
    b->bits = b->held = b->past = 0;
    if (b->end - b->at < 4)
        return 0;
    n = half_at(b->at);
    if (n != (half_at(b->at + 2) ^ 0xFFFF))
        return 0;
    b->at += 4;
    if (n > (size_t)(b->end - b->at) || n > room - *put)
        return 0;
    memcpy(out + *put, b->at, n);
    b->at += n;
    *put += n;
    return 1;
}

/* The same for one with codes. */
static int coded(Bits *b, const Codes *literal, const Codes *distance, uint8_t *out, size_t *put,
                 size_t room)
{
    static const uint16_t base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35,
        43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const uint8_t more[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4,
        4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t far_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    size_t at = *put;

    for (;;) {
        size_t n, back, i;
        int s;

        fill(b);
        s = symbol(b, literal);
        if (s < 0 || s > 285 || b->past > 8)
            return 0;
        if (s < 256) {
            if (at == room)
                return 0;
            out[at++] = (uint8_t)s;
            continue;
        }
        if (s == 256) {
            *put = at;
            return b->past * 8 <= b->held;
        }
        n = base[s - 257] + take(b, more[s - 257]);
        s = symbol(b, distance);
        if (s < 0 || s > 29)
            return 0;
        back = far_base[s] + take(b, s < 4 ? 0 : (uint32_t)s / 2 - 1);
        if (back > at || n > room - at)
            return 0;
        if (back >= 8 && room - at >= n + 8) {
            for (i = 0; i < n; i += 8)
                memcpy(out + at + i, out + at + i - back, 8);
        } else {
            for (i = 0; i < n; i++)
                out[at + i] = out[at + i - back];
        }
        at += n;
    }
}

size_t inflate_zlib(const uint8_t *in, size_t bytes, uint8_t *out, size_t room)
{
    Bits b = { in + 2, in + bytes, 0, 0, 0 };
    Codes literal, distance;
    size_t at = 0;
    uint32_t last, kind;

    if (bytes < 2 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31 || in[1] & 32)
        return 0;
    do {
        fill(&b);
        last = take(&b, 1);
        kind = take(&b, 2);
        if (kind == 0) {
            if (!stored(&b, out, &at, room))
                return 0;
            continue;
        }
        if (kind == 1)
            codes_fixed(&literal, &distance);
        else if (kind == 3 || !codes_read(&b, &literal, &distance))
            return 0;
        if (!coded(&b, &literal, &distance, out, &at, room))
            return 0;
    } while (!last);
    return at;
}
