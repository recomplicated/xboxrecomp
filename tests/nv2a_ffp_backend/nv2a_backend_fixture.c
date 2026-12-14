#include "nv2a_backend_fixture.h"

#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef DWORD FixtureThread;
static FixtureThread current_thread(void) { return GetCurrentThreadId(); }
static int same_thread(FixtureThread a, FixtureThread b) { return a == b; }
#else
#include <pthread.h>
typedef pthread_t FixtureThread;
static FixtureThread current_thread(void) { return pthread_self(); }
static int same_thread(FixtureThread a, FixtureThread b)
{
    return pthread_equal(a, b);
}
#endif

static Nv2aBackendFixture *s_active;
static FixtureThread s_expected_thread;
static int s_expected_thread_valid;

static void check_thread(Nv2aBackendFixture *fixture)
{
    if (!s_expected_thread_valid ||
        !same_thread(s_expected_thread, current_thread()))
        fixture->thread_mismatches++;
}

static Nv2aBackendFixtureEvent *new_event(
    Nv2aBackendFixture *fixture,
    Nv2aBackendFixtureEventType type)
{
    Nv2aBackendFixtureEvent *event;

    if (fixture->event_count >= NV2A_BACKEND_FIXTURE_MAX_EVENTS) {
        fixture->dropped_events++;
        return NULL;
    }
    event = &fixture->events[fixture->event_count++];
    memset(event, 0, sizeof(*event));
    event->type = type;
    return event;
}

static void notify(Nv2aBackendFixture *fixture,
                   Nv2aBackendFixtureEvent *event)
{
    if (event && fixture->observer)
        fixture->observer(fixture, event, fixture->observer_opaque);
}

/* As the executor packs a colour: each channel clamped, rounded. */
static uint32_t pack(const float c[4])
{
    uint32_t b[4];
    int i;

    for (i = 0; i < 4; i++) {
        float f = c[i] < 0.0f ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);
        b[i] = (uint32_t)(f * 255.0f + 0.5f);
    }
    return (b[3] << 24) | (b[0] << 16) | (b[1] << 8) | b[2];
}

static void fixture_clear(const Nv2aTarget *target,
                          const Nv2aRenderState *state,
                          const Nv2aRawClear *c)
{
    Nv2aBackendFixture *fixture = s_active;
    Nv2aBackendFixtureEvent *event;

    if (!fixture)
        return;
    check_thread(fixture);
    fixture->clears++;
    fixture->target = *target;
    fixture->rs = *state;
    fixture->clear_flags = c->flags;
    fixture->clear_argb = c->argb;
    fixture->clear_zstencil = c->zstencil;

    event = new_event(fixture, NV2A_BACKEND_FIXTURE_CLEAR);
    if (event) {
        event->target = *target;
        event->state = *state;
        event->clear_flags = c->flags;
        event->clear_argb = c->argb;
        event->clear_zstencil = c->zstencil;
    }
    notify(fixture, event);
}

static void fixture_draw(const Nv2aRawBatch *b)
{
    Nv2aBackendFixture *fixture = s_active;
    Nv2aBackendFixtureEvent *event;
    Nv2aVshOutput out[NV2A_BACKEND_FIXTURE_MAX_VERTICES];
    uint32_t n, i;

    if (!fixture)
        return;
    check_thread(fixture);
    fixture->draws++;
    fixture->target = *b->target;
    fixture->rs = *b->state;
    fixture->prim = b->prim;
    fixture->count = b->index_count;
    fixture->textured = b->textures[0].valid;
    n = b->index_count < NV2A_BACKEND_FIXTURE_MAX_VERTICES
      ? b->index_count : NV2A_BACKEND_FIXTURE_MAX_VERTICES;
    memset(fixture->v, 0, sizeof fixture->v);
    fixture->transformed = nv2a_batch_transform(0, n, out);
    if (fixture->transformed)
        for (i = 0; i < n; i++) {
            Nv2aFixtureVertex *o = &fixture->v[i];

            o->x = out[i].pos[0];
            o->y = out[i].pos[1];
            o->z = out[i].pos[2];
            o->rhw = 1.0f / out[i].pos[3];
            o->diffuse = pack(out[i].d0);
            o->u = out[i].tex[0][0];
            o->v = out[i].tex[0][1];
        }

    event = new_event(fixture, NV2A_BACKEND_FIXTURE_DRAW);
    if (event) {
        event->target = *b->target;
        event->state = *b->state;
        event->prim = b->prim;
        event->count = b->index_count;
        event->transformed = fixture->transformed;
        event->textured = fixture->textured;
        memcpy(event->vertices, fixture->v, sizeof event->vertices);
    }
    notify(fixture, event);
}

static int fixture_flip(const Nv2aPresent *p)
{
    Nv2aBackendFixture *fixture = s_active;
    Nv2aBackendFixtureEvent *event;

    if (!fixture)
        return 0;
    check_thread(fixture);
    fixture->flips++;
    event = new_event(fixture, NV2A_BACKEND_FIXTURE_FLIP);
    if (event)
        event->present = *p;
    notify(fixture, event);
    return fixture->flip_answer;
}

static void fixture_sync(uint32_t va, uint64_t bytes, int cause)
{
    Nv2aBackendFixture *fixture = s_active;
    Nv2aBackendFixtureEvent *event;

    if (!fixture)
        return;
    check_thread(fixture);
    fixture->syncs++;
    event = new_event(fixture, NV2A_BACKEND_FIXTURE_SYNC);
    if (event) {
        event->sync_va = va;
        event->sync_bytes = bytes;
        event->sync_cause = cause;
    }
    notify(fixture, event);
}

void nv2a_backend_fixture_init(Nv2aBackendFixture *fixture, uint32_t caps, int sync)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->backend.version = NV2A_BACKEND_VERSION;
    fixture->backend.size = sizeof fixture->backend;
    fixture->backend.caps = caps;
    fixture->backend.clear = fixture_clear;
    fixture->backend.draw = fixture_draw;
    fixture->backend.flip = fixture_flip;
    fixture->backend.sync = sync ? fixture_sync : NULL;
}

void nv2a_backend_fixture_reset(Nv2aBackendFixture *fixture)
{
    Nv2aBackend backend = fixture->backend;
    Nv2aBackendFixtureObserver observer = fixture->observer;
    void *observer_opaque = fixture->observer_opaque;
    int flip_answer = fixture->flip_answer;

    memset(fixture, 0, sizeof(*fixture));
    fixture->backend = backend;
    fixture->observer = observer;
    fixture->observer_opaque = observer_opaque;
    fixture->flip_answer = flip_answer;
}

void nv2a_backend_fixture_set_observer(
    Nv2aBackendFixture *fixture,
    Nv2aBackendFixtureObserver observer,
    void *opaque)
{
    fixture->observer = observer;
    fixture->observer_opaque = opaque;
}

const Nv2aBackend *nv2a_backend_fixture_bind(Nv2aBackendFixture *fixture)
{
    s_active = fixture;
    s_expected_thread = current_thread();
    s_expected_thread_valid = 1;
    return &fixture->backend;
}
