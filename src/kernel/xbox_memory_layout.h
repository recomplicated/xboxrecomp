/**
 * Xbox Memory Layout Compatibility
 *
 * The Xbox has 64MB of unified memory shared between CPU and GPU.
 * Memory is identity-mapped (physical == virtual for most of it).
 * Game code and data are linked to specific address ranges which vary
 * per game. Section addresses are parsed dynamically from the XBE header
 * at runtime, so this module works with ANY Xbox game.
 *
 * The layout:
 * 1. RAM is a section (CreateFileMapping) mapped at guest 0, so other
 *    views can show the same pages (the tiled aperture, the image's
 *    physical numbers).
 * 2. The XBE's sections are copied to their Xbox VAs.
 * 3. The arena above RAM holds the toolkit region, the main stack and the
 *    heap (memory model 2, guest_phys.c); the contiguous window at
 *    0x80000000 has storage of its own.
 * 4. The device apertures, the TIB and the kernel data area are set up.
 *
 * There are no RAM mirrors: the console has none in virtual address space.
 */

#ifndef XBOX_MEMORY_LAYOUT_H
#define XBOX_MEMORY_LAYOUT_H

#include "platform/xbox_winnt.h"
#include <stdint.h>
#include "guest_phys.h"              /* memory model 2, the only one */

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 * Xbox memory map constants
 * ================================================================ */

/* Base address of all XBE files in Xbox memory */
#define XBOX_BASE_ADDRESS       0x00010000

/* Start of mapped region - includes low memory (KPCR at 0x0) because
 * game code reads from addresses like 0x20 and 0x28 (Xbox kernel structures). */
#define XBOX_MAP_START          0x00000000

/* Xbox physical memory. 64 MB is the retail default; debug/beta builds ship for
 * 128 MB devkits and allocate accordingly (Halo's cachebeta pre-allocates ~57 MB
 * plus its debug arrays, which only fits on a devkit). Runtime-overridable via
 * xbox_SetTotalRam() before xbox_MemoryLayoutInit(); see g_xbox_total_ram. */
#define XBOX_TOTAL_RAM          (64 * 1024 * 1024)  /* 64 MB (default) */
#define XBOX_DEVKIT_RAM         (128 * 1024 * 1024) /* 128 MB (debug kit) */

/* RAM for this run. Defaults to XBOX_TOTAL_RAM; a title with a devkit build
 * calls xbox_SetTotalRam(XBOX_DEVKIT_RAM) before init. The arena starts
 * here, and the console usage report measures against it. */
extern size_t g_xbox_total_ram;

/* Bounds of the guest's executable sections, derived from the XBE at load.
 *
 * recomp_types.h declares these too, for RECOMP_ICALL_IS_CODE. They are
 * repeated here so hand-written host code -- a fault handler wanting to tell a
 * guest return address on the stack from ordinary data, say -- can use them
 * without including the generated-code header, which redefines `eax` and
 * friends as macros.
 */
/* Full extent of the loaded XBE image -- every section, not just the
 * executable ones. Anything writing guest memory on the title's behalf must
 * stay out of this range. */
extern uint32_t g_xbox_image_lo;
extern uint32_t g_xbox_image_hi;

extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;
void xbox_SetTotalRam(size_t bytes);

/* NOTE: Section addresses (.text, .rdata, .data, etc.) are NOT hardcoded.
 * They are parsed from the XBE header at runtime in xbox_MemoryLayoutInit().
 * This allows the toolkit to work with ANY Xbox game without modification. */

/* ================================================================
 * Memory initialization
 * ================================================================ */

/**
 * Initialize the Xbox memory layout.
 *
 * Maps RAM, the arena above it and the device windows, and copies the
 * XBE sections to their expected addresses:
 * - .rdata: copied from XBE, read-only
 * - .data: initialized portion copied from XBE, BSS zeroed
 *
 * Note: .text is NOT mapped here - the recompiled code is native
 * Windows code and doesn't need to be at the original address.
 * The data sections DO need to be at their original addresses
 * because the recompiled code references globals by absolute address.
 *
 * @param xbe_data  Pointer to the loaded XBE file contents.
 * @param xbe_size  Size of the XBE file.
 * @return TRUE on success, FALSE on failure.
 */
BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);

/**
 * Release the reserved Xbox memory layout.
 */
/* A word of the NV2A register file (offset from the register base); NULL until
 * the aperture is mapped. */
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);
/* Software-method traps (Windows only): the pushbuffer
 * executor latches a NO_OPERATION with a value into PGRAPH's trap registers
 * and raises the graphics interrupt, as the GPU does, and the title's own
 * handler runs it. Raise returns 0 where traps could not be armed; then
 * nothing was latched. Else it has closed PGRAPH_FIFO, as the GPU does, and TrapWait
 * blocks until the title writes 1 there, however long that takes. */
int xbox_Nv2aPgraphTrapOn(void);
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data);
void xbox_Nv2aPgraphTrapWait(void);
/* The flip indices live in PGRAPH_SURFACE
 * (nv2a_flip_counters.h). FlipMethod: SET_FLIP_READ, _WRITE, _MODULO or
 * FLIP_INCREMENT_WRITE from the pushbuffer. FlipStall: FLIP_STALL, which
 * waits while the indices are equal; 0 passed at once (or they are not
 * kept), 1 waited. */
void xbox_Nv2aFlipMethod(uint32_t method, uint32_t param);
int xbox_Nv2aFlipStall(void);
/* Tell the runtime where the display framebuffer is (from AvSetDisplayMode). */
void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch);
/* Read it back: 0 until the title sets a mode. Pitch is optional. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch);

/* Allocate from the contiguous window. Returns a guest VA from
 * XBOX_CONTIG_BASE, or 0 when the window is exhausted. */
uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment);
/* The same, constrained to physical addresses [phys_lo, phys_hi] (inclusive),
 * as MmAllocateContiguousMemoryEx asks. Alignment is rounded up to a page and
 * to a power of two. */
uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi);
/* Record a block the caller placed itself, so it is not handed out again. */
void xbox_ContiguousClaim(uint32_t va, uint32_t size);
/* Release a block; 0 if va is not in the window. */
int xbox_ContiguousFree(uint32_t va);
/* Bytes from va to the end of its block, 0 if va is not allocated. */
uint32_t xbox_ContiguousBlockSize(uint32_t va);

/* The contiguous window's views: at 0x80000000, the tiled aperture's (or NULL,
 * and its size) and one at no guest address, made here. For guest_guard.c. 0:
 * the window is not memory that can be seen twice. */
int xbox_ContiguousViews(void **window, void **tiled, size_t *tiled_bytes,
                         void **spare, size_t *bytes);
/* Contiguous bytes in use right now. */
uint32_t xbox_ContiguousInUseBytes(void);
/* RAM the console would be using now: image, committed heap, contiguous
 * pages. */
uint32_t xbox_ConsoleRamUsedBytes(void);

void xbox_MemoryLayoutShutdown(void);

/**
 * Check if an address falls within the Xbox memory map.
 */
/* 1 when [va, va + bytes) is in RAM, the arena or the contiguous window. By
 * address alone: tests that map guest memory themselves, without the layout,
 * get RAM and the window. The one bound check for a guest pointer that came
 * out of guest memory; callers add their own floor (page zero, the low
 * 64 KB) where they need one. */
int xbox_GuestMapped(uint32_t va, uint32_t bytes);

/**
 * Get the base pointer for direct memory access.
 * Returns NULL if memory layout is not initialized.
 */
void *xbox_GetMemoryBase(void);

/**
 * Get the offset from Xbox VA to actual mapped address.
 * actual_address = xbox_va + offset
 * Returns 0 if memory is mapped at original Xbox addresses (ideal case).
 */
ptrdiff_t xbox_GetMemoryOffset(void);

