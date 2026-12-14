/*
 * A back end for the executor's tests (nv2a_backend.h): records each call,
 * in order, on the thread that bound it. A draw is recorded with its
 * vertices as nv2a_batch_transform() hands them over, in index order.
 */
#ifndef NV2A_BACKEND_FIXTURE_H
#define NV2A_BACKEND_FIXTURE_H

#include <stddef.h>
#include <stdint.h>

#include "nv2a_backend.h"
#include "nv2a_backend_services.h"

#define NV2A_BACKEND_FIXTURE_MAX_EVENTS 64
#define NV2A_BACKEND_FIXTURE_MAX_VERTICES 16

typedef enum {
    NV2A_BACKEND_FIXTURE_CLEAR = 1,
    NV2A_BACKEND_FIXTURE_DRAW,
    NV2A_BACKEND_FIXTURE_SYNC,
    NV2A_BACKEND_FIXTURE_FLIP,
} Nv2aBackendFixtureEventType;

/* A transformed vertex: screen position, 1/w, the front diffuse colour packed
 * 0xAARRGGBB, stage 0's coordinates. */
typedef struct {
    float x, y, z, rhw;
    uint32_t diffuse;
    float u, v;
} Nv2aFixtureVertex;

typedef struct {
    Nv2aBackendFixtureEventType type;
    Nv2aTarget target;
    Nv2aRenderState state;
    uint32_t clear_flags;
    uint32_t clear_argb;
    uint32_t clear_zstencil;
    uint32_t prim;
    uint32_t count;                     /* the batch's indices */
    int transformed;                    /* nv2a_batch_transform() answered */
    Nv2aFixtureVertex vertices[NV2A_BACKEND_FIXTURE_MAX_VERTICES];
    int textured;                       /* stage 0 can be sampled */
    Nv2aPresent present;
    uint32_t sync_va;
    uint64_t sync_bytes;
    int sync_cause;
} Nv2aBackendFixtureEvent;

struct Nv2aBackendFixture;
typedef void (*Nv2aBackendFixtureObserver)(
    struct Nv2aBackendFixture *fixture,
    const Nv2aBackendFixtureEvent *event,
    void *opaque);

typedef struct Nv2aBackendFixture {
    Nv2aBackend backend;                /* register this */
    int draws;
    int clears;
    int syncs;
    int flips;
    int flip_answer;                    /* what flip() returns: 1 shown */
    Nv2aTarget target;
    Nv2aRenderState rs;
    uint32_t prim;
    uint32_t count;
    int transformed;
    Nv2aFixtureVertex v[NV2A_BACKEND_FIXTURE_MAX_VERTICES];
    int textured;
    uint32_t clear_flags;
    uint32_t clear_argb;
    uint32_t clear_zstencil;
    Nv2aBackendFixtureEvent events[NV2A_BACKEND_FIXTURE_MAX_EVENTS];
    size_t event_count;
    unsigned dropped_events;
    unsigned thread_mismatches;
    Nv2aBackendFixtureObserver observer;
    void *observer_opaque;
} Nv2aBackendFixture;

/* `caps`: NV2A_BACKEND_CAP_*. `sync`: whether the table has sync(). */
void nv2a_backend_fixture_init(Nv2aBackendFixture *fixture, uint32_t caps, int sync);
void nv2a_backend_fixture_reset(Nv2aBackendFixture *fixture);
void nv2a_backend_fixture_set_observer(
    Nv2aBackendFixture *fixture,
    Nv2aBackendFixtureObserver observer,
    void *opaque);
/* Makes `fixture` the one the table's calls record into, on this thread. */
const Nv2aBackend *nv2a_backend_fixture_bind(Nv2aBackendFixture *fixture);

#endif
