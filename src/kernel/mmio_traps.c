/*
 * Device registers whose accesses fault: the AC'97 reset, the APU and the
 * USB controller.
 */
#include "guest_writes.h"
#include "xbox_memory_layout.h"
#include "platform/host_log.h"
#include "memory_layout_private.h"
#include "kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
static RECOMP_TLS int s_ac97_stepping = 0;

static void ac97_clear_reset_bits(void)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)g_ac97_page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits();
        VirtualProtect(g_ac97_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_ac97_page
                && fault < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            if (!VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. */
    (void)ep;
    (void)s_ac97_stepping;
    (void)ac97_clear_reset_bits;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32) && (defined(__aarch64__) \
        || (defined(__x86_64__) && defined(__linux__)))
#if defined(__aarch64__)
#include "../platform/mmio_decode_a64.h"
#else
#include "../platform/mmio_decode_x86_64.h"
#endif
#include <sys/mman.h>
#include <unistd.h>
static size_t g_ac97_hsize;    /* host page: 16 KB on arm64 Darwin */

static uint64_t ac97_posix_rd(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;
    memcpy(&v, (char *)dev + off, size > 8 ? 8 : size);
    return v;
}

static void ac97_posix_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    memcpy((char *)dev + off, &v, size > 8 ? 8 : size);
}

/* POSIX arm64 half of the AC'97 write trap: the page is PROT_READ, so a
 * write arrives as SIGBUS/SIGSEGV; the title's fault handler reaches this
 * through xbox_PosixMmioFault before reporting. The store is emulated onto
 * the page (open for the moment), the controller's reaction applied, and the
 * page closed again. Returns 1 when the fault was this trap and the access
 * was serviced. */
static volatile int g_ac97_posix_lock;

int xbox_Ac97PosixFault(void *ucv, uintptr_t fault)
{
    int ok;

    if (!g_ac97_page || fault < (uintptr_t)g_ac97_page
            || fault >= (uintptr_t)g_ac97_page + g_ac97_hsize)
        return 0;
    /* One trap at a time. The page is open process-wide while the store is
     * emulated, so a second thread trapping in that window would have its
     * page closed under it by the first thread's mprotect and fault inside
     * the emulation. Spin: the window is a few hundred instructions, and a
     * plain store from another thread while the page is open is still
     * caught by the sweep below if it lands before it; one landing between
     * the sweep and the close keeps its RR bit until the next trap. That
     * residual needs two threads resetting channels at once, which
     * DirectSound's single-threaded init never does. */
    while (__atomic_exchange_n(&g_ac97_posix_lock, 1, __ATOMIC_ACQUIRE))
        ;
    /* Not opened: the emulated store would fault again on this thread,
     * which holds the lock it would then spin on. Let it be reported. */
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ | PROT_WRITE) != 0) {
        __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
        return 0;
    }
#if defined(__aarch64__)
    ok = mmio_emulate_a64((ucontext_t *)ucv,
                          (uint32_t)(fault - (uintptr_t)g_ac97_page),
                          g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#else
    ok = mmio_emulate_x86_64((ucontext_t *)ucv,
                             (uint32_t)(fault - (uintptr_t)g_ac97_page),
                             g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#endif
    if (ok)
        ac97_clear_reset_bits();
    mprotect(g_ac97_page, g_ac97_hsize, PROT_READ);
    __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
    return ok;
}
#endif

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
#if !defined(_WIN32) && !defined(__aarch64__) \
        && !(defined(__x86_64__) && defined(__linux__))
    /* No POSIX decoder for this host's stores: a trapped write would be a
     * fault nothing services. Leave the page writable. */
    (void)old;
    xbox_HostLog("  AC97: bus-master write trap not available on this"
                 " host; a channel reset will spin\n");
    return;
#endif
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
#if !defined(_WIN32) && defined(__aarch64__)
    (void)old;
    g_ac97_hsize = (size_t)sysconf(_SC_PAGESIZE);
    if (g_ac97_hsize < AC97_TRAP_BYTES)
        g_ac97_hsize = AC97_TRAP_BYTES;
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ) != 0) {
        g_ac97_page = NULL;
        xbox_HostLog("  AC97: could not arm the bus-master write trap;"
                     " a channel reset will spin\n");
        return;
    }
    xbox_HostLog("  AC97: bus-master writes trapped at 0x%08X"
                 " (POSIX; channel reset completes on write)\n",
                 XBOX_MCPX_BASE + AC97_NABM_OFFSET);
    return;