/* Trapped hardware registers (APU, AC'97 bus master, USB OHCI). A title's
 * fault handler calls one of these first and resumes the thread when it
 * returns 1; only 0 is a crash. void * keeps windows.h and ucontext.h out of
 * here.
 *   xbox_VehMmioFault   Win32 VEH: the PEXCEPTION_POINTERS.
 *   xbox_PosixMmioFault POSIX SIGBUS/SIGSEGV handler: its ucontext_t * and
 *                       si_addr. Always 0 on a host with no decoder. */
/* A constant-address mov into the trapped APU window, from generated code
 * (XBOX_MMIO_R and _W): the APU model when the access would fault and be
 * serviced, else the plain guest access at that width. size is 1, 2 or 4. */
uint32_t xbox_MmioRead(uint32_t va, int size);
void xbox_MmioWrite(uint32_t va, uint32_t value, int size);

#if defined(_WIN32)
int xbox_VehMmioFault(void *exception_pointers);
#else
int xbox_PosixMmioFault(void *ucv, uintptr_t fault);
#endif

/* Dump the guest call stack and abort if the title has not exited within
 * RECOMP_WATCHDOG_SECS seconds. Call from the thread that runs guest code;
 * does nothing unless that variable is set. */
void xbox_WatchdogStart(void);

/* Print the globals named by RECOMP_PEEK, tagged with `label`. No-op when
 * RECOMP_PEEK is unset. Called at a hang and at an early exit. */
void xbox_PeekSample(const char *label);
void xbox_WatchInit(void);

/* ================================================================
 * Xbox stack for recompiled code
 * ================================================================ */

/* ================================================================
 * Kernel data export area
 * ================================================================ */

/** Base VA for kernel data exports (XboxHardwareInfo, XboxKrnlVersion, etc.)
 *  These are kernel exports that are DATA, not functions. The game reads
 *  their thunk entries and dereferences them to access the data. */
/* Runtime, not a constant: the toolkit's own guest-side structures (this one,
 * the fake TIB/TLS data and the main stack) live in the toolkit region at the
 * foot of the arena -- see g_xbox_region_base below. */
#define XBOX_KERNEL_DATA_BASE   (g_xbox_region_base + XBOX_REGION_KDATA_OFF)
#define XBOX_KERNEL_DATA_SIZE   4096   /* 4 KB - plenty for all data exports */

/* Offsets within the kernel data area */
#define KDATA_HARDWARE_INFO     0x000  /* XBOX_HARDWARE_INFO (8 bytes) */
#define KDATA_KRNL_VERSION      0x010  /* XBOX_KRNL_VERSION (8 bytes) */
#define KDATA_TICK_COUNT        0x020  /* KeTickCount (4 bytes) */
#define KDATA_LAUNCH_DATA_PAGE  0x030  /* LaunchDataPage (4 bytes, pointer) */
#define KDATA_THREAD_OBJ_TYPE   0x040  /* PsThreadObjectType (4 bytes) */
#define KDATA_EVENT_OBJ_TYPE    0x050  /* ExEventObjectType (4 bytes) */
#define KDATA_XE_IMAGE_FILENAME 0x060  /* XeImageFileName (ANSI_STRING) */
#define KDATA_IO_COMPLETION_TYPE 0x070 /* IoCompletionObjectType (4 bytes) */
#define KDATA_IO_DEVICE_TYPE    0x080  /* IoDeviceObjectType (4 bytes) */
/* Object-type exports a title may compare against each other, so each needs a
 * distinct non-zero value rather than a shared placeholder. */
