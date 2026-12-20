/* The pushbuffer walk: nv2a_pb_scan() follows the ring the way the GPU's DMA
 * engine does -- JUMP, CALL / RETURN, and a resync when the title moves GET --
 * and hands every method it meets to the executor, in order.
 *
 * The executor and the guest memory are stubbed: the memory is a small buffer
 * standing in for the bottom of the contiguous window (physical address P is
 * read at 0x80000000 | P, as the walk does), and the executor records what it
 * was given. The last cases swap in a buffer at the window's top, followed by
 * a page that faults, as the host memory past the window can. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "nv2a_capture.h"

#define MEM_BYTES 0x10000u
#define RAM_BYTES 0x04000000u               /* the window: 64 MB */
#define PAGE      0x1000u

static uint8_t s_mem[MEM_BYTES];
static uint8_t *s_top;                      /* physical RAM_BYTES - MEM_BYTES */
static ptrdiff_t s_offset;

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return s_offset;
}

/* DMA_GET, as the walk publishes it. */
static volatile uint32_t s_get_reg;

volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    return offset == 0x800044u ? &s_get_reg : NULL;
}

static struct { uint32_t subch, method, param, get; } s_seen[64];
static int s_n;
static uint32_t s_title_moves_get_at;       /* a method that makes the title write GET */
static uint32_t s_title_get;

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (s_n < 64) {
        s_seen[s_n].subch = subch;
        s_seen[s_n].method = method;
        s_seen[s_n].param = param;
        s_seen[s_n].get = s_get_reg;
    }
    s_n++;
    if (method == s_title_moves_get_at)
        s_get_reg = s_title_get;
}
/* The executor's constant short path: declined, so every word reaches the
 * recorder above. */
int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param)
{
    (void)method; (void)param;
    return 0;
}
static uint32_t s_runs, s_run_words, s_run_sum;
int nv2a_pb_exec_run(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t i;

    if (method != 0x1800)
        return 0;
    for (i = 0; i < n; i++)
        s_run_sum += p[i] * (s_run_words + i + 1);
    s_run_words += n;
    s_runs++;
    return 1;
}
/* Immediate vertex data's packets: taken whole, a word at a time to the
 * recorder, only when s_imm_on (methods 0x1A00 to 0x1AFF here). */
static int s_imm_on;
int nv2a_pb_exec_imm_span(uint32_t method, uint32_t count)
{
    return s_imm_on && count && method >= 0x1A00 && method + 4 * (count - 1) < 0x1B00;
}
uint32_t nv2a_pb_exec_imm_run(uint32_t method, const uint32_t *p, uint32_t n)
{
    uint32_t i;

    if (!s_imm_on)
        return 0;
    for (i = 0; i < n && method + 4 * i < 0x1B00; i++)
        nv2a_pb_exec_method(0, method + 4 * i, p[i]);
    return i;
}
void nv2a_pb_exec_report(void) {}
void xbox_Nv2aAckBusyBits(void) {}
void xbox_Nv2aAckKickoff(void) {}
volatile long g_guest_guard_waiting;
void guest_guard_poll(void) {}

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

static void put(uint32_t at, uint32_t w) { memcpy(s_mem + at, &w, 4); }
static void put_top(uint32_t at, uint32_t w)
{
    memcpy(s_top + (at - (RAM_BYTES - MEM_BYTES)), &w, 4);
}

/* The top buffer, with a page after it that faults on any access. */
static uint8_t *alloc_with_guard(void)
{
#ifdef _WIN32
    DWORD old;
    uint8_t *p = VirtualAlloc(NULL, MEM_BYTES + PAGE, MEM_RESERVE | MEM_COMMIT,
                              PAGE_READWRITE);
    if (!p || !VirtualProtect(p + MEM_BYTES, PAGE, PAGE_NOACCESS, &old))
        return NULL;
#else
    uint8_t *p = mmap(NULL, MEM_BYTES + PAGE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + MEM_BYTES, PAGE, PROT_NONE))
        return NULL;
#endif
    return p;
}

/* increasing-method header: count words follow */
static uint32_t hdr(uint32_t count, uint32_t subch, uint32_t method)
{
    return (count << 18) | (subch << 13) | method;
}