#endif
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        xbox_HostLog("  AC97: could not arm the bus-master write trap;"
                     " a channel reset will spin\n");
        return;
    }
    xbox_HostLog("  AC97: bus-master writes trapped at 0x%08X"
                 " (channel reset completes on write)\n",
                 XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

/*
 * Trapped-MMIO dispatch: one call for a title's fault handler.
 *
 * Three models answer hardware registers by faulting on them -- the APU, the
 * AC'97 bus-master page and the USB OHCI controllers -- and each has its own
 * handler. A title's fault handler had to call them one by one, and one whose
 * handler missed a model died at that device's first register access. These
 * route the fault to whichever model owns the address and return 1 when it
 * was serviced, so the caller resumes the thread instead of reporting a
 * crash. They only re-route: each model's own handler does the work.
 */
#include "apu/apu.h"
#include "usb/ohci.h"

#define MMIO_APU_BASE 0xFE800000u   /* what MemoryLayoutInit unmaps for the APU */
#define MMIO_APU_END  0xFE880000u

extern MCPXAPUState *g_apu_state;   /* apu_mmio_hook.c; NULL until audio is up */
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counters nv2a_device.c ticks must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
int g_apu_mmio_trapped = 0;

/* The guest VA a host fault address names. Only an address inside the 4 GB
 * guest window names one: truncating the offset to 32 bits would let a host
 * address far above it alias into a device range. */
static int mmio_fault_va(uintptr_t fault, uint32_t *va)
{
    uintptr_t base = (uintptr_t)xbox_GetMemoryOffset();
    uint64_t rel = (uint64_t)fault - (uint64_t)base;

    if (fault < base || rel >= 0x100000000ull)
        return 0;
    *va = (uint32_t)rel;
    return 1;
}

/* A constant-address mov into the trapped APU window, called from generated
 * code (XBOX_MMIO_R and _W in recomp_types.h) instead of faulting. Under Proton
 * each fault is a Wine exception dispatch of about 51 us, and DirectSound
 * makes thousands of these accesses a second in play. The model is called
 * under exactly the conditions in which the same access would fault and be
 * serviced; otherwise (audio off, the model not up yet, an offset the trap
 * does not cover) this is the plain access the generated code made before,
 * at the same width, faulting just as it did. */
uint32_t xbox_MmioRead(uint32_t va, int size)
{
    uint32_t off = va - MMIO_APU_BASE;

    if (g_apu_mmio_trapped && off < APU_TRAP_BYTES && g_apu_state)
        return apu_hook_direct_rd(off, size);
    switch (size) {
    case 1:  return *(volatile uint8_t *)((uintptr_t)va + g_memory_offset);
    case 2:  return *(volatile uint16_t *)((uintptr_t)va + g_memory_offset);
    default: return *(volatile uint32_t *)((uintptr_t)va + g_memory_offset);
    }
}

void xbox_MmioWrite(uint32_t va, uint32_t value, int size)
{
    uint32_t off = va - MMIO_APU_BASE;

    if (g_apu_mmio_trapped && off < APU_TRAP_BYTES && g_apu_state) {
        apu_hook_direct_wr(off, value, size);
        return;
    }
    switch (size) {
    case 1:  *(volatile uint8_t *)((uintptr_t)va + g_memory_offset) = (uint8_t)value; break;
    case 2:  *(volatile uint16_t *)((uintptr_t)va + g_memory_offset) = (uint16_t)value; break;
    default: *(volatile uint32_t *)((uintptr_t)va + g_memory_offset) = value; break;
    }
}

#if defined(_WIN32)
extern bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);

/* Win32: call from the title's VEH for an access violation; on 1, return
 * EXCEPTION_CONTINUE_EXECUTION. APU, then OHCI. The AC'97 page needs no call
 * here: its trap is a VEH of its own, installed first, because it single-steps
 * the write and so has to see the EXCEPTION_SINGLE_STEP that follows. */
int xbox_VehMmioFault(void *exception_pointers)
{
    PEXCEPTION_POINTERS ep = (PEXCEPTION_POINTERS)exception_pointers;
    uintptr_t fault;
    uint32_t va;

    if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return 0;
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (!mmio_fault_va(fault, &va))
        return 0;
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio(ep->ContextRecord, fault, va,
                   ep->ExceptionRecord->ExceptionInformation[0] ? 1 : 0);
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ep->ContextRecord, va);
    return 0;
}
#else
#if defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))
extern bool apu_hook_handle_mmio_posix(void *ucv, uintptr_t fault_addr,
                                       uint32_t fault_xbox_va, int is_write);
extern bool nv2a_hook_handle_mmio_posix(void *ucv, uint32_t fault_xbox_va);
#endif

/* POSIX: call from the title's SIGBUS/SIGSEGV handler (SA_SIGINFO) with its
 * ucontext_t * and si_addr; on 1, return from the handler and the thread
 * resumes after the emulated instruction. APU, AC'97, NV2A, then OHCI. Linux
 * arm64 and Linux x86-64 have decoders; elsewhere nothing is trapped and this
 * returns 0. */
int xbox_PosixMmioFault(void *ucv, uintptr_t fault)
{
#if defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))
    uint32_t va;

    if (guest_writes_fault(fault))
        return 1;
    if (!mmio_fault_va(fault, &va))
        return 0;
    /* The APU decodes the direction from the opcode; is_write is advisory. */
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio_posix(ucv, fault, va, 0);
    if (xbox_Ac97PosixFault(ucv, fault))
        return 1;
    if (xbox_Nv2aPosixFault(ucv, fault))
        return 1;
    if (va >= 0xFD000000u && va < 0xFE000000u)
        return nv2a_hook_handle_mmio_posix(ucv, va);
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ucv, va);
#else
    (void)ucv; (void)fault;
#endif
    return 0;
}
#endif