#define KDATA_MUTANT_OBJ_TYPE   0x090  /* ExMutantObjectType (4 bytes) */
#define KDATA_SEMAPHORE_OBJ_TYPE 0x0A0 /* ExSemaphoreObjectType (4 bytes) */
#define KDATA_TIMER_OBJ_TYPE    0x0B0  /* ExTimerObjectType (4 bytes) */
#define KDATA_FILE_OBJ_TYPE     0x0C0  /* IoFileObjectType (4 bytes) */
#define KDATA_TIME_INCREMENT    0x0D0  /* KeTimeIncrement (4 bytes) */
#define KDATA_BOOT_SMC_VIDEO    0x0E0  /* HalBootSMCVideoMode (4 bytes) */
#define KDATA_IDEX_CHANNEL      0x500  /* IDE_CHANNEL_OBJECT (512-byte reserved region) */
#define KDATA_HD_KEY            0x100  /* XboxHDKey (16 bytes) */
#define KDATA_SIGNATURE_KEY     0x110  /* XboxSignatureKey (16 bytes) */
#define KDATA_LAN_KEY           0x120  /* XboxLANKey (16 bytes) */
#define KDATA_ALT_SIGNATURE_KEYS 0x130 /* XboxAlternateSignatureKeys (256 bytes) */
#define KDATA_INTERRUPT_TIME    0x230  /* KeInterruptTime (KSYSTEM_TIME, 12 bytes) */
#define KDATA_SYSTEM_TIME       0x240  /* KeSystemTime (KSYSTEM_TIME, 12 bytes) */
#define KDATA_XE_PUBLIC_KEY     0x300  /* XePublicKeyData (284 bytes) */
/* HAL disk identity strings (ordinals 41/42). Each is an XBOX_ANSI_STRING
 * (Length, MaximumLength, Buffer VA) followed by the string bytes it points to,
 * because HalRandGather dereferences Buffer to read the text as entropy. */
#define KDATA_DISK_MODEL_STR    0x420  /* XBOX_ANSI_STRING (8 bytes) */
#define KDATA_DISK_MODEL_BUF    0x430  /* model text (up to 48 bytes) */
#define KDATA_DISK_SERIAL_STR   0x460  /* XBOX_ANSI_STRING (8 bytes) */
#define KDATA_DISK_SERIAL_BUF   0x470  /* serial text (up to 32 bytes) */
#define KDATA_DISK_CACHE_PARTS  0x4A0  /* HalDiskCachePartitionCount (4 bytes) */
/* XeImageFileName's text. The exported symbol at KDATA_XE_IMAGE_FILENAME is
 * an XBOX_ANSI_STRING, and a title dereferences its Buffer -- the CRT reads
 * it to work out the running image's path. The struct was declared without
 * anything to point at, so Buffer held whatever was in that page. */
#define KDATA_XE_IMAGE_BUF      0x4B0  /* image path text (up to 64 bytes) */

/** Size of the simulated Xbox stack (8 MB).
 *  Increased from 1 MB because failed RECOMP_ICALL indirect calls
 *  can leak stdcall args onto the stack each frame. An 8 MB stack
 *  provides enough headroom for extended gameplay sessions. */

/* Thread-local storage class for the recompiled register set. Must match
 * templates/runtime/recomp_types.h -- a mismatch is a link-time surprise. */
#if defined(_MSC_VER)
#  define RECOMP_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_TLS __thread
#else
#  define RECOMP_TLS _Thread_local
#endif

/* SSE register storage, shared with the generated code. Defined in both this
 * header and templates/runtime/recomp_types.h -- a translation unit can end up
 * including both, so the guard keeps that from being a redefinition. Keep the
 * two identical: the generated code and the runtime have to agree on the
 * layout, and nothing else checks. */
#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif

/* Android: every thread-local variable a function touches costs a call to find
 * it, so the registers are one variable there. The same in recomp_types.h. */
