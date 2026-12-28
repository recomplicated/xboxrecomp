/*
 * Hands out the guest's memory: the heap, the threads' stacks and TIBs, and
 * the contiguous window.
 */
#include "xbox_memory_layout.h"
#include "platform/bringup.h"
#include "platform/host_log.h"
#include "memory_layout_private.h"
#include "kernel.h"
#include "guest_guard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
/* Not a static initializer: the heap base is only known once the image is
 * loaded (xbox_heap_reset_base, from xbox_MemoryLayoutInit). */
static uint32_t g_heap_next = 0;

void xbox_heap_reset_base(void)
{
    g_heap_next = XBOX_HEAP_BASE;
}

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* Guest threads allocate at once (audio, movie and streaming threads next to
 * the main one), and the table above is shared state. */
static SRWLOCK g_heap_lock = SRWLOCK_INIT;

/* Bytes in live blocks. Changed under g_heap_lock. */
static uint32_t g_heap_live_bytes;

/* Address space a title reserved and has not committed
 * (NtAllocateVirtualMemory with MEM_RESERVE alone). The heap backs it at once,
 * so it is in a live block, but on the console it costs no memory until it is
 * committed, and the console's usage leaves it out. One byte per page: 1 reserved,
 * 2 committed inside a reservation, 0 anything else. Under g_heap_lock. */
#define HEAP_STATE_PAGES (1u << 18)        /* the first 1 GB of guest addresses */
static uint8_t  g_heap_page_state[HEAP_STATE_PAGES];
static uint32_t g_heap_reserved_bytes;     /* reserved and not committed */

/* The whole pages of [va, va + size) are now a reservation. */
void xbox_HeapNoteReserve(uint32_t va, uint32_t size)
{
    uint64_t p = ((uint64_t)va + 0xFFFu) >> 12, end = ((uint64_t)va + size) >> 12;

    AcquireSRWLockExclusive(&g_heap_lock);
    for (; p < end && p < HEAP_STATE_PAGES; p++) {
        if (g_heap_page_state[p] != 1)
            g_heap_reserved_bytes += 4096;
        g_heap_page_state[p] = 1;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
}

/* Pages of a reservation touched by [va, va + size) were committed (1) or
 * decommitted (0). Pages outside a reservation are left alone. */
void xbox_HeapNoteCommit(uint32_t va, uint32_t size, int commit)
{
    uint64_t p = (uint64_t)va >> 12, end = ((uint64_t)va + size + 0xFFFu) >> 12;

    AcquireSRWLockExclusive(&g_heap_lock);
    for (; p < end && p < HEAP_STATE_PAGES; p++) {
        if (commit && g_heap_page_state[p] == 1) {
            g_heap_page_state[p] = 2;
            g_heap_reserved_bytes -= 4096;
        } else if (!commit && g_heap_page_state[p] == 2) {
            g_heap_page_state[p] = 1;
            g_heap_reserved_bytes += 4096;
        }
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
}

/* A block was freed: its whole pages are no longer a reservation. Caller
 * holds g_heap_lock. */
static void heap_forget_reservation(uint32_t va, uint32_t size)
{
    uint64_t p = ((uint64_t)va + 0xFFFu) >> 12, end = ((uint64_t)va + size) >> 12;

    for (; p < end && p < HEAP_STATE_PAGES; p++) {
        if (g_heap_page_state[p] == 1)
            g_heap_reserved_bytes -= 4096;
        g_heap_page_state[p] = 0;
    }
}

/* Insert a free block at index `at`, keeping address order. Reuses an empty
 * slot (size 0, left behind by coalescing) when one is already there. */
static int heap_insert_free(int at, uint32_t addr, uint32_t size)
{
    if (!(at < g_heap_block_count && g_heap_blocks[at].size == 0)) {
        if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS)
            return 0;
        memmove(&g_heap_blocks[at + 1], &g_heap_blocks[at],
                (size_t)(g_heap_block_count - at) * sizeof g_heap_blocks[0]);
        g_heap_block_count++;
    }
    g_heap_blocks[at].addr = addr;
    g_heap_blocks[at].size = size;
    g_heap_blocks[at].free = 1;
    /* The empty slots after a reused one kept addresses from inside the block
     * that was carved, which can be below `addr` now. Index order is address
     * order (the merge in xbox_HeapFree relies on it), so they move up. */
    for (int j = at + 1; j < g_heap_block_count && g_heap_blocks[j].size == 0 &&
                         g_heap_blocks[j].addr < addr; j++)
        g_heap_blocks[j].addr = addr;
    return 1;
}

/* Take exactly `size` bytes, aligned, out of free block `i`; what is left in
 * front of and behind the piece stays free. Returns 0 when the block has no
 * room for them. Caller holds g_heap_lock. */
static uint32_t heap_carve_block(int i, uint32_t size, uint32_t alignment)
{
    uint32_t a, start, end, front, back;
    if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size)
        return 0;
    a = g_heap_blocks[i].addr;
    start = (a + alignment - 1) & ~(alignment - 1);
    end = a + g_heap_blocks[i].size;
    if (start + size > end || start + size < start)
        return 0;   /* not enough room once aligned */
    front = start - a;
    back = end - (start + size);
    if (front && !heap_insert_free(i, a, front))
        return 0;   /* table full: leave this block alone */
    if (front)
        i++;        /* the taken piece moved up one slot */
    g_heap_blocks[i].addr = start;
    g_heap_blocks[i].size = size;
    g_heap_blocks[i].free = 0;
    if (back && !heap_insert_free(i + 1, start + size, back))
        g_heap_blocks[i].size += back;   /* table full: keep it attached */
    g_heap_live_bytes += g_heap_blocks[i].size;
    memset((void *)((uintptr_t)start + g_memory_offset), 0, size);
    return start;
}

