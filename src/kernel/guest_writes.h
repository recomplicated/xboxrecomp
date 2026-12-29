/*
 * Which pages of the contiguous window were written since a moment, for a
 * renderer that would otherwise compare or hash memory to find out.
 *
 * guest_writes_mark() makes the pages read-only in both views of the window
 * (0x80000000 and the tiled aperture at 0xF0000000). The first write to one,
 * from any thread, faults; the handler notes it, makes the page writable and
 * the write goes on, waiting for nobody. A page written to again and again is
 * left writable for a while: it counts as written.
 *
 * A system call given a read-only page fails instead: whoever hands one a guest
 * pointer to write to calls guest_guard_access() first, which tells this too.
 *
 * Off until guest_writes_start(). Not together with guest_guard_set(), which
 * protects the same pages.
 */
#ifndef GUEST_WRITES_H
#define GUEST_WRITES_H

#include <stddef.h>
#include <stdint.h>

/* 0: the window is not where it can be watched. Off Windows the title's fault
 * handler has to call xbox_PosixMmioFault(). */
int guest_writes_start(void);
/* All pages writable, and nothing known. */
void guest_writes_stop(void);

/* From here on, writes to [va, va + bytes) are noted. Take it before looking at
 * the memory. 0: they cannot be. */
uint32_t guest_writes_mark(uint32_t va, uint32_t bytes);
/* Whether any of its pages may have been written to since `mark`. */
int guest_writes_since(uint32_t va, uint32_t bytes, uint32_t mark);

/* Once a frame. */
void guest_writes_frame(void);
/* Pages opened by a write since the start. */
extern volatile long g_guest_writes_faults;

/* A fault at host address `at`: 1 if the access can be tried again. Any thread. */
int guest_writes_fault(uintptr_t at);
/* [p, p + bytes) is about to be written by the system. */
void guest_writes_access(const void *p, size_t bytes);

#endif
