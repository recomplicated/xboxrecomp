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

/* The contract: the table and what it is handed. */
#include "nv2a_backend.h"

/* For draw() only: transform vertices on the CPU, as the executor does for its
 * own drawing. out[i] is vertex first + i of the batch's index list: position
 * in real surface pixels with the clip w left in pos[3], unclipped (w may be
 * negative), colours and texture coordinates as the vertex stage put them out.
 * Returns 0 if a vertex could not be transformed. */
int nv2a_batch_transform(uint32_t first, uint32_t count, Nv2aVshOutput *out);

/* As above, for a fixed-function batch's positions before the transform.
 * Returns 0 for a skinned batch, which the composite matrix alone does not
 * place: its nv2a_batch_transform() positions are the ones to draw. */
int nv2a_batch_positions(uint32_t first, uint32_t count, float (*out)[4]);

/* Writes a visibility report (Nv2aBackend.report): `to` is the host's address
 * of it. Any thread. */
void nv2a_batch_report(void *to, uint64_t time, uint32_t pixels);

/* Decode a whole texture to 0xAARRGGBB, row-major, width*height entries.
 * Handles every format the software back end can sample (swizzled, linear,
 * DXT). Returns 0 if the format is not supported. Executor's thread. */
int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out);

/* The software back end, the executor's CPU rasteriser, which draws into guest
 * memory: for a back end that has it draw what it cannot. Executor's thread,
 * from within draw() or clear(). */
const Nv2aBackend *nv2a_backend_software(void);

/* The executor's controls. */
/* Where BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) values land: the guest VA
 * of the semaphore the title reads GPU progress from (for XDK D3D, the
 * pointer at device+0x30). The executor writes each release there once it
 * has executed everything before it -- which is
 * what lets D3D's fence waits and ring-space checks see real progress.
 *
 * ponytail: the title supplies the address instead of the executor resolving
 * the semaphore context DMA object through RAMIN. */
void nv2a_pb_set_semaphore_target(uint32_t guest_va);

/* Flips the title has made so far (FLIP_INCREMENT_WRITE), readable from any
 * thread: a hang watcher's sign that frames still come. */
uint32_t nv2a_pb_flip_count(void);

/* With flip pacing, hold every flip for `vblanks` (1 to 3: 60, 30 or 20 fps)
 * instead of what its swap asks for; 0: as asked, above 3 is ignored.
 * RECOMP_FLIP_INTERVAL sets it at the start; any thread. */
void nv2a_pb_flip_interval_set(unsigned vblanks);
unsigned nv2a_pb_flip_interval(void);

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