/* The same, out of the first free block that has room. */
static uint32_t heap_carve_free(uint32_t size, uint32_t alignment)
{
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t r = heap_carve_block(i, size, alignment);
        if (r)
            return r;
    }
    return 0;
}

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
/* Live workers at once. The console has no such limit, only memory; this one
 * catches runaway thread creation, and a title past it stops with a message
 * (kernel_bridge.c). Eight was too few for an engine with a pool of I/O and
 * streaming workers (ten alive at boot). */
#define XBOX_MAX_THREAD_STACKS  32

static int g_thread_stacks_used = 0;

void xbox_ThreadStackCounts(int *live, int *cap)
{
    *live = g_thread_stacks_used;
    *cap = XBOX_MAX_THREAD_STACKS;
}

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = 0x40;
    uint32_t tib, block, thread_data, total;

    if (!g_tls_total)
        return 0;                    /* image has no TLS; nothing to copy */

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the three that must not be. */
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/
    /* KPCR.Irql is this thread's level, not the main thread's at the copy:
     * it is only rewritten when the level changes, so a thread that never
     * raises kept a raised level and CRT checks at fs:[0x24] bug-checked. */
    *(uint8_t  *)TIB_VA(tib + 0x24) = (uint8_t)xbox_IrqlCurrent();

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(void)
{
    uint32_t base;

    if (g_thread_stacks_used >= XBOX_MAX_THREAD_STACKS) {
        return 0;
    }

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     */
    base = xbox_HeapAlloc(XBOX_THREAD_STACK_SIZE, 4096);
    if (!base)
        return 0;
    g_thread_stacks_used++;

    /* Top of the slice, 16-byte aligned, growing down. */
    return base + XBOX_THREAD_STACK_SIZE - 16;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after XBOX_MAX_THREAD_STACKS files the pool was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (!stack_top)
        return;
    xbox_HeapFree(stack_top + 16 - XBOX_THREAD_STACK_SIZE);
    if (g_thread_stacks_used > 0)
        g_thread_stacks_used--;
}

/* Page allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * A first-fit page allocator: one byte of state per 4 KB page, plus the
 * length of each allocation at its first page. 16,384 pages, so a linear scan
 * is cheap next to the memset every allocation already does. Honours the
 * alignment and the physical [lowest, highest] range of
 * MmAllocateContiguousMemoryEx, which a bump pointer cannot: a request limited
 * to the low 16 MB fails once the pointer has passed it, however much below
 * it is free. XBOX_GPU_INSTANCE_DEFAULT stays carved off the top for the
 * GPU-instance bridge.
 *
 * Freed blocks are reused. Contiguous blocks are every texture and vertex
 * buffer a D3D title creates, and those come and go with the scene; a title
 * that frees and reallocates them as each texture pack loads ran the 64 MB
 * window out when MmFreeContiguousMemory released nothing.
 *
 * Locked: textures are created from loader threads as well as the main one. */
#define CONTIG_PAGE       4096u
#define CONTIG_PAGES      (XBOX_CONTIG_SIZE / CONTIG_PAGE)
#define CONTIG_USABLE     ((XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT) / CONTIG_PAGE)