#if defined(__ANDROID__) && !defined(RECOMP_REGS_IN_ONE)
#define RECOMP_REGS_IN_ONE
typedef struct RecompRegs {
    uint32_t r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;
    uint32_t r_seh_ebp, r_fs_base, r_eflags, r_mxcsr;
    int      r_df, r_fp_top, r_fp_cmp;
    uint16_t r_fp_control_word, r_fp_cc;
    double   r_fp_stack[8];
    RecompXmm r_xmm0, r_xmm1, r_xmm2, r_xmm3, r_xmm4, r_xmm5, r_xmm6, r_xmm7;
    RecompMmx r_mm0, r_mm1, r_mm2, r_mm3, r_mm4, r_mm5, r_mm6, r_mm7;
} RecompRegs;
extern RECOMP_TLS RecompRegs g_recomp_regs;
#define g_eax             g_recomp_regs.r_eax
#define g_ecx             g_recomp_regs.r_ecx
#define g_edx             g_recomp_regs.r_edx
#define g_esp             g_recomp_regs.r_esp
#define g_ebx             g_recomp_regs.r_ebx
#define g_esi             g_recomp_regs.r_esi
#define g_edi             g_recomp_regs.r_edi
#define g_ebp             g_recomp_regs.r_ebp
#define g_seh_ebp         g_recomp_regs.r_seh_ebp
#define g_fs_base         g_recomp_regs.r_fs_base
#define g_eflags          g_recomp_regs.r_eflags
#define g_mxcsr           g_recomp_regs.r_mxcsr
#define g_df              g_recomp_regs.r_df
#define g_fp_top          g_recomp_regs.r_fp_top
#define g_fp_cmp          g_recomp_regs.r_fp_cmp
#define g_fp_control_word g_recomp_regs.r_fp_control_word
#define g_fp_cc           g_recomp_regs.r_fp_cc
#define g_fp_stack        g_recomp_regs.r_fp_stack
#define g_xmm0            g_recomp_regs.r_xmm0
#define g_xmm1            g_recomp_regs.r_xmm1
#define g_xmm2            g_recomp_regs.r_xmm2
#define g_xmm3            g_recomp_regs.r_xmm3
#define g_xmm4            g_recomp_regs.r_xmm4
#define g_xmm5            g_recomp_regs.r_xmm5
#define g_xmm6            g_recomp_regs.r_xmm6
#define g_xmm7            g_recomp_regs.r_xmm7
#define g_mm0             g_recomp_regs.r_mm0
#define g_mm1             g_recomp_regs.r_mm1
#define g_mm2             g_recomp_regs.r_mm2
#define g_mm3             g_recomp_regs.r_mm3
#define g_mm4             g_recomp_regs.r_mm4
#define g_mm5             g_recomp_regs.r_mm5
#define g_mm6             g_recomp_regs.r_mm6
#define g_mm7             g_recomp_regs.r_mm7
#endif

/* The toolkit region: scratch structures, then the main stack, then the heap.
 *
 * xbox_mem2_place puts it at the foot of the arena, above RAM, so it never
 * shares pages with the title's image whatever the image's size. Valid once
 * xbox_MemoryLayoutInit has placed the arena; XBOX_REGION_MIN is only the
 * value before that. */
#define XBOX_REGION_MIN         0x00700000u
#define XBOX_REGION_KDATA_OFF   0x00040000u  /* kernel data exports */
#define XBOX_REGION_TLS_OFF     0x00060000u  /* fake TLS structure (fs:[0x28]) */
#define XBOX_REGION_PRCB_OFF    0x00061000u  /* zeroed KPCR Prcb stand-in */
#define XBOX_REGION_TLSBLK_OFF  0x00070000u  /* image TLS block */
#define XBOX_REGION_STACK_OFF   0x00080000u  /* main stack */
extern uint32_t g_xbox_region_base;
extern uint32_t g_xbox_stack_base;
extern uint32_t g_xbox_stack_size;

/* 8 MB, in the arena (hardware gives the main thread the XBE's stack
 * commit, typically 64 KB). */
#define XBOX_STACK_SIZE     g_xbox_stack_size

