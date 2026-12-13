/*
 * nv2a_flip_counters.h - the GPU's flip indices, and when FLIP_STALL waits.
 *
 * NV_PGRAPH_SURFACE holds three 3-bit fields: the write index, the read
 * index and the modulo both wrap at. SET_FLIP_WRITE, SET_FLIP_READ and
 * SET_FLIP_MODULO set them; FLIP_INCREMENT_WRITE moves the write index on
 * by one; a CPU write of NV_PGRAPH_INCREMENT with READ_3D set moves the
 * read index on by one, whatever the write index is. FLIP_STALL waits
 * while the two are equal. That is the whole rule, measured on a console
 * (docs/technical/flip-completion.md): a title's D3D completes a flip in
 * its vblank interrupt and writes the increment, so the GPU is never more
 * than modulo - 1 flips ahead of the title.
 *
 * Pure: the register's value comes in and goes out, so
 * tests/flip_protocol drives it without a kernel.
 */
#ifndef NV2A_FLIP_COUNTERS_H
#define NV2A_FLIP_COUNTERS_H

#include <stdint.h>

/* The pushbuffer's flip methods (3D class). */
#define NV097_SET_FLIP_READ               0x0120
#define NV097_SET_FLIP_WRITE              0x0124
#define NV097_SET_FLIP_MODULO             0x0128
#define NV097_FLIP_INCREMENT_WRITE        0x012C
#define NV097_FLIP_STALL                  0x0130

#define NV2A_FLIP_WRITE_SHIFT   20
#define NV2A_FLIP_READ_SHIFT    24
#define NV2A_FLIP_MODULO_SHIFT  28

static inline uint32_t nv2a_flip_field(uint32_t surface, int shift)
{
    return (surface >> shift) & 7u;
}

static inline uint32_t nv2a_flip_set(uint32_t surface, int shift, uint32_t v)
{
    return (surface & ~(7u << shift)) | ((v & 7u) << shift);
}

/* One on from index, wrapped at the modulo (0: the field's own 3 bits). */
static inline uint32_t nv2a_flip_next(uint32_t surface, int shift)
{
    uint32_t modulo = nv2a_flip_field(surface, NV2A_FLIP_MODULO_SHIFT);
    uint32_t i = nv2a_flip_field(surface, shift) + 1u;

    return nv2a_flip_set(surface, shift, modulo ? i % modulo : i);
}

/* FLIP_INCREMENT_WRITE. */
static inline uint32_t nv2a_flip_increment_write(uint32_t surface)
{
    return nv2a_flip_next(surface, NV2A_FLIP_WRITE_SHIFT);
}

/* NV_PGRAPH_INCREMENT written with READ_3D. */
static inline uint32_t nv2a_flip_increment_read(uint32_t surface)
{
    return nv2a_flip_next(surface, NV2A_FLIP_READ_SHIFT);
}

/* Does FLIP_STALL wait? */
static inline int nv2a_flip_stalled(uint32_t surface)
{
    return nv2a_flip_field(surface, NV2A_FLIP_READ_SHIFT)
           == nv2a_flip_field(surface, NV2A_FLIP_WRITE_SHIFT);
}

/* The swap's software method, a NO_OPERATION whose low five bits are 1:
 * above them the interval in vblanks (three bits; DEFAULT and ONE are 1),
 * IMMEDIATE, and the frame buffer's address. The title's D3D handler reads
 * it from the trap and queues the flip for that many vblanks on. A forced
 * interval (1 to 3) replaces the title's and drops IMMEDIATE in the value
 * the handler will read, so the title and the GPU hold one number. 0, or
 * any other method: as it came. */
static inline uint32_t nv2a_swap_force_interval(uint32_t param, unsigned forced)
{
    if ((param & 0x1Fu) != 1u || forced < 1 || forced > 3)
        return param;
    return (param & ~(0xFu << 5)) | ((uint32_t)forced << 5);
}

#endif
