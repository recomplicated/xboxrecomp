/* What nv2a_pb_exec.c expects of the rest of the runtime, as do-nothing
 * stubs for a test that builds the executor alone. Include it once, in the
 * test's one source file, after its guest memory is declared.
 *
 * Before the include, a test may define:
 *   NV2A_STUBS_MEM             the guest memory's base (default: s_mem)
 *   NV2A_STUBS_OWN_PHYS        it defines xbox_mem2_phys_to_guest
 *   NV2A_STUBS_OWN_HOST_FRAME  it defines xbox_HostFrameDone and
 *                              xbox_HostFrameDrawing
 *   NV2A_STUBS_OWN_CLOCK       it defines xbox_VblankCount and xbox_HostNowNs
 *   NV2A_STUBS_OWN_REGS        it defines xbox_Nv2aRegPtr */
#ifndef NV2A_EXEC_STUBS_H
#define NV2A_EXEC_STUBS_H

#include <stddef.h>
#include <stdint.h>
#include "../../src/video/host_window.h"   /* HostFrame */
#include "../../src/kernel/nv2a_capture.h"  /* Nv2aPbWalkHooks */

#ifndef NV2A_STUBS_MEM
#define NV2A_STUBS_MEM s_mem
#endif

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)NV2A_STUBS_MEM; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;

/* No memory layout: an offset is used as it is. */
#ifndef NV2A_STUBS_OWN_PHYS
int xbox_mem2_phys_to_guest(uint32_t pa, uint32_t *va) { (void)pa; (void)va; return 0; }
#endif
/* Guest memory: 64 MB from 0 and the contiguous window. */
int xbox_GuestMapped(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;
    return end <= 0x04000000u
        || (va >= 0x80000000u && end <= 0x80000000u + 0x04000000u);
}

#ifndef NV2A_STUBS_OWN_HOST_FRAME
void xbox_HostFrameDone(const HostFrame *f) { (void)f; }
void xbox_HostFrameDrawing(const HostFrame *f) { (void)f; }
#endif

#ifndef NV2A_STUBS_OWN_CLOCK
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
#endif

/* The software-method trap is never raised, and no flip waits. */
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
void xbox_Nv2aPgraphTrapWait(void) { }
void xbox_Nv2aFlipMethod(uint32_t method, uint32_t param) { (void)method; (void)param; }
int xbox_Nv2aFlipStall(void) { return 0; }

/* No title thread sleeps on the progress word. */
void xbox_CpuDeviceEvent(void) { }

/* No pushbuffer walk: nv2a_capture.c has none to follow. */
void nv2a_pb_walk_capture(const Nv2aPbWalkHooks *hooks) { (void)hooks; }

/* No device registers. */
#ifndef NV2A_STUBS_OWN_REGS
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
#endif

#endif