/** Base VA of the main stack, in the toolkit region. */
/* Where the fake TIB lives -- the linear address fs: is based at.
 *
 * Deliberately not 0. The TIB used to sit on page zero, because the lifter
 * dropped the fs prefix and fs:[N] became linear [N]. That made a null
 * dereference read or write the TIB instead of faulting: a null check of the
 * form `cmp byte [ecx], 0` saw the exception-chain head's 0xFF and passed, and
 * a store through a null pointer quietly overwrote that head. Both then
 * surfaced somewhere else entirely. With the TIB up here, page zero is left
 * unmapped and either mistake faults where it happens.
 *
 * Sits below every XBE's image base (0x00010000), so it displaces nothing.
 *
 * 0x4000 rather than 0x1000 because protection is applied at *host* page
 * granularity. Apple Silicon pages are 16 KB, so RECOMP_TRAP_NULL asking to
 * protect guest page zero actually covers guest 0..0x3FFF -- which reached a
 * TIB at 0x1000 and killed the run, so the guard disabled itself on every
 * such host and the diagnostic quietly did nothing. At 0x4000 the largest
 * page any supported host uses fits below the TIB and the guard installs.
 * Nothing else lives in the low 64 KB, and no guest code names the address:
 * fs: resolves through g_fs_base.
 *
 * Per-thread, because a TIB is. It used to be one constant address for the
 * whole process, which meant every guest thread shared one SEH chain head
 * and -- through fs:[4] -- one CRT per-thread data block. Half-Life 2
 * deadlocked on that: two threads in _lock() each holding the CRT lock the
 * other wanted, because the bookkeeping that decides who owns what was
 * shared between them.
 *
 * XBOX_TIB_MAIN is where the first thread's TIB is built; every spawned
 * thread gets its own from xbox_AllocThreadTib() and points g_fs_base at
 * it. */
#define XBOX_TIB_MAIN       0x00004000
#ifndef RECOMP_REGS_IN_ONE
extern RECOMP_TLS uint32_t g_fs_base;
#endif
#define XBOX_FS_BASE        g_fs_base

#define XBOX_STACK_BASE     g_xbox_stack_base

/** Initial ESP value (top of stack, 16-byte aligned). */
#define XBOX_STACK_TOP      (XBOX_STACK_BASE + XBOX_STACK_SIZE - 16)

/* ================================================================
 * Worker stack slices (host-tick-driven titles)
 * ================================================================
 *
 * A second way to drive a recompiled title, ported from the Burnout 3 fork as
 * the runtimes reunite (see docs/technical/burnout3-reunification.md).
 *
 * The default model (Halo, Crimson Skies) runs the game's entry routine inline
 * and it drives its own main loop. Some titles instead return from their entry
 * after spawning an init thread, and expect the *host* to drive the per-frame
 * tick -- Burnout 3 is tick-driven, not main-loop-driven. To call recompiled
 * code from the host's own message-loop thread, that thread needs a guest stack
 * (its g_esp starts at 0), which is what a worker slice provides.
 *
 * These slices carve the low end of the same 8 MB stack region xbox_AllocThreadStack
 * uses, and a title uses one model or the other -- never both -- so they do not
 * coexist at runtime. For a title that never calls xbox_worker_stack_alloc
 * (every default-model title), this is unused address space and dead code, so
 * adding it changes nothing for them.
 */
#define XBOX_WORKER_STACK_SIZE   (256 * 1024)
#define XBOX_WORKER_STACK_BASE   XBOX_STACK_BASE
#define XBOX_WORKER_STACK_COUNT  16                          /* 4 MB total */
#define XBOX_WORKER_STACK_END    (XBOX_WORKER_STACK_BASE + \
                                  XBOX_WORKER_STACK_SIZE * XBOX_WORKER_STACK_COUNT)

/** Top (initial esp) of worker stack slice n, 16-byte aligned, growing down. */
#define XBOX_WORKER_STACK_TOP(n) (XBOX_WORKER_STACK_BASE + \
                                  XBOX_WORKER_STACK_SIZE * ((n) + 1) - 16)

/* ================================================================
 * Xbox dynamic heap (for MmAllocateContiguousMemory, etc.)
 * ================================================================ */

/** Base VA of the dynamic heap area (above stack). */
#define XBOX_HEAP_BASE      (XBOX_STACK_BASE + XBOX_STACK_SIZE)

/** Exclusive top of the dynamic heap: the arena's, below the image's physical
 *  numbers. The RAM size until the arena is placed (tests without a layout).
 *  A large MEM_RESERVE comes from this heap too: the guest CRT's realloc only
 *  finds blocks of the one allocator it knows. */