/* The last megabyte below 16 MB is kept for requests that must sit there.
 *
 * Some buffers have to be below 16 MB because the GPU addresses them with a
 * 24-bit offset. XDK D3D's EndVisibilityTest allocates its report pages with
 * MmAllocateContiguousMemoryEx(0x1000, 0, 0xFFFFFF, ...), the first time each
 * page of 256 tests is used. The window is filled from the top, as the console
 * fills it, so low memory is usually still free then; the reserve is for a
 * window that has filled all the way down. When a title's low 16 MB was full,
 * every report-page call failed, EndVisibilityTest returned E_OUTOFMEMORY and
 * GetVisibilityTestResult read its results through a NULL page. A request
 * whose range ends below 16 MB can use the reserve; any other skips it. */
#define CONTIG_LOW_RESERVE_START ((15u << 20) / CONTIG_PAGE)
#define CONTIG_LOW_RESERVE_END   ((16u << 20) / CONTIG_PAGE)

/* Physical page 0 is never handed out. The real kernel keeps it, and the
 * XDK's USB stack relies on that: XPP carves its host controller structures
 * from a private 0xFE0-byte arena ending at 0x80001000, with no allocation
 * call at all. Handing that page to the
 * title's first MmAllocateContiguousMemory -- XAPI's launch data page --
 * let whichever wrote last win, and the pad enumerated or not depending on
 * timing. Page 0 starts marked CONTIG_RESERVED: no allocation, claim or
 * range request (lowest=0 included) gets it, and the page map still reports
 * it as window memory, which is what a device resolving XPP's physical
 * addresses needs. */
#define CONTIG_RESERVED   2u

static uint8_t  g_contig_used[CONTIG_PAGES] = { CONTIG_RESERVED };
                                               /* 1 = page belongs to a block */
static uint32_t g_contig_len[CONTIG_PAGES];    /* pages, at a block's first page */
static uint32_t g_contig_pages_in_use;
static uint32_t g_contig_first_free = 1;       /* no free page below this */
static uint32_t g_contig_low = XBOX_CONTIG_SIZE; /* the lowest an ordinary
                                                  * request got */
static uint32_t g_contig_allocs, g_contig_frees;
static uint32_t g_contig_peak_pages;
static DWORD    g_contig_t0;
static volatile LONG g_contig_lock;

static void contig_lock(void)
{
    while (InterlockedCompareExchange(&g_contig_lock, 1, 0) != 0)
        SwitchToThread();
}

static void contig_unlock(void)
{
    InterlockedExchange(&g_contig_lock, 0);
}

/* Bytes of RAM the console would be using now: the image's sections, the
 * heap's live blocks less what is only reserved, and the contiguous pages in
 * use. Read without a lock. */
uint32_t xbox_ConsoleRamUsedBytes(void)
{
    uint32_t live = g_heap_live_bytes, reserved = g_heap_reserved_bytes;

    return g_image_bytes + (live > reserved ? live - reserved : 0)
         + g_contig_pages_in_use * CONTIG_PAGE;
}

/* [MEM]: the most the title has held at once, against the console's RAM.
 *
 * What the console would spend pages on: the image's sections, the heap's
 * live blocks less what is only reserved, and the contiguous pages in use.
 * The heap and the window are separate storage here, so the sum can pass
 * what the console has without anything failing; this says whether it did.
 * Left out, and named in the line: reserved address space, and the toolkit's
 * own main stack (far larger than the console's). Spawned threads' stacks
 * are in the heap figure at the toolkit's size.
 *
 * One line each time the peak has grown by another megabyte, so the last one
 * in a log is the record. Called with no lock held; the counters are read as
 * they are. */
static void mem_peak_check(void)
{
    static volatile LONG reported_kb;
    uint32_t live = g_heap_live_bytes, reserved = g_heap_reserved_bytes;
    uint32_t heap_kb = (live > reserved ? live - reserved : 0) / 1024;
    uint32_t contig_kb = g_contig_pages_in_use * (CONTIG_PAGE / 1024);
    uint32_t image_kb = g_image_bytes / 1024;
    LONG total_kb = (LONG)(xbox_ConsoleRamUsedBytes() / 1024);
    LONG seen = reported_kb;

    if (!xbox_BringupMs() || total_kb < seen + 1024
            || InterlockedCompareExchange(&reported_kb, total_kb, seen) != seen)
        return;
    xbox_HostLog("  [MEM] peak %u KB of %u KB RAM: image %u KB (%u KB "
                 "preloaded), heap committed %u KB (%d thread stacks of %u KB in "
                 "it), contiguous %u KB. Not counted: %u KB reserved, the "
                 "toolkit's %u KB main stack. Heap extent %u KB\n",
                 (unsigned)total_kb, (unsigned)(g_xbox_total_ram / 1024), image_kb,
                 g_image_preload_bytes / 1024, heap_kb, g_thread_stacks_used,
                 XBOX_THREAD_STACK_SIZE / 1024, contig_kb, reserved / 1024,
                 (unsigned)(XBOX_STACK_SIZE / 1024),
                 g_heap_next ? (g_heap_next - XBOX_HEAP_BASE) / 1024 : 0);
}

