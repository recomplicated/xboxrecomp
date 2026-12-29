/*
 * What the files of the guest's memory layout share with each other and with
 * nothing else: xbox_memory_layout.c maps the guest's memory, guest_heap.c
 * hands it out, mmio_traps.c and nv2a_device.c play the devices in it,
 * guest_watch.c looks at it for debugging.
 */
#ifndef MEMORY_LAYOUT_PRIVATE_H
#define MEMORY_LAYOUT_PRIVATE_H

#include <stddef.h>
#include <stdint.h>

#include "platform/xbox_winnt.h"
#include "xbox_memory_layout.h"

/* ---- xbox_memory_layout.c ---- */

extern void *g_memory_base;
extern ptrdiff_t g_memory_offset;
extern void *g_tiled_view;
extern void *g_contig_memory;
extern HANDLE g_contig_mapping;
extern void *g_mcpx_memory;
extern void *g_flash_memory;
extern uint32_t g_image_bytes, g_image_preload_bytes;
extern uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size;

/* The guest's registers (recomp_types.h), and the last indirect calls. */
#ifndef RECOMP_REGS_IN_ONE
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp, g_ebp;
extern RECOMP_TLS uint32_t g_seh_ebp;
#endif
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)

/* ---- guest_heap.c ---- */

void xbox_heap_reset_base(void);

/* ---- mmio_traps.c ---- */

extern int g_apu_mmio_trapped;
void ac97_arm_write_trap(void);

/* The part of that window MemoryLayoutInit actually traps: registers and the
 * voice processor. The GP and EP DSP memories above stay RAM (see there).
 * tools/recomp/lifter.py APU_MMIO_TRAP_HI is the same bound. */
#define APU_TRAP_BYTES 0x00030000u

/* ---- nv2a_device.c ---- */

extern void *g_nv2a_memory;
extern HANDLE g_nv2a_section;
extern HANDLE g_nv2a_ack_thread;
extern volatile LONG g_nv2a_ack_stop;
extern void *g_mcpx_regs;
int pgraph_decode_wanted(void);
void xbox_Nv2aAckStart(void);
/* POSIX: a title's write to PGRAPH or PCRTC. 1 when it was done. */
int xbox_Nv2aPosixFault(void *ucv, uintptr_t fault);

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Not acknowledged here, only reported. DDS9 reads the USER pair and never
 * reaches the fallback, so every value in this block is zero for the one
 * title that was traced -- mirroring PUT to GET would be a guess dressed as
 * a handshake. The watchdog prints them so the next title to spin here is
 * diagnosed from data instead.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu

#endif /* MEMORY_LAYOUT_PRIVATE_H */