static void expect(int i, uint32_t method, uint32_t param)
{
    CHECK(i < s_n && s_seen[i].method == method && s_seen[i].param == param);
}

/* A frame capture's view of the walk: where it stands, each word it reads
 * with its address, each walk's PUT. */
static Nv2aPbWalkState s_ring_state;
static int s_ring_states, s_ring_n, s_ring_put_n;
static struct { uint32_t at, w; } s_ring_words[64];
static uint32_t s_ring_puts[4];

static void ring_state(const Nv2aPbWalkState *st)
{
    s_ring_state = *st;
    s_ring_states++;
}
static void ring_words(uint32_t at, const uint32_t *p, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n && s_ring_n < 64; i++, s_ring_n++) {
        s_ring_words[s_ring_n].at = at + 4 * i;
        s_ring_words[s_ring_n].w = p[i];
    }
}
static void ring_put(uint32_t put)
{
    if (s_ring_put_n < 4)
        s_ring_puts[s_ring_put_n++] = put;
}
static const Nv2aPbWalkHooks s_ring_hooks = { ring_state, ring_words, ring_put };

/* The title writes DMA_GET between walks: the walk sees it in the register
 * when it next starts. */
static void title_sets_get(uint32_t get)
{
    s_get_reg = get;
}

int main(void)
{
#ifdef _WIN32
    _putenv_s("RECOMP_PB_EXEC", "1");
#else
    setenv("RECOMP_PB_EXEC", "1", 1);
#endif
    s_offset = (ptrdiff_t)s_mem - (ptrdiff_t)0x80000000u;
    s_top = alloc_with_guard();
    if (!s_top) {
        printf("FAIL: no guarded buffer\n");
        return 1;
    }

    /* 0x100: two methods, then CALL 0x200 (one method, RETURN), one more
     * method, JUMP 0x400 (one method). PUT is the end of that. */
    title_sets_get(0x100);
    put(0x100, hdr(2, 0, 0x0100)); put(0x104, 11); put(0x108, 12);
    put(0x10C, 0x200u | 2u);                               /* CALL */
    put(0x110, hdr(1, 0, 0x0304)); put(0x114, 14);
    put(0x118, 0x400u | 1u);                               /* JUMP */
    put(0x200, hdr(1, 0, 0x0300)); put(0x204, 13);
    put(0x208, 0x00020000u);                               /* RETURN */
    put(0x400, hdr(1, 0, 0x0308)); put(0x404, 15);

    nv2a_pb_scan(0x408);
    CHECK(s_n == 5);
    expect(0, 0x0100, 11);
    expect(1, 0x0104, 12);      /* the count walks the method up by 4 */
    expect(2, 0x0300, 13);      /* inside the CALL ... */
    expect(3, 0x0304, 14);      /* ... and back after it */
    expect(4, 0x0308, 15);      /* past the JUMP */

    /* GET is published before each command, so it never runs ahead of the
     * executor (it is the address of the header being executed), and it ends
     * on PUT. */
    CHECK(s_seen[0].get == 0x100);
    CHECK(s_seen[2].get == 0x200);
    CHECK(s_seen[3].get == 0x110);
    CHECK(s_seen[4].get == 0x400);
    CHECK(s_get_reg == 0x408);

    /* Reaching PUT again does nothing: the walk keeps its own GET. */
    nv2a_pb_scan(0x408);
    CHECK(s_n == 5);

    /* Non-increasing: the same method for every parameter. */
    put(0x408, 0x40000000u | (3u << 18) | 0x0200u);
    put(0x40C, 1); put(0x410, 2); put(0x414, 3);
    nv2a_pb_scan(0x418);
    CHECK(s_n == 8);
    expect(5, 0x0200, 1);
    expect(6, 0x0200, 2);
    expect(7, 0x0200, 3);

    /* And in runs, as far as PUT is, where the executor takes them so. */
    {
        uint32_t i, sum = 0, at = 0x1000;
        int n0 = s_n;

        title_sets_get(at);
        put(at, 0x40000000u | hdr(200, 0, 0x1800));
        for (i = 0; i < 200; i++) {
            put(at + 4 + 4 * i, i * 5 + 2);
            sum += (i * 5 + 2) * (i + 1);
        }
        put(at + 804, hdr(1, 0, 0x17FC)); put(at + 808, 6);
        nv2a_pb_scan(at + 4 + 4 * 10);
        CHECK(s_run_words == 10 && s_get_reg == at + 44);
        nv2a_pb_scan(at + 812);
        CHECK(s_run_words == 200 && s_run_sum == sum && s_n == n0 + 1);
        CHECK(s_runs == 3);                                /* 10, 128, 62 */
        expect(n0, 0x17FC, 6);

        /* One word alone, an increasing method's words and another
         * subchannel's go to the executor one by one. */
        title_sets_get(0x1400);
        put(0x1400, 0x40000000u | hdr(1, 0, 0x1800)); put(0x1404, 1);
        put(0x1408, hdr(2, 0, 0x1800)); put(0x140C, 2); put(0x1410, 3);
        put(0x1414, 0x40000000u | hdr(2, 1, 0x1800));
        put(0x1418, 4); put(0x141C, 5);
        nv2a_pb_scan(0x1420);
        CHECK(s_run_words == 200 && s_runs == 3 && s_n == n0 + 6);
        expect(n0 + 1, 0x1800, 1);
        expect(n0 + 2, 0x1800, 2);
        expect(n0 + 3, 0x1804, 3);
        expect(n0 + 5, 0x1800, 5);
        CHECK(s_seen[n0 + 5].subch == 1);
        s_n = n0;
        title_sets_get(0x418);
    }

    /* The title resets the ring: the walk starts where GET now is, not where
     * it had got to. */
    put(0x800, hdr(1, 0, 0x0314)); put(0x804, 21);
    title_sets_get(0x800);
    nv2a_pb_scan(0x808);
    CHECK(s_n == 9);
    expect(8, 0x0314, 21);

    /* The title writes GET while the walk is in the middle of a kick (XDK D3D's
     * ring reset): the walk follows it instead of overwriting it, and the
     * commands it had been about to read are not executed. */
    put(0xA00, hdr(1, 0, 0x0400)); put(0xA04, 31);
    put(0xA08, hdr(1, 0, 0x0404)); put(0xA0C, 32);        /* abandoned */
    put(0xB00, hdr(1, 0, 0x0408)); put(0xB04, 33);
    title_sets_get(0xA00);
    s_title_moves_get_at = 0x0400;
    s_title_get = 0xB00;
    nv2a_pb_scan(0xB08);
    s_title_moves_get_at = 0;
    CHECK(s_n == 11);
    expect(9, 0x0400, 31);
    expect(10, 0x0408, 33);
    CHECK(s_get_reg == 0xB08);

    /* The title writes GET during the walk's last command: the walk ends
     * without writing over it, and the next walk starts there. */
    {
        int n0 = s_n;

        put(0x1500, hdr(1, 0, 0x0410)); put(0x1504, 34);
        put(0x1600, hdr(1, 0, 0x0414)); put(0x1604, 35);
        title_sets_get(0x1500);
        s_title_moves_get_at = 0x0410;
        s_title_get = 0x1600;
        nv2a_pb_scan(0x1508);
        s_title_moves_get_at = 0;
        CHECK(s_n == n0 + 1);
        expect(n0, 0x0410, 34);
        CHECK(s_get_reg == 0x1600);
        nv2a_pb_scan(0x1608);
        CHECK(s_n == n0 + 2);
        expect(n0 + 1, 0x0414, 35);
        CHECK(s_get_reg == 0x1608);
        s_n = n0;
    }

    /* A jump out of RAM means the walk is reading data as commands: GET snaps
     * to PUT and nothing past it is executed. */
    put(0x900, 0xFFFFFFFCu | 1u);                          /* JUMP 0xFFFFFFFC */
    title_sets_get(0x900);
    nv2a_pb_scan(0x904);
    CHECK(s_n == 11);
    put(0x904, hdr(1, 0, 0x0318)); put(0x908, 22);
    nv2a_pb_scan(0x90C);                                   /* in step again */
    CHECK(s_n == 12);
    expect(11, 0x0318, 22);

    /* A method whose parameters run past PUT stops at PUT, and finishes when
     * PUT moves. Header at 0xC00 promises four parameters and PUT is after the
     * first. The walk must neither carry on through what the ring held before
     * (a replayed lap of old commands) nor forget the method: the words that
     * come next are its parameters, here deliberately shaped like headers, and
     * reading them as headers would decode vertex data as commands. */
    {
        int n0 = s_n;

        title_sets_get(0xC00);
        put(0xC00, hdr(4, 0, 0x0500)); put(0xC04, 41);
        put(0xC08, hdr(1, 0, 0x0600)); put(0xC0C, 43);
        put(0xC10, 0x00000000u);       put(0xC14, hdr(1, 0, 0x0700)); put(0xC18, 71);
        nv2a_pb_scan(0xC08);
        CHECK(s_n == n0 + 1);
        expect(n0, 0x0500, 41);
        CHECK(s_get_reg == 0xC08);
        nv2a_pb_scan(0xC08);                               /* nothing moves */
        CHECK(s_n == n0 + 1);

        nv2a_pb_scan(0xC14);                               /* PUT moves: three more */
        CHECK(s_n == n0 + 4);
        expect(n0 + 1, 0x0504, hdr(1, 0, 0x0600));
        expect(n0 + 2, 0x0508, 43);
        expect(n0 + 3, 0x050C, 0);
        CHECK(s_get_reg == 0xC14);

        nv2a_pb_scan(0xC1C);                               /* and a header after it */
        CHECK(s_n == n0 + 5);
        expect(n0 + 4, 0x0700, 71);
    }

    /* A CALL inside a CALL is an error on the hardware, and the walk stops at
     * PUT rather than overwrite the return address. */
    {
        int n0 = s_n;

        title_sets_get(0xD00);
        put(0xD00, 0xD40u | 2u);                           /* CALL 0xD40 */
        put(0xD04, hdr(1, 0, 0x0708)); put(0xD08, 53);     /* after the call */
        put(0xD40, hdr(1, 0, 0x0700)); put(0xD44, 51);
        put(0xD48, 0xD80u | 2u);                           /* CALL inside CALL */
        put(0xD80, hdr(1, 0, 0x0704)); put(0xD84, 52);     /* never reached */
        put(0xD88, 0x00020000u);
        nv2a_pb_scan(0xD0C);
        CHECK(s_n == n0 + 1);
        expect(n0, 0x0700, 51);
        CHECK(s_get_reg == 0xD0C);
    }

    /* A jump to itself never reaches PUT; the runaway guard ends the walk. */
    {
        int n0 = s_n;

        title_sets_get(0xE00);
        put(0xE00, 0xE00u | 1u);                           /* JUMP 0xE00 */
        nv2a_pb_scan(0xE04);
        CHECK(s_n == n0);
        CHECK(s_get_reg == 0xE04);
        put(0xE04, hdr(1, 0, 0x0710)); put(0xE08, 61);
        nv2a_pb_scan(0xE0C);                               /* in step again */
        CHECK(s_n == n0 + 1);
        expect(n0, 0x0710, 61);
    }

    /* The ring wraps: the title wrote one method at the ring's end and a JUMP
     * back to its start, then one method there. PUT is now below GET; the
     * walk runs the first, follows the JUMP and runs the second. */
    {
        int n0 = s_n;

        title_sets_get(0xF00);
        put(0xF00, hdr(1, 0, 0x0720)); put(0xF04, 81);
        put(0xF08, 0x0600u | 1u);                          /* JUMP 0x600 */
        put(0x600, hdr(1, 0, 0x0724)); put(0x604, 82);
        nv2a_pb_scan(0x608);
        CHECK(s_n == n0 + 2);
        expect(n0, 0x0720, 81);
        expect(n0 + 1, 0x0724, 82);
        CHECK(s_get_reg == 0x608);
    }

    /* A capture of the walk, from the middle of a method's parameters on:
     * the words it read, put back alone at their addresses, walked again from
     * the state it gave, are the same commands, CALL and run included. */
    {
        int n0, i;
        uint32_t seen[8][2], runs, sum;

        title_sets_get(0x2000);
        put(0x2000, hdr(3, 0, 0x0800)); put(0x2004, 91);
        put(0x2008, 92); put(0x200C, 93);
        put(0x2010, 0x2100u | 2u);                         /* CALL 0x2100 */
        put(0x2014, hdr(1, 0, 0x0810)); put(0x2018, 95);
        put(0x2100, 0x40000000u | hdr(3, 0, 0x1800));
        put(0x2104, 7); put(0x2108, 8); put(0x210C, 9);
        put(0x2110, hdr(1, 0, 0x080C)); put(0x2114, 94);
        put(0x2118, 0x00020000u);                          /* RETURN */
        nv2a_pb_scan(0x2008);                              /* PUT after its first */
        n0 = s_n;
        runs = s_run_words;
        sum = s_run_sum;
        nv2a_pb_walk_capture(&s_ring_hooks);
        nv2a_pb_scan(0x2010);
        nv2a_pb_scan(0x201C);
        nv2a_pb_walk_capture(NULL);
        CHECK(s_n == n0 + 4 && s_run_words == runs + 3);
        sum = s_run_sum - sum;                             /* the run's words */
        expect(n0, 0x0804, 92);
        expect(n0 + 2, 0x080C, 94);
        expect(n0 + 3, 0x0810, 95);
        for (i = 0; i < 4; i++) {
            seen[i][0] = s_seen[n0 + i].method;
            seen[i][1] = s_seen[n0 + i].param;
        }
        CHECK(s_ring_states == 1 && s_ring_state.get == 0x2008
              && s_ring_state.pend_left == 2 && s_ring_state.pend_method == 0x0800);
        CHECK(s_ring_n == 12 && s_ring_words[0].at == 0x2008 && s_ring_words[2].at == 0x2010);
        CHECK(s_ring_put_n == 2 && s_ring_puts[0] == 0x2010 && s_ring_puts[1] == 0x201C);

        memset(s_mem + 0x2000, 0, 0x200);
        for (i = 0; i < s_ring_n; i++)
            put(s_ring_words[i].at, s_ring_words[i].w);
        title_sets_get(0x1F00);                            /* set_state writes it */
        nv2a_pb_walk_set_state(&s_ring_state);
        CHECK(s_get_reg == 0x2008);
        s_n = n0;
        s_run_words = runs;
        s_run_sum = 0;
        for (i = 0; i < s_ring_put_n; i++)
            nv2a_pb_scan(s_ring_puts[i]);
        CHECK(s_n == n0 + 4 && s_run_words == runs + 3 && s_run_sum == sum);
        for (i = 0; i < 4 && i < s_n - n0; i++)
            CHECK(s_seen[n0 + i].method == seen[i][0] && s_seen[n0 + i].param == seen[i][1]);
        CHECK(s_get_reg == 0x201C);
    }

    /* Small packets of immediate vertex data, one after another, go through
     * in one loop; a packet past PUT, or another method, stops it, and the
     * walk goes on as before. */
    {
        int n0 = s_n;

        s_imm_on = 1;
        title_sets_get(0x2400);
        put(0x2400, hdr(2, 0, 0x1A00)); put(0x2404, 1); put(0x2408, 2);
        put(0x240C, hdr(1, 0, 0x1A10)); put(0x2410, 3);
        put(0x2414, hdr(3, 0, 0x1AFC)); put(0x2418, 4);   /* runs past 0x1B00 */
        put(0x241C, 5); put(0x2420, 6);
        put(0x2424, hdr(2, 0, 0x1A20)); put(0x2428, 7);   /* PUT after its first */
        put(0x242C, 8);
        nv2a_pb_scan(0x242C);
        CHECK(s_n == n0 + 7);
        expect(n0, 0x1A00, 1);
        expect(n0 + 1, 0x1A04, 2);
        expect(n0 + 2, 0x1A10, 3);
        expect(n0 + 3, 0x1AFC, 4);          /* one by one, from here */
        expect(n0 + 4, 0x1B00, 5);
        expect(n0 + 5, 0x1B04, 6);
        expect(n0 + 6, 0x1A20, 7);
        nv2a_pb_scan(0x2430);
        CHECK(s_n == n0 + 8);
        expect(n0 + 7, 0x1A24, 8);
        CHECK(s_get_reg == 0x2430);
        s_imm_on = 0;
    }

    /* PUT inside a packet of immediate vertex data that follows another: the
     * loop leaves it, and the walk stops at PUT with the method pending. */
    {
        int n0 = s_n;

        s_imm_on = 1;
        title_sets_get(0x2800);
        put(0x2800, hdr(2, 0, 0x1A00)); put(0x2804, 1); put(0x2808, 2);
        put(0x280C, hdr(2, 0, 0x1A20)); put(0x2810, 3); put(0x2814, 0x77);
        put(0x2818, hdr(1, 0, 0x0100)); put(0x281C, 0x99);
        nv2a_pb_scan(0x2814);               /* before its last word */
        CHECK(s_n == n0 + 3);
        expect(n0 + 2, 0x1A20, 3);
        CHECK(s_get_reg == 0x2814);
        put(0x2814, 4);
        nv2a_pb_scan(0x2818);
        CHECK(s_n == n0 + 4);
        expect(n0 + 3, 0x1A24, 4);
        CHECK(s_get_reg == 0x2818);

        /* PUT right after a header: none of its words yet. */
        n0 = s_n;
        title_sets_get(0x2C00);
        put(0x2C00, hdr(2, 0, 0x1A00)); put(0x2C04, 0x77); put(0x2C08, 0x77);
        nv2a_pb_scan(0x2C04);
        CHECK(s_n == n0);
        CHECK(s_get_reg == 0x2C04);
        put(0x2C04, 5); put(0x2C08, 6);
        put(0x2C0C, hdr(1, 0, 0x1A10)); put(0x2C10, 0x77);
        nv2a_pb_scan(0x2C10);               /* and after a following header */
        CHECK(s_n == n0 + 2);
        expect(n0, 0x1A00, 5);
        expect(n0 + 1, 0x1A04, 6);
        CHECK(s_get_reg == 0x2C10);
        put(0x2C10, 7);
        nv2a_pb_scan(0x2C14);
        CHECK(s_n == n0 + 3);
        expect(n0 + 2, 0x1A10, 7);
        CHECK(s_get_reg == 0x2C14);
        s_imm_on = 0;
    }

    /* The window's top, with the page past it faulting. */
    s_offset = (ptrdiff_t)s_top - (ptrdiff_t)(0x80000000u + RAM_BYTES - MEM_BYTES);

    /* A CALL to the window's last 16 bytes: one method and no RETURN, as
     * when the walk reads data as commands. The walk stops at the window's
     * end and snaps to PUT, instead of reading on into the page after it. */
    {
        const uint32_t seg = RAM_BYTES - 0x100u, sub = RAM_BYTES - 0x10u;
        int n0 = s_n;

        title_sets_get(seg);
        put_top(seg, sub | 2u);                            /* CALL sub */
        put_top(seg + 4, hdr(1, 0, 0x0100)); put_top(seg + 8, 7);
        put_top(sub, hdr(1, 0, 0x0200)); put_top(sub + 4, 5);   /* no RETURN */
        nv2a_pb_scan(seg + 12);
        CHECK(s_n == n0 + 1);
        expect(n0, 0x0200, 5);
        CHECK(s_get_reg == seg + 12);
    }

    /* A CALL whose target is past the window (here its first byte, the
     * page that faults) is not followed. */
    {
        const uint32_t seg = RAM_BYTES - 0x200u;
        int n0 = s_n;

        title_sets_get(seg);
        put_top(seg, RAM_BYTES | 2u);                      /* CALL 0x04000000 */
        put_top(seg + 4, hdr(1, 0, 0x0104)); put_top(seg + 8, 9);
        nv2a_pb_scan(seg + 12);
        CHECK(s_n == n0);
        CHECK(s_get_reg == seg + 12);
    }

    if (!s_fail)
        printf("nv2a pushbuffer walk: ok\n");
    return s_fail;
}