/* Usage over time, at most a line per 2 MB of movement or per 1024 calls --
 * enough to see the arena breathe without a line per texture. Lock held. */
static void contig_report(const char *what, uint32_t va, uint32_t pages)
{
    static uint32_t last_pages, ops;
    uint32_t delta = g_contig_pages_in_use > last_pages
                   ? g_contig_pages_in_use - last_pages
                   : last_pages - g_contig_pages_in_use;

    if (!g_contig_t0)
        g_contig_t0 = GetTickCount();
    if (!xbox_BringupMs() || (++ops > 16 && delta < 512 && (ops & 1023) != 0))
        return;
    last_pages = g_contig_pages_in_use;
    xbox_HostLog("  [CONTIG] t=%.1fs %s 0x%08X %u KB: in use %u KB, "
                 "peak %u KB, %s %u KB (allocs=%u frees=%u)\n",
                 (GetTickCount() - g_contig_t0) / 1000.0, what, va,
                 pages * (CONTIG_PAGE / 1024),
                 g_contig_pages_in_use * (CONTIG_PAGE / 1024),
                 g_contig_peak_pages * (CONTIG_PAGE / 1024),
                 "filled down to", g_contig_low / 1024,
                 g_contig_allocs, g_contig_frees);
}

static void contig_take(uint32_t first, uint32_t n)
{
    memset(&g_contig_used[first], 1, n);
    xbox_mem2_contig_taken(first, n);
    g_contig_len[first] = n;
    g_contig_pages_in_use += n;
    if (g_contig_pages_in_use > g_contig_peak_pages)
        g_contig_peak_pages = g_contig_pages_in_use;
    while (g_contig_first_free < CONTIG_PAGES
           && g_contig_used[g_contig_first_free])
        g_contig_first_free++;
}

uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi)
{
    uint32_t n, align_pages, lo_page, limit, p, q, result = 0;

    if (alignment < CONTIG_PAGE) alignment = CONTIG_PAGE;
    if (alignment & (alignment - 1)) {            /* round up to a power of 2 */
        uint32_t a = CONTIG_PAGE;
        while (a && a < alignment) a <<= 1;
        alignment = a ? a : 0x80000000u;
    }
    if (size == 0) size = 1;
    n = (uint32_t)(((uint64_t)size + CONTIG_PAGE - 1) / CONTIG_PAGE);
    align_pages = alignment / CONTIG_PAGE;

    /* Physical range -> page range. Highest is inclusive. */
    lo_page = (uint32_t)(((uint64_t)phys_lo + CONTIG_PAGE - 1) / CONTIG_PAGE);
    limit = (uint32_t)(((uint64_t)phys_hi + 1) / CONTIG_PAGE);
    if (limit > CONTIG_USABLE) limit = CONTIG_USABLE;

    contig_lock();
    if (lo_page < g_contig_first_free) lo_page = g_contig_first_free;
    /* The highest run that fits, as the console's kernel chooses. Low
     * memory stays free for the requests that must be there and for blocks a
     * title places itself. */
    p = limit >= n ? (limit - n) & ~(align_pages - 1) : 0;
    while (limit >= n && p >= lo_page) {
        uint32_t below = p;        /* the next candidate ends here */

        if (limit > CONTIG_LOW_RESERVE_END && p < CONTIG_LOW_RESERVE_END
                && p + n > CONTIG_LOW_RESERVE_START) {
            below = CONTIG_LOW_RESERVE_START;
        } else {
            for (q = p + n; q > p && !g_contig_used[q - 1]; q--)
                ;
            if (q == p) {
                contig_take(p, n);
                result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
                if (limit > CONTIG_LOW_RESERVE_END
                        && p * CONTIG_PAGE < g_contig_low)
                    g_contig_low = p * CONTIG_PAGE;
                break;
            }
            /* Page q - 1 stopped us: go below the run it is in. */
            for (below = q - 1; below > 0 && g_contig_used[below - 1]; below--)
                ;
        }
        if (below < n)
            break;
        p = (below - n) & ~(align_pages - 1);
    }
    if (result) {
        g_contig_allocs++;
        contig_report("alloc", result, n);
    } else {
        uint32_t best = 0, run = 0;
        for (q = 0; q < CONTIG_USABLE; q++) {
            run = g_contig_used[q] ? 0 : run + 1;
            if (run > best) best = run;
        }
        xbox_HostLog("  [CONTIG] arena exhausted (%u requested, align %u, "
                     "phys 0x%08X..0x%08X; %u of %u KB in use, largest free run "
                     "%u KB)\n", size, alignment, phys_lo, phys_hi,
                     g_contig_pages_in_use * (CONTIG_PAGE / 1024),
                     (unsigned)(CONTIG_USABLE * (CONTIG_PAGE / 1024)),
                     best * (CONTIG_PAGE / 1024));
    }
    contig_unlock();

    /* Freed pages keep any protection the title gave them (MmSetAddressProtect):
     * make them writable before zeroing. Callers then apply what they asked for. */
    if (result) {
        DWORD old;
        VirtualProtect((void *)((uintptr_t)result + g_memory_offset),
                       (size_t)n * CONTIG_PAGE, PAGE_READWRITE, &old);
        memset((void *)((uintptr_t)result + g_memory_offset), 0,
               (size_t)n * CONTIG_PAGE);
        mem_peak_check();
    }
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocEx(size, alignment, 0, 0xFFFFFFFFu);
}