#define XBOX_HEAP_TOP       (g_xbox_heap_top ? g_xbox_heap_top \
                                             : (uint32_t)g_xbox_total_ram)

/** The layout holds the guest range from the arena's top to here as
 *  no-access address space, never mapped: there are no RAM mirrors (the
 *  console has none, kernel lab v8). */
#define XBOX_HELD_TOP       XBOX_CONTIG_BASE

/* Tiled / write-combined aperture. The NV2A shows physical memory again here,
 * and titles render through it: physical page P is at XBOX_TILED_BASE + P. A
 * view of the contiguous window rather than storage of its own, because a
 * title writes a surface through the tiled address and reads it back through
 * the window. */
#define XBOX_TILED_BASE     0xF0000000u
/* As large as the window it shows: 64 MB, well below the NV2A registers at
 * 0xFD000000. */
#define XBOX_TILED_SIZE     XBOX_CONTIG_SIZE

/**
 * Allocate from the Xbox heap. Returns an Xbox VA, or 0 on failure.
 * Alignment must be a power of 2 (minimum 4).
 * Thread-safe: yes; a lock guards the block table.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

/**
 * Free a block from the Xbox heap. Currently a no-op (bump allocator).
 */
void xbox_HeapFree(uint32_t xbox_va);

/**
 * Bookkeeping for the console's RAM usage only; neither changes what the heap does.
 * NoteReserve: [va, va + size) of a heap block is address space the title
 * reserved without committing. NoteCommit: the title committed (1) or
 * decommitted (0) pages of such a reservation. Freeing the block clears both.
 */
void xbox_HeapNoteReserve(uint32_t va, uint32_t size);
void xbox_HeapNoteCommit(uint32_t va, uint32_t size, int commit);

/**
 * Bytes remaining in the heap block containing this guest address, or 0 if the
 * heap never handed it out. Backs MmQueryAllocationSize and
 * ExQueryPoolBlockSize -- the host cannot answer either, since VirtualQuery on
 * the translated address describes the whole guest mapping.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va);


#ifdef __cplusplus
}
#endif


/* Carve a simulated stack for a spawned thread. Returns the Xbox VA of the
 * stack top, or 0 when the cap is reached or the heap is out. */
uint32_t xbox_AllocThreadStack(void);

/* Stacks in use and the cap, to tell which of the two a 0 above meant. */
void xbox_ThreadStackCounts(int *live, int *cap);

/* A TIB and TLS block for a newly spawned guest thread, copied from the
 * template the loader built. Returns the new TIB's Xbox VA, or 0. */
uint32_t xbox_AllocThreadTib(void);

/**
 * Return a worker's stack when the worker ends. Takes the value
 * xbox_AllocThreadStack returned. Without this the pool counts threads ever
 * created rather than threads alive, and a title that cycles workers exhausts
 * it, and the next worker gets no stack.
 */
void xbox_FreeThreadStack(uint32_t stack_top);

/* Worker stack slices for host-tick-driven titles (see XBOX_WORKER_STACK_* and
 * docs/technical/burnout3-reunification.md). Additive; unused by default-model
 * titles. */
int  xbox_worker_stack_alloc(void);   /* slice index, or -1 if none free */
void xbox_worker_stack_free(int slot);
void   xbox_set_game_thread(void *h);  /* HANDLE, recorded for the host watchdog */
void  *xbox_thread_debug_handle(void); /* the game thread, or NULL under inline model */

/* PsCreateSystemThreadEx behaviour. Default INLINE runs the first call as the
 * game (Halo, Crimson Skies). SPAWN makes every call a real thread so a
 * host-tick-driven title's entry can return and let the host drive -- call
 * xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN) before the game starts. */
#define XBOX_THREAD_MODE_INLINE 0
#define XBOX_THREAD_MODE_SPAWN  1
void xbox_SetThreadMode(int mode);

#endif /* XBOX_MEMORY_LAYOUT_H */
