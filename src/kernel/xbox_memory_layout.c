/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#include "xbox_memory_layout.h"
#include "platform/host_log.h"
#include "memory_layout_private.h"
#include "kernel.h"
#include "guest_vmem.h"
#include "nv2a_backend.h"
#include "nv2a_capture.h"
#if defined(XBOXRECOMP_NV2A_VK)
#include "nv2a_vk.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>   /* sysconf */
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

void *g_memory_base = NULL;
ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}

/* File mapping handle for the Xbox memory region: a section, so RAM can be
 * mapped a second time (the tiled aperture, the image's views in the
 * arena). */
static HANDLE g_mapping_handle = NULL;

/* POSIX: the whole 4 GB guest window, reserved as one span. RAM, the arena and
 * the device windows are carved out of ground we hold, rather than placed at
 * addresses the loader may already own. */
static void *g_span_base = NULL;
static size_t g_span_size = 0;
/* POSIX without a span: the hold from the arena's top to XBOX_HELD_TOP
 * (xbox_MemoryLayoutInit), in 64 MB pieces. */
#if !defined(_WIN32)
#define HELD_PIECE       (64u * 1024u * 1024u)
#define HELD_PIECES_MAX  32
static void *g_held_above[HELD_PIECES_MAX];
static int g_held_count;
#endif

/* POSIX: is this piece of the guest window ours, in the span? Then the window's
 * own mapping replaces it in one call, and nothing else in the process can land
 * there in between. */
#if !defined(_WIN32)
static int in_span(const void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr, lo = (uintptr_t)g_span_base;

    return g_span_base && a >= lo && a + size <= lo + g_span_size;
}
#endif
void *g_tiled_view = NULL;

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
void *g_contig_memory = NULL;

void *g_mcpx_memory = NULL;

void *g_flash_memory = NULL;
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
HANDLE g_contig_mapping = NULL;

/* Windows: one reservation for the whole guest address space.
 *
 * Every guest window lives at host g_memory_offset + guest VA: RAM at 0, the
 * arena above it, the contiguous window at 0x80000000, the tiled aperture at
 * 0xF0000000, and the NV2A, MCPX and flash apertures near the top. A base
 * chosen because RAM alone fits there leaves the rest to luck. Wine puts each
 * thread's 1 MB kernel stack at the lowest free address from 4 GB up, so with
 * the base at 0x10000000 the tiled aperture always fell on the first one.
 *
 * So the 4 GB are reserved first, as one placeholder
 * (VirtualAlloc2 + MEM_RESERVE_PLACEHOLDER). Each window is then carved out of
 * it: split the placeholder (VirtualFree MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)
 * and replace that piece with a view (MapViewOfFile3) or with private memory
 * (VirtualAlloc2), both with MEM_REPLACE_PLACEHOLDER. Nothing else in the
 * process can be placed inside the window in between. Under RECOMP_EXT_VMA
 * the range above the arena becomes guest_vmem's reservation
 * the same way, with MEM_RESERVE | MEM_REPLACE_PLACEHOLDER.
 *
 * Both functions are resolved at run time from kernelbase.dll: they need
 * Windows 10 1803 or later, and Wine has them too. Without them init fails.
 *
 * POSIX hosts do not use any of this. They keep the span to XBOX_HELD_TOP in
 * xbox_MemoryLayoutInit, which works there because munmap can release part of
 * a mapping. */
#if defined(_WIN32)
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#define WIN_GUEST_WINDOW 0x100000000ULL   /* the guest's 32-bit address space */

/* Our own prototypes, so this does not depend on how a given SDK gates the
 * declarations (_WIN32_WINNT, API families). The extended-parameter argument is
 * always NULL here. */
typedef PVOID (WINAPI *pfn_VirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                          void *, ULONG);
typedef PVOID (WINAPI *pfn_MapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64,
                                           SIZE_T, ULONG, ULONG, void *, ULONG);