/* A block the caller placed itself (MmAllocateContiguousMemoryEx with a range
 * exactly one allocation wide). Recorded so nothing else is handed the same
 * pages and so the matching free releases them. Pages already in use are
 * left to their owner, since the caller has been given them regardless; each
 * run of pages still free is claimed as its own block, so a partly overlapped
 * placement still keeps the rest from being handed out again. */
void xbox_ContiguousClaim(uint32_t va, uint32_t size)
{
    uint32_t first, n, q, run;

    if (va < XBOX_CONTIG_BASE || size == 0)
        return;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    n = (uint32_t)(((uint64_t)(va & (CONTIG_PAGE - 1)) + size + CONTIG_PAGE - 1)
                   / CONTIG_PAGE);
    if ((uint64_t)first + n > CONTIG_PAGES)
        return;
    contig_lock();
    for (q = first; q < first + n; q += run) {
        if (g_contig_used[q]) { run = 1; continue; }
        for (run = 0; q + run < first + n && !g_contig_used[q + run]; run++)
            ;
        contig_take(q, run);
        g_contig_allocs++;
        contig_report("claim", XBOX_CONTIG_BASE + q * CONTIG_PAGE, run);
    }
    contig_unlock();
    mem_peak_check();
}

/* Release a block. Returns 1 if va is in the window, 0 if this arena never handed it out -- the caller decides whether
 * that is someone else's. */
int xbox_ContiguousFree(uint32_t va)
{
    static int warned;
    uint32_t first, n;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;

    contig_lock();
    n = (va & (CONTIG_PAGE - 1)) ? 0 : g_contig_len[first];
    if (!n) {
        contig_unlock();
        if (warned++ < 8) {
            xbox_HostLog("  [CONTIG] free of 0x%08X: not the start of a "
                         "block, ignored\n", va);
        }
        return 0;
    }
    memset(&g_contig_used[first], 0, n);
    g_contig_len[first] = 0;
    g_contig_pages_in_use -= n;
    if (first < g_contig_first_free)
        g_contig_first_free = first;
    g_contig_frees++;
    contig_report("free", va, n);
    contig_unlock();
    {
        extern void nv2a_pb_exec_memory_freed(uint32_t va, uint32_t bytes);
        nv2a_pb_exec_memory_freed(va, n * CONTIG_PAGE);
    }
    return 1;
}

/* Bytes from va to the end of the block containing it, or 0 if va is not in
 * an allocated block -- the same convention as xbox_HeapBlockSize, and for
 * the same caller, MmQueryAllocationSize. */
uint32_t xbox_ContiguousBlockSize(uint32_t va)
{
    uint32_t page, first, result = 0;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    page = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    contig_lock();
    if (g_contig_used[page] == 1) {             /* not the reserved page 0 */
        first = page;
        while (first > 0 && !g_contig_len[first])
            first--;
        result = XBOX_CONTIG_BASE + (first + g_contig_len[first]) * CONTIG_PAGE
               - va;
    }
    contig_unlock();
    return result;
}

