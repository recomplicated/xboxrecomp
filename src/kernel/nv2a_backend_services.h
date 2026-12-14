/*
 * What a render back end may ask of the toolkit.
 *
 * A back end (nv2a_backend.h) includes this header and its own, and no other
 * toolkit header; it declares nothing of the toolkit's itself. The window,
 * input, audio and rumble a renderer's presenter and menu use are the host's
 * services, not these (video_player.h).
 */
#ifndef NV2A_BACKEND_SERVICES_H
#define NV2A_BACKEND_SERVICES_H

#include <stddef.h>
#include <stdint.h>

/* The contract: what is handed over, nv2a_batch_transform(),
 * nv2a_batch_positions(), nv2a_batch_report() and
 * nv2a_backend_decode_texture(). */
#include "nv2a_backend_batch.h"

/* Guest memory. Guest address va is at host address
 * xbox_GetMemoryOffset() + va. xbox_GuestMapped: nonzero if all of
 * [va, va + bytes) is mapped. Any thread. */
ptrdiff_t xbox_GetMemoryOffset(void);
int xbox_GuestMapped(uint32_t va, uint32_t bytes);

/* Nonzero if [va, va + bytes) is guest memory a GPU may write: mapped, and
 * not the title's loaded image or a thread stack. Any thread. */
int nv2a_guest_writable(uint32_t va, uint64_t bytes);

/* The page guard over the contiguous window (GUEST_WINDOW_BASE, _SIZE). */
#include "guest_guard.h"

/* A register's current value: the host address of the NV2A register at
 * `offset` in its MMIO range, NULL without one. */
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);

/* Swizzled texture and surface addressing. */
#include "../d3d/d3d8_swizzle.h"

/* Frame capture, the performance counters and host time. */
#include "nv2a_capture.h"
#include "nv2a_perf.h"
#include "../platform/host_time.h"

#endif /* NV2A_BACKEND_SERVICES_H */