static pfn_VirtualAlloc2  s_VirtualAlloc2;
static pfn_MapViewOfFile3 s_MapViewOfFile3;

/* Non-zero while the window is held. */
static uintptr_t g_win_window_base;
static size_t    g_win_window_size;

/* Make [addr, addr + size) a placeholder of its own. This fails when the range
 * already is exactly one placeholder, which is fine. The replace call that
 * follows reports any real problem. */
static void win_split_placeholder(uintptr_t addr, size_t size)
{
    VirtualFree((LPVOID)addr, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

/* Release every region still inside the window: placeholders, and the
 * reservations they were turned into. Views and committed apertures must be
 * released before this is called. */
static void win_release_window(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            VirtualFree((LPVOID)a, 0, MEM_RELEASE);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    g_win_window_base = 0;
    g_win_window_size = 0;
}

/* Turn the placeholders left over after init into ordinary reservations.
 *
 * Unmapped guest ranges still fault, as before. But code that later commits
 * memory at a fixed guest address with plain VirtualAlloc(MEM_COMMIT) works
 * again; the NV2A VRAM fault hook does this. A placeholder accepts only
 * MEM_REPLACE_PLACEHOLDER calls. Best effort: a failure leaves a placeholder,
 * which is still ours and still faults. */
static void win_settle_placeholders(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            s_VirtualAlloc2(GetCurrentProcess(), (PVOID)a, mbi.RegionSize,
                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                            PAGE_NOACCESS, NULL, 0);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
}
#endif /* _WIN32 */

/* RECOMP_EXT_VMA (guest_vmem): the guest range from `lo` (the arena's top)
 * to GUEST_VMEM_TOP, or 0 when the switch is off. Only when this is non-zero
 * does the layout below differ from the stock one. */
static uint64_t ext_vma_span(uint64_t lo)
{
    if (!getenv("RECOMP_EXT_VMA") || lo >= GUEST_VMEM_TOP)
        return 0;
    return GUEST_VMEM_TOP - lo;
}

/* Map a view of `mapping` at a fixed host address inside the guest window. On
 * Windows the view replaces the placeholder there. */
static void *layout_map_view(HANDLE mapping, size_t size, void *addr)
{
#if defined(_WIN32)
    win_split_placeholder((uintptr_t)addr, size);
    return s_MapViewOfFile3(mapping, GetCurrentProcess(), addr, 0, size,
                            MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
#else
    if (in_span(addr, size))
        return w32_map_view_over(mapping, size, addr);
    return MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size, addr);
#endif
}

/* Commit zeroed read-write memory at a fixed host address inside the guest
 * window. On Windows, replace the placeholder with a reservation, then commit
 * it: MEM_COMMIT together with MEM_REPLACE_PLACEHOLDER is not documented to
 * work. */
static void *layout_commit_at(void *addr, size_t size)
{
#if defined(_WIN32)
    win_split_placeholder((uintptr_t)addr, size);
    if (!s_VirtualAlloc2(GetCurrentProcess(), addr, size,
                         MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                         PAGE_NOACCESS, NULL, 0))
        return NULL;
    return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE);
#else
    if (in_span(addr, size))
        return w32_alloc_over(addr, size, PAGE_READWRITE);
    return VirtualAlloc(addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#endif
}

#if defined(_WIN32)
/* Reserve the guest window and map RAM at its base. Returns the RAM view, or
 * NULL after saying why. */
static void *win_reserve_guest_window(HANDLE mapping, size_t ram_size)
{
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    void *base, *ram;

    if (kb) {
        s_VirtualAlloc2 = (pfn_VirtualAlloc2)(void (*)(void))
            GetProcAddress(kb, "VirtualAlloc2");
        s_MapViewOfFile3 = (pfn_MapViewOfFile3)(void (*)(void))
            GetProcAddress(kb, "MapViewOfFile3");
    }
    if (!s_VirtualAlloc2 || !s_MapViewOfFile3) {
        xbox_HostLog("xbox_MemoryLayoutInit: this Windows has no VirtualAlloc2"
                     " and MapViewOfFile3; Windows 10 version 1803 or later is needed\n");
        return NULL;
    }
    base = s_VirtualAlloc2(GetCurrentProcess(), NULL, (SIZE_T)WIN_GUEST_WINDOW,
                           MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                           PAGE_NOACCESS, NULL, 0);
    if (!base) {
        xbox_HostLog("xbox_MemoryLayoutInit: could not reserve the 4 GB guest"
                     " window (error %lu)\n", GetLastError());
        return NULL;
    }
    g_win_window_base = (uintptr_t)base;
    g_win_window_size = (size_t)WIN_GUEST_WINDOW;
    ram = layout_map_view(mapping, ram_size, base);
    if (!ram) {
        xbox_HostLog("xbox_MemoryLayoutInit: could not map RAM at %p"
                     " (error %lu)\n", base, GetLastError());
        win_release_window();
    }
    return ram;
}
#endif /* _WIN32 */

/* A window of the guest address space could not be placed. The title would
 * fault at its first touch of it, somewhere unrelated: end the start here. */
static BOOL layout_failed(const char *what, uint32_t va)
{
    xbox_HostLog("xbox_MemoryLayoutInit: could not place the %s at Xbox VA"
                 " 0x%08X (error %lu)\n", what, va, GetLastError());
    xbox_MemoryLayoutShutdown();
    return FALSE;
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;

/* Bytes of the image in its loaded sections (whole pages), and the part of
 * that in sections flagged preload; the console loads the others only when
 * the title asks (the [MEM] report names it). */
uint32_t g_image_bytes, g_image_preload_bytes;

/* Toolkit region placement (xbox_memory_layout.h). Placeholders until
 * xbox_mem2_place puts the region at the foot of the arena. */
uint32_t g_xbox_region_base = XBOX_REGION_MIN;
uint32_t g_xbox_stack_base  = XBOX_REGION_MIN + XBOX_REGION_STACK_OFF;
uint32_t g_xbox_stack_size  = 8u * 1024 * 1024;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
#ifdef RECOMP_REGS_IN_ONE   /* the values are explained at the variables below */
RECOMP_TLS RecompRegs g_recomp_regs = {
    .r_fs_base = XBOX_TIB_MAIN, .r_eflags = 0x00000202u, .r_mxcsr = 0x1F80u,
    .r_fp_control_word = 0x037Fu, .r_fp_cc = 0x4000 };
#endif
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;
#endif

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;
#endif

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        xbox_HostLog("[ABI] sub_%08X:%s%s%s%s\n"
                     "      ebx %08X->%08X esi %08X->%08X"
                     " edi %08X->%08X esp %08X->%08X\n",
                     va,
                     g_ebx != ebx0 ? " ebx" : "",
                     g_esi != esi0 ? " esi" : "",
                     g_edi != edi0 ? " edi" : "",
                     g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                     ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            xbox_HostLog("      esp delta %+d, recent icall targets:",
                         (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                xbox_HostLog(" %08X",
                             g_icall_trace[(g_icall_trace_idx - t) & 15]);
            xbox_HostLog("\n");
        }
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;
#endif

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;
#endif

/* SSE. 128 bits of architectural state, per-thread like the rest. */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
#endif
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint32_t g_ebp = 0;
#endif

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS int g_df = 0;
#endif
/* EFLAGS: the image pushfd and popfd use (see recomp_types.h). Bit 1 is
 * always set and IF is on, as in any guest thread the kernel schedules. */
#ifndef RECOMP_REGS_IN_ONE
RECOMP_TLS uint32_t g_eflags = 0x00000202u;
#endif

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    g_force_return = getenv("RECOMP_FORCE_RETURN") != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    if (g_memory_base) {
        xbox_HostLog("xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* RAM only: the arena above it is storage of its own (guest_phys.c). */

    /*
     * Create a file mapping backed by the page file, so the same pages can be
     * mapped at more than one address (MapViewOfFileEx): the tiled aperture
     * and the image's views in the arena show RAM again.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_xbox_total_ram, /* low DWORD of size */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        xbox_HostLog("xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                     GetLastError());
        return FALSE;
    }

    /*
     * Map the base view, with the guest window above it reserved.
     */
    {
#if defined(_WIN32)
        g_memory_base = win_reserve_guest_window(g_mapping_handle,
                                                 g_xbox_total_ram);
#else
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0,                      /* sentinel - let OS choose */
        };

        /* Hold the whole 4 GB guest window, as Windows does with its
         * placeholder, and map RAM at its head. Every other window replaces
         * its piece of the span (in_span); guest_vmem's range is handed over
         * just before guest_vmem_init. */
        g_span_size = (size_t)1 << 32;
        g_span_base = VirtualAlloc(NULL, g_span_size, MEM_RESERVE, PAGE_NOACCESS);
        if (g_span_base) {
            g_memory_base = w32_map_view_over(g_mapping_handle,
                                              g_xbox_total_ram, g_span_base);
            if (!g_memory_base) {
                VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
                g_span_base = NULL;
                g_span_size = 0;
            }
        }

        /* No span: the fixed bases, then wherever the OS puts it. Iterate the
         * sentinel too: on arm64 macOS every fixed base sits inside the 4 GB
         * __PAGEZERO segment. */
        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_xbox_total_ram,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
#endif
    }

    if (!g_memory_base) {
        xbox_HostLog("xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                     g_xbox_total_ram / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;
#if defined(_WIN32)
    xbox_HostLog("xbox_MemoryLayoutInit: guest window: %zu MB held at %p\n",
                 g_win_window_size >> 20, g_memory_base);
#endif

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && getenv("RECOMP_TRAP_NULL")) {
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            xbox_HostLog("  RECOMP_TRAP_NULL: not available -- the host page "
                         "is %ld bytes, so trapping guest page zero would also trap "
                         "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                xbox_HostLog("  guest page 0 is PAGE_NOACCESS"
                             " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        xbox_HostLog("xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                     g_xbox_total_ram / 1024, XBOX_MAP_START);
    } else {
        xbox_HostLog("xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                     g_xbox_total_ram / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        xbox_HostLog("  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                     header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
        /* The utility drive's cluster size lives in the init flags; the
         * file layer reports it for the cache partitions. */
        if (xbe_size >= 0x128)
            xbox_file_set_init_flags(*(const DWORD *)(xbe + 0x0124));
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
         * the framebuffer window's title bar. */
        DWORD cert_off = *(const DWORD *)(xbe + 0x118) - base_addr;
        if (cert_off + 0x0C + 80 <= xbe_size) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(
                (const uint16_t *)(xbe + cert_off + 0x0C), 40);
        }
        int sections_short = 0;
        size_t total_bytes = 0;

        xbox_HostLog("  XBE sections: %u (headers at file offset 0x%08X)\n",
                     num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            /* Zero the full virtual size first (handles BSS) */
            memset(XBOX_VA(sec_va), 0, sec_vsize);

            /*
             * Copy initialized data from XBE.
             *
             * A section whose raw data runs past the end of the buffer is a
             * truncated or corrupt image, not a BSS section, and it must not
             * be counted among the sections loaded. Reporting it as loaded is
             * how a 4MB title read through a 1MB buffer produced "Loaded
             * 17/17 sections" with every byte of every section still zero --
             * including the kernel thunk table, which then resolved 0 imports
             * and looked like a title that calls no kernel functions.
             */
            int have_data = (copy_size == 0) ||
                            (sec_raw_off + copy_size <= xbe_size);
            if (copy_size > 0 && have_data) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            } else if (!have_data) {
                xbox_HostLog("  WARNING: section %u (%s) raw data 0x%08X+%u runs past "
                             "the %zu-byte image -- left zeroed\n",
                             si, sec_name, sec_raw_off, copy_size, xbe_size);
                sections_short++;
            }

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;
            {
                uint32_t bytes = ((sec_va + sec_vsize + 0xFFFu) & ~0xFFFu)
                               - (sec_va & ~0xFFFu);
                g_image_bytes += bytes;
                if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000002u)  /* PRELOAD */
                    g_image_preload_bytes += bytes;
            }

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            if (have_data) {
                sections_loaded++;
                total_bytes += copy_size;
            }

            xbox_HostLog("  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                         si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                         (sec_raw_size < sec_vsize) ? " (BSS)" : "");
        }

        xbox_HostLog("  Loaded %d/%u sections (%zu bytes total)\n",
                     sections_loaded, num_sections, total_bytes);
        if (sections_short) {
            xbox_HostLog("  ERROR: %d section(s) had no data in the image -- the XBE "
                         "is truncated or was read short; the title will not run\n",
                         sections_short);
        }
    }

    /*
     * Place the toolkit region, the stack and the heap in the arena above RAM
     * (mem2, guest_phys.c). Has to come after the section loop -- that is what
     * sets g_xbox_image_hi, the end of the image's second view -- and before
     * anything below writes the scratch structures, the stack or the heap.
     */
    if (!xbox_mem2_place(g_memory_base, g_xbox_total_ram, g_mapping_handle,
                         (xbox_mem2_map_fn)layout_map_view, layout_commit_at))
        return FALSE;
    xbox_heap_reset_base();

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            xbox_HostLog("  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                         thunk_count, thunk_va);
        } else {
            xbox_HostLog("  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                         thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    xbox_HostLog("  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
                 XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * We use free space in the BSS area for the fake structures.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        #define FAKE_PRCB_VA (g_xbox_region_base + XBOX_REGION_PRCB_OFF)  /* zeroed KPCR Prcb stand-in */
        memset(XBOX_VA(FAKE_PRCB_VA), 0, 0x400);
        MEM32_INIT(XBOX_FS_BASE + 0x20, FAKE_PRCB_VA);
        #undef FAKE_PRCB_VA

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure at region+0x60000
         * and a data buffer at the region base (0x00760000 / 0x00700000 for
         * small images).
         */
        #define FAKE_TLS_VA     (g_xbox_region_base + XBOX_REGION_TLS_OFF)  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  (g_xbox_region_base)  /* RW engine data area (in BSS) */

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        #define FAKE_TLS_BLOCK_VA  (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF)  /* image TLS data          */
        #define FAKE_TLS_THREAD_VA (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF + 0x200)  /* what slot 0 points at   */
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);

            if (tls_dir_va) {
                const uint32_t *tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                uint32_t data_start = tls[0];
                uint32_t data_end   = tls[1];
                uint32_t zero_fill  = tls[4];
                uint32_t init_size  = (data_end > data_start)
                                    ? data_end - data_start : 0;
                uint32_t total      = ((init_size + zero_fill + 0xF) & ~0xFu) + 4;

                memset(XBOX_VA(FAKE_TLS_BLOCK_VA), 0, total);
                memset(XBOX_VA(FAKE_TLS_THREAD_VA), 0, 64);
                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                xbox_HostLog("  TLS: %u-byte block at 0x%08X,"
                             " fs:[4] = 0x%08X (index will be %d)\n",
                             total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                             -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        xbox_HostLog("  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                     XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly; nothing here depends on the aliasing.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
        g_contig_memory = g_contig_mapping
            ? layout_map_view(g_contig_mapping, XBOX_CONTIG_SIZE,
                              (LPVOID)contig_native)
            : NULL;
        if (!g_contig_memory)
            g_contig_memory = layout_commit_at((LPVOID)contig_native,
                                               XBOX_CONTIG_SIZE);
        if (g_contig_memory) {
            xbox_HostLog("  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                         XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            return layout_failed("contiguous window", XBOX_CONTIG_BASE);
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        /* Software-method traps write the read-only PGRAPH page through a
         * second view of it (pgraph_trap_init): the aperture is a section. */
        if (pgraph_decode_wanted()) {
            g_nv2a_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL,
                                                PAGE_READWRITE, 0, XBOX_NV2A_SIZE, NULL);
            if (g_nv2a_section)
                g_nv2a_memory = layout_map_view(g_nv2a_section, XBOX_NV2A_SIZE,
                                                (LPVOID)nv2a_native);
            if (!g_nv2a_memory && g_nv2a_section) {
                CloseHandle(g_nv2a_section);
                g_nv2a_section = NULL;
            }
        }
        if (!g_nv2a_memory)
        g_nv2a_memory = layout_commit_at((LPVOID)nv2a_native, XBOX_NV2A_SIZE);
        nv2a_capture_init();
        if (g_nv2a_memory) {
            xbox_HostLog("  NV2A register aperture: %u MB at Xbox VA "
                         "0x%08X (zeroed, no register semantics)\n",
                         XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            return layout_failed("NV2A aperture", XBOX_NV2A_BASE);
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = layout_commit_at((LPVOID)mcpx_native, XBOX_MCPX_SIZE);
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (getenv("RECOMP_AC97_READY")) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Registers and the VP only (0x00000-0x2FFFF). The GP and EP
                 * windows above them (0x30000-0x7FFFF) are the DSPs' own
                 * X/Y/P memories, which behave as RAM on hardware and which
                 * the APU model does not implement -- it drops writes there
                 * and reads back 0. Trapping them bought nothing, and cost a
                 * fault on any access the MMIO decoder cannot emulate:
                 * Burnout 3's DirectSound bulk-copies DSP memory with
                 * rep movsd, which the lifter lowers to a host memcpy, and
                 * that faulted at 0xFE830B78 with no way to resume. Plain
                 * memory keeps what the title writes. APU_TRAP_BYTES is
                 * defined in memory_layout_private.h. */
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    xbox_HostLog("  APU: 0x%08X..0x%08X trapped for MMIO"
                                 " (GP/EP DSP memory left as RAM)\n",
                                 XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                xbox_HostLog("  AC97: codec reported ready at 0x%08X"
                             " (DirectSound will initialise)\n",
                             XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            xbox_HostLog("  MCPX device aperture: %u MB at Xbox VA "
                         "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                         XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            return layout_failed("MCPX aperture", XBOX_MCPX_BASE);
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;

        g_flash_memory = layout_commit_at((LPVOID)flash_native,
                                          XBOX_FLASH_SIZE);
        if (g_flash_memory) {
            xbox_HostLog("  Flash ROM aperture: %u MB at Xbox VA "
                         "0x%08X (zeroed, not a real BIOS image)\n",
                         XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            return layout_failed("flash aperture", XBOX_FLASH_BASE);
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        /* Windows reserves at 64 KB granularity, and a placeholder piece is
         * carved at the same granularity, so ask for what the OS gives. */
#if defined(_WIN32)
        #define KERNEL_ALLOC_SIZE 0x10000
#else
        #define KERNEL_ALLOC_SIZE KERNEL_PAGE_SIZE
#endif
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : layout_commit_at((LPVOID)kernel_native, KERNEL_ALLOC_SIZE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            xbox_HostLog("  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                         XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            xbox_HostLog("  WARNING: could not map Xbox kernel VA 0x%08X\n",
                         XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
        #undef KERNEL_ALLOC_SIZE
    }

    /* Initialize the dynamic heap. */
    xbox_HostLog("  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
                 (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
                 XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Hold the guest range from the arena's top to XBOX_HELD_TOP as no-access
     * address space, so nothing else in the process is placed where a
     * title's stray pointer would then find host memory. The console has no
     * RAM mirrors in virtual address space: what lies above its RAM is
     * ordinary virtual memory (kernel lab v8), which the arena models. Not
     * needed when the POSIX span or the RECOMP_EXT_VMA tracker holds it, nor on
     * Windows, which holds the whole window. In pieces, so a host page already
     * in use there costs only its own piece.
     */
#if !defined(_WIN32)
    {
        uint64_t lo = g_xbox_arena_top;

        if (!g_span_base && !getenv("RECOMP_EXT_VMA")) {
            for (; lo + HELD_PIECE <= XBOX_HELD_TOP
                   && g_held_count < HELD_PIECES_MAX; lo += HELD_PIECE) {
                void *r = VirtualAlloc(
                    (LPVOID)((uintptr_t)g_memory_base + (uintptr_t)lo),
                    HELD_PIECE, MEM_RESERVE, PAGE_NOACCESS);
                if (r)
                    g_held_above[g_held_count++] = r;
            }
        }
    }
#endif

    /* Guest address space above the arena, for titles that ask for a specific
     * high address. RECOMP_EXT_VMA; a no-op without it. Straight after the
     * hold above, while a fixed host address is still likely to be free. */
    {
        uint64_t lo = g_xbox_arena_top;
        uint64_t ext = ext_vma_span(lo);
        size_t held = 0;

        /* The range is the title's, as on the console, where nothing else
         * lives in its address space. On Windows the 4 GB placeholder window
         * covers it: that piece becomes the tracker's reservation in one call,
         * never free in between, so nothing else in the process (a GPU driver
         * starting meanwhile) can land there. On POSIX the span above holds
         * it and is released for guest_vmem's own fixed reservation. Nothing
         * happens here with the switch off. */
        if (ext) {
            uintptr_t host = (uintptr_t)(lo + (uint64_t)g_memory_offset);
#if defined(_WIN32)
            win_split_placeholder(host, (size_t)ext);
            if (!s_VirtualAlloc2(GetCurrentProcess(), (PVOID)host, (SIZE_T)ext,
                                 MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                                 PAGE_NOACCESS, NULL, 0))
                return layout_failed("extended VMA range", (uint32_t)lo);
            held = (size_t)ext;
#else
            if (g_span_base && host >= (uintptr_t)g_span_base
                    && host + ext <= (uintptr_t)g_span_base + g_span_size)
                VirtualFree((LPVOID)host, (SIZE_T)ext, MEM_RELEASE);
#endif
        }
        guest_vmem_init(g_memory_offset, lo, held);
    }

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = XBOX_TILED_SIZE;
        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        g_tiled_view = g_contig_mapping
            ? layout_map_view(g_contig_mapping, tiled_size,
                              (LPVOID)tiled_native)
            : NULL;
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. Only when the contiguous window is where it
             * should be: if it fell back or failed, reading it would fault. */
            if (g_contig_memory !=
                    (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset)) {
                xbox_HostLog("  WARNING: tiled aperture alias not checked:"
                             " contiguous window is not mapped\n");
            } else {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_contig =
                    (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                          + g_memory_offset);
                uint32_t saved = *via_contig;

                *via_tiled = 0xA5C30F17u;
                if (*via_contig != 0xA5C30F17u)
                    xbox_HostLog("  WARNING: tiled aperture does NOT alias"
                                 " the contiguous window (wrote A5C30F17, read"
                                 " %08X) -- the GPU will sample empty textures\n",
                                 *via_contig);
                else
                    xbox_HostLog("  Tiled aperture alias verified"
                                 " (tiled 0x%08X == contiguous 0x%08X)\n",
                                 XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                *via_contig = saved;
            }
            xbox_HostLog("  Tiled aperture: %u MB at Xbox VA 0x%08X"
                         " (aliases the contiguous window)\n",
                         (unsigned)(tiled_size / (1024 * 1024)),
                         XBOX_TILED_BASE);
        } else {
            return layout_failed("tiled aperture", XBOX_TILED_BASE);
        }
    }

#if defined(_WIN32)
    win_settle_placeholders();
#endif
    /* The title's drawing is executed and nobody said who draws it. */
    if (getenv("RECOMP_PB_EXEC") && !getenv("RECOMP_NV2A_VK")) {
        xbox_HostLog("[NV2A] RECOMP_PB_EXEC is set and RECOMP_NV2A_VK is not:"
                     " ending. RECOMP_NV2A_VK=1 draws on Vulkan." NV2A_OR_THE_CPU "\n");
        fflush(stdout);
        xbox_HostLogFlush();
        _Exit(1);
    }
    if (getenv("RECOMP_PB_EXEC") && strcmp(getenv("RECOMP_NV2A_VK"), "0") == 0) {
#if defined(XBOXRECOMP_NV2A_SOFT)
        nv2a_backend_register(nv2a_backend_software());
#else
        xbox_HostLog("[NV2A] RECOMP_NV2A_VK=0 asks for the CPU, which this build does"
                     " not draw on (no nv2a_soft.c): ending. RECOMP_NV2A_VK=1 draws on Vulkan.\n");
        fflush(stdout);
        xbox_HostLogFlush();
        _Exit(1);
#endif
    }
#if defined(XBOXRECOMP_NV2A_VK)
    /* Last: the GPU driver allocates host memory as it comes up, and any of
     * it could land on a guest range not yet mapped (Fable's extended VMA at
     * 0x10000000 under memory model 2). */
    nv2a_vk_init_from_env();
#else
    {
        const char *vk = getenv("RECOMP_NV2A_VK");

        if (vk && strcmp(vk, "0") != 0) {
            xbox_HostLog("[NV2A-VK] RECOMP_NV2A_VK asks for Vulkan, which this build"
                         " does not have (XBOXRECOMP_NV2A_VK): ending." NV2A_OR_THE_CPU "\n");
            fflush(stdout);
            xbox_HostLogFlush();
            _Exit(1);
        }
    }
#endif
    xbox_WatchInit();
    xbox_HostLog("xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_memory) {
        if (g_nv2a_section) {
            UnmapViewOfFile(g_nv2a_memory);
            CloseHandle(g_nv2a_section);
            g_nv2a_section = NULL;
        } else {
            VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        }
        g_nv2a_memory = NULL;
    }
    xbox_mem2_shutdown();
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
    }
    /* The apertures. Left mapped, they keep their addresses from a second
     * init. */
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
#if defined(_WIN32)
        /* Usually a view of g_contig_mapping, which VirtualFree cannot
         * release. Committed memory only when that view failed. */
        if (!UnmapViewOfFile(g_contig_memory))
#endif
        VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
#if defined(_WIN32)
    if (g_contig_mapping) {
        CloseHandle(g_contig_mapping);
        g_contig_mapping = NULL;
    }
#endif
    if (g_mcpx_memory) {
        VirtualFree(g_mcpx_memory, 0, MEM_RELEASE);
        g_mcpx_memory = NULL;
    }
    /* xbox_MmioRead/Write route by this; a second init re-arms it. */
    g_apu_mmio_trapped = 0;
    if (g_flash_memory) {
        VirtualFree(g_flash_memory, 0, MEM_RELEASE);
        g_flash_memory = NULL;
    }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    guest_vmem_shutdown();

#if !defined(_WIN32)
    while (g_held_count > 0)
        VirtualFree(g_held_above[--g_held_count], 0, MEM_RELEASE);
#endif
    /* Whatever is left of the span. The views carved out of it are already
     * unmapped above; this releases the range itself. */
    if (g_span_base) {
        VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
        g_span_base = NULL;
        g_span_size = 0;
    }
#if defined(_WIN32)
    /* The rest of the Windows guest window: the leftover placeholders and
     * reservations between the windows released above. */
    if (g_win_window_size)
        win_release_window();
#endif
    xbox_HostLog("xbox_MemoryLayoutShutdown: released\n");
}

int xbox_GuestMapped(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;

    if (end <= g_xbox_total_ram || xbox_mem2_arena_has(va, bytes))
        return 1;
    return va >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}