/* The contiguous window's host views, for guest_guard.c: the window, the
 * tiled aperture over it and its size, and a view at no guest address made
 * here. 0 when the window is not a section view at its own address. */
int xbox_ContiguousViews(void **window, void **tiled, size_t *tiled_bytes,
                         void **spare, size_t *bytes)
{
#if defined(_WIN32)
    if (!g_contig_mapping
            || g_contig_memory != (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset))
        return 0;
    *spare = MapViewOfFile(g_contig_mapping, FILE_MAP_ALL_ACCESS, 0, 0, XBOX_CONTIG_SIZE);
    if (!*spare)
        return 0;
    *window = g_contig_memory;
    *tiled = g_tiled_view;
    *tiled_bytes = 0;
    if (g_tiled_view) {
        *tiled_bytes = XBOX_TILED_SIZE;
    }
    *bytes = XBOX_CONTIG_SIZE;
    return 1;
#else
    (void)window; (void)tiled; (void)tiled_bytes; (void)spare; (void)bytes;
    return 0;
#endif
}

/* Bytes in use right now. */
uint32_t xbox_ContiguousInUseBytes(void)
{
    return g_contig_pages_in_use * CONTIG_PAGE;
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment);

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t r;

    AcquireSRWLockExclusive(&g_heap_lock);
    r = heap_alloc_locked(size, alignment);
    ReleaseSRWLockExclusive(&g_heap_lock);
    if (r)
        mem_peak_check();
    return r;
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations, which would otherwise all get the
     * same address. Enforce a minimum of 16 bytes so each allocation gets
     * its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    /* Take only what the request needs: handing a whole freed block to
     * whatever asked next, however small, drained the heap far faster than
     * titles used it. */
    size = (size + 15) & ~15u;
    result = heap_carve_free(size, alignment);
    if (result)
        return result;

    /* Align the next pointer */
    if (!g_heap_next) xbox_heap_reset_base();
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    if (result + size > XBOX_HEAP_TOP) {
        xbox_HostLog("xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                     size, g_heap_next - XBOX_HEAP_BASE,
                     (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    xbox_HostLog("  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                                 hist[j].n, hist[j].size,
                                 (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
            }
        }
        return 0;
    }

    g_heap_next = result + size;
    g_heap_live_bytes += size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (xbox_BringupMs() && (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0)) {
        xbox_HostLog("  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                     g_heap_alloc_count, size, alignment, result, result + size,
                     g_heap_next - XBOX_HEAP_BASE,
                     (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    int i;
    uint32_t r = 0;

    if (!xbox_va)
        return 0;
    AcquireSRWLockShared(&g_heap_lock);
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size) {
            r = g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
            break;
        }
    }
    ReleaseSRWLockShared(&g_heap_lock);
    return r;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    AcquireSRWLockExclusive(&g_heap_lock);
    frees++;
    if (xbox_BringupMs() && frees <= 8) {
        xbox_HostLog("  [HEAP] free #%d va=0x%08X blocks=%d\n",
                     frees, xbox_va, g_heap_block_count);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        g_heap_live_bytes -= g_heap_blocks[i].size;
        heap_forget_reservation(g_heap_blocks[i].addr, g_heap_blocks[i].size);
        if (++matched % 512 == 0 && xbox_BringupMs()) {
            xbox_HostLog("  [HEAP] frees=%d matched=%d blocks=%d\n",
                         frees, matched, g_heap_block_count);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. The neighbour search steps over the empty slots
         * (size 0) earlier merges leave behind; without that, one merge
         * stops every later one dead. An emptied slot keeps its address. */
        {
            int n = i + 1, p = i - 1;
            while (n < g_heap_block_count && g_heap_blocks[n].size == 0) n++;
            while (p >= 0 && g_heap_blocks[p].size == 0) p--;
            if (n < g_heap_block_count && g_heap_blocks[n].free &&
                g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[n].addr) {
                g_heap_blocks[i].size += g_heap_blocks[n].size;
                g_heap_blocks[n].size = 0;
            }
            if (p >= 0 && g_heap_blocks[p].free &&
                g_heap_blocks[p].addr + g_heap_blocks[p].size == g_heap_blocks[i].addr) {
                g_heap_blocks[p].size += g_heap_blocks[i].size;
                g_heap_blocks[i].size = 0;
            }
        }
        ReleaseSRWLockExclusive(&g_heap_lock);
        return;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
}
