#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_backend.h"
#include "nv2a_backend_fixture.h"

#define MEM_BYTES 0x10000u
#define FB_ADDR 0x8000u
#define OLD_PIXEL 0xFF123456u
#define NEW_PIXEL 0xFFABCDEFu

static uint32_t s_memory[MEM_BYTES / sizeof(uint32_t)];
static uint8_t *const s_mem = (uint8_t *)s_memory;
static int s_fail;
static unsigned s_events[8], s_event_count, s_present_count, s_draw_count;
static uint32_t s_presented[4], s_presented_va[4];
static int s_flip_writes;
static Nv2aBackendFixture s_backend;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; \
} } while (0)

enum { EVENT_SYNC = 1, EVENT_PRESENT, EVENT_FLIP };

#define NV2A_STUBS_OWN_HOST_FRAME
#define NV2A_STUBS_OWN_CLOCK
#include "../common/nv2a_exec_stubs.h"
static uint32_t s_vblanks;
static uint64_t s_now_ns;
uint32_t xbox_VblankCount(void) { return s_vblanks; }
uint64_t xbox_HostNowNs(void) { return s_now_ns; }

static void event(unsigned value)
{
    CHECK(s_event_count < sizeof s_events / sizeof s_events[0]);
    if (s_event_count < sizeof s_events / sizeof s_events[0])
        s_events[s_event_count++] = value;
}

void xbox_HostFrameDrawing(const HostFrame *f) { (void)f; }

/* A frame the host shows from guest memory, as its window would; one the
 * back end showed itself is only counted. */
static unsigned s_shown_by_backend;
void xbox_HostFrameDone(const HostFrame *f)
{
    uint32_t va = f->va;

    if (va && f->shown)
        s_shown_by_backend++;
    if (!va || f->shown)
        return;
    event(EVENT_PRESENT);
    CHECK(s_present_count < sizeof s_presented / sizeof s_presented[0]);
    CHECK(va <= MEM_BYTES - sizeof(uint32_t));
    if (s_present_count < sizeof s_presented / sizeof s_presented[0] &&
        va <= MEM_BYTES - sizeof(uint32_t)) {
        s_presented_va[s_present_count] = va;
        memcpy(&s_presented[s_present_count], s_mem + va, sizeof(uint32_t));
        s_present_count++;
    }
}

static void write_pixel(uint32_t pixel) { memcpy(s_mem + FB_ADDR, &pixel, sizeof pixel); }

/* The back end keeps NEW_PIXEL on its side: it reaches guest memory when the
 * flip writes it there (s_flip_writes) or when a sync asks. */
static uint32_t s_sync_va, s_sync_cause;
static uint64_t s_sync_bytes;
static Nv2aPresent s_flipped;
static void observe_backend(Nv2aBackendFixture *fixture,
                            const Nv2aBackendFixtureEvent *backend_event,
                            void *opaque)
{
    (void)fixture;
    (void)opaque;
    switch (backend_event->type) {
    case NV2A_BACKEND_FIXTURE_DRAW:
        CHECK(backend_event->target.color_va == FB_ADDR);
        s_draw_count++;
        break;
    case NV2A_BACKEND_FIXTURE_SYNC:
        event(EVENT_SYNC);
        s_sync_va = backend_event->sync_va;
        s_sync_bytes = backend_event->sync_bytes;
        s_sync_cause = (uint32_t)backend_event->sync_cause;
        write_pixel(NEW_PIXEL);
        break;
    case NV2A_BACKEND_FIXTURE_FLIP:
        event(EVENT_FLIP);
        s_flipped = backend_event->present;
        if (s_flip_writes)
            write_pixel(NEW_PIXEL);
        break;
    case NV2A_BACKEND_FIXTURE_CLEAR:
        break;
    }
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void method(uint32_t number, uint32_t value) { nv2a_pb_exec_method(0, number, value); }
static void write_float(uint32_t address, float value) { memcpy(s_mem + address, &value, 4); }

static void reset_events(void)
{
    memset(s_events, 0, sizeof s_events);
    memset(s_presented, 0, sizeof s_presented);
    memset(s_presented_va, 0, sizeof s_presented_va);
    s_event_count = s_present_count = 0;
    s_draw_count = 0;
    s_flip_writes = 0;
    s_sync_va = s_sync_cause = 0;
    s_sync_bytes = 0;
    memset(&s_flipped, 0, sizeof s_flipped);
    nv2a_backend_fixture_reset(&s_backend);
}

static void dump_path(char *path, size_t size, const char *prefix, unsigned sequence)
{
    int n = snprintf(path, size, "%s%05u.bmp", prefix, sequence);
    if (n < 0 || (size_t)n >= size) {
        fprintf(stderr, "framebuffer dump path is too long\n");
        exit(1);
    }
}

static void check_dump(const char *prefix, unsigned sequence, uint32_t expected)
{
    char path[512];
    uint8_t bgr[3];
    dump_path(path, sizeof path, prefix, sequence);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK(fseek(f, 54, SEEK_SET) == 0);
    if (fread(bgr, 1, sizeof bgr, f) != sizeof bgr) {
        fprintf(stderr, "cannot read pixel from %s\n", path);
        s_fail = 1;
    } else {
        CHECK(bgr[0] == (expected & 0xFFu));
        CHECK(bgr[1] == ((expected >> 8) & 0xFFu));
        CHECK(bgr[2] == ((expected >> 16) & 0xFFu));
    }
    CHECK(fclose(f) == 0);
    CHECK(remove(path) == 0);
}

static void flip_and_check_dump(const char *prefix, unsigned sequence, uint32_t expected)
{
    char path[512];
    dump_path(path, sizeof path, prefix, sequence);
    FILE *old = fopen(path, "rb");
    if (old) {
        fclose(old);
        fprintf(stderr, "refusing to overwrite an existing dump: %s\n", path);
        exit(1);
    }
    method(0x0130, 0);
    check_dump(prefix, sequence, expected);
}

static void draw_to_first_surface(void)
{
    static const float pos[3][3] = {{0, 0, 0}, {16, 0, 0}, {0, 16, 0}};
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 3; j++)
            write_float(0x2000 + i * 12u + j * 4u, pos[i][j]);
    method(0x1720, 0x2000);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    method(0x17FC, 5);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
    CHECK(s_draw_count == 1);
    method(0x0210, 0x9000);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "expected the framebuffer dump prefix\n");
        return 2;
    }
    nv2a_backend_fixture_init(&s_backend, 0, 1);
    nv2a_backend_fixture_set_observer(&s_backend, observe_backend, NULL);
    method(0x0208, 0x0008);
    method(0x0200, 1u << 16);
    method(0x0204, 1u << 16);
    method(0x020C, 4);
    method(0x0210, FB_ADDR);

    /* The software back end: guest memory is the picture. */
    reset_events();
    write_pixel(OLD_PIXEL);
    flip_and_check_dump(argv[1], 0, OLD_PIXEL);
    CHECK(s_event_count == 1 && s_events[0] == EVENT_PRESENT);
    CHECK(s_present_count == 1 && s_presented[0] == OLD_PIXEL);

    /* A back end that leaves the picture to guest memory writes it there in
     * flip(), before the window's copy; the dump asks for its range. */
    CHECK(nv2a_backend_register(nv2a_backend_fixture_bind(&s_backend)));
    s_backend.flip_answer = 0;
    reset_events();
    write_pixel(OLD_PIXEL);
    s_flip_writes = 1;
    draw_to_first_surface();
    flip_and_check_dump(argv[1], 1, NEW_PIXEL);
    CHECK(s_event_count == 3 && s_events[0] == EVENT_FLIP &&
          s_events[1] == EVENT_PRESENT && s_events[2] == EVENT_SYNC);
    CHECK(s_present_count == 1 && s_presented_va[0] == FB_ADDR && s_presented[0] == NEW_PIXEL);
    CHECK(s_flipped.va == FB_ADDR && s_flipped.pitch == 4 && s_flipped.aa_sy == 1);
    CHECK(s_sync_cause == NV2A_SYNC_DUMP && s_sync_va == FB_ADDR && s_sync_bytes >= 4);

    /* One that shows the picture itself: no window copy, and the dump still
     * reads guest memory once sync() has stored it. */
    method(0x0210, FB_ADDR);
    s_backend.flip_answer = 1;
    reset_events();
    write_pixel(OLD_PIXEL);
    flip_and_check_dump(argv[1], 2, NEW_PIXEL);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_FLIP && s_events[1] == EVENT_SYNC);
    CHECK(s_present_count == 0 && s_shown_by_backend == 1);
    CHECK(s_flipped.va == FB_ADDR && s_flipped.pitch == 4);

    /* Without sync() the dump reads what guest memory holds. */
    nv2a_backend_fixture_init(&s_backend, 0, 0);
    nv2a_backend_fixture_set_observer(&s_backend, observe_backend, NULL);
    CHECK(nv2a_backend_register(nv2a_backend_fixture_bind(&s_backend)));
    s_backend.flip_answer = 0;
    reset_events();
    write_pixel(OLD_PIXEL);
    flip_and_check_dump(argv[1], 3, OLD_PIXEL);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_FLIP && s_events[1] == EVENT_PRESENT);
    CHECK(s_present_count == 1 && s_presented[0] == OLD_PIXEL);

    /* Unregistered: the software back end again, and the table hears nothing. */
    CHECK(nv2a_backend_register(NULL));
    reset_events();
    write_pixel(OLD_PIXEL);
    flip_and_check_dump(argv[1], 4, OLD_PIXEL);
    CHECK(s_event_count == 1 && s_events[0] == EVENT_PRESENT);
    CHECK(s_present_count == 1 && s_presented[0] == OLD_PIXEL);
    CHECK(s_backend.flips == 0 && s_backend.syncs == 0);
    CHECK(s_backend.thread_mismatches == 0 && s_backend.dropped_events == 0);
    CHECK(s_shown_by_backend == 1);

    if (!s_fail)
        puts("NV2A present synchronization: ok");
    return s_fail;
}
