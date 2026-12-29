/* Writes to the contiguous window, by page (guest_writes.h). */
#include "guest_writes.h"
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#include "../platform/win32_compat.h"
#endif
#include "kernel.h"             /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "xbox_memory_layout.h"

#define PAGE   4096u
#define PAGES  (XBOX_CONTIG_SIZE / PAGE)
#define OPEN   0x7FFFFFFF       /* writable: later than any mark */
#define HOT    8                /* so many faults, halved every COOL frames, */
#define COOL   64u              /* and the page stays writable */

static uint8_t *s_window, *s_tiled;
static size_t s_tiled_bytes;
static volatile LONG s_on;
static volatile LONG s_lock;            /* held for a few system calls at most, and
                                         * never while a watched page is touched */
static volatile LONG s_since[PAGES];    /* the mark since which it is read-only */
static volatile uint8_t s_heat[PAGES];
static LONG s_clock;

volatile long g_guest_writes_faults;

static void lock(void)
{
    while (InterlockedExchange(&s_lock, 1))
        YieldProcessor();
}
static void unlock(void) { InterlockedExchange(&s_lock, 0); }

static int protect_view(uint8_t *at, size_t bytes, int writable)
{
#if defined(_WIN32)
    DWORD old;
    return VirtualProtect(at, bytes, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(at, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

static int protect(uint32_t page, uint32_t n, int writable)
{
    size_t at = (size_t)page * PAGE, bytes = (size_t)n * PAGE;

    return protect_view(s_window + at, bytes, writable)
        && (!s_tiled || at >= s_tiled_bytes
            || protect_view(s_tiled + at, bytes < s_tiled_bytes - at ? bytes : s_tiled_bytes - at,
                            writable));
}

/* Writable first, then open. With the lock. */
static int open_pages(uint32_t page, uint32_t n)
{
    if (!protect(page, n, 1))
        return 0;
    while (n--)
        s_since[page++] = OPEN;
    return 1;
}

/* The pages of [va, va + bytes), or 0. */
static int pages_of(uint32_t va, uint32_t bytes, uint32_t *first, uint32_t *end)
{
    uint32_t at = va - XBOX_CONTIG_BASE;

    if (!s_on || !bytes || at >= XBOX_CONTIG_SIZE || bytes > XBOX_CONTIG_SIZE - at)
        return 0;
    *first = at / PAGE;
    *end = (at + bytes + PAGE - 1) / PAGE;
    return 1;
}

uint32_t guest_writes_mark(uint32_t va, uint32_t bytes)
{
    uint32_t page, end, from;
    LONG mark;

    if (!pages_of(va, bytes, &page, &end))
        return 0;
    lock();
    mark = s_clock;
    for (; page < end; page = from) {
        for (from = page; from < end && s_since[from] == OPEN && s_heat[from] < HOT; from++)
            s_since[from] = s_clock + 1;
        if (from == page) {
            from++;
            continue;
        }
        mark = s_clock + 1;
        if (!protect(page, from - page, 0))
            open_pages(page, from - page);
    }
    s_clock = mark;
    unlock();
    return (uint32_t)mark;
}

int guest_writes_since(uint32_t va, uint32_t bytes, uint32_t mark)
{
    uint32_t page, end;

    if (!mark || !pages_of(va, bytes, &page, &end))
        return 1;
    for (; page < end; page++)
        if (s_since[page] > (LONG)mark)
            return 1;
    return 0;
}

void guest_writes_frame(void)
{
    static uint32_t frames;
    uint32_t i;

    if (!s_on || ++frames % COOL)
        return;
    for (i = 0; i < PAGES; i++)
        s_heat[i] >>= 1;
}

/* A page that is open already was opened by another thread meanwhile, or is one
 * the title made read-only itself: opened too. */
int guest_writes_fault(uintptr_t at)
{
    uint32_t page;
    int done;

    if (!s_on)
        return 0;
    if (at - (uintptr_t)s_window < XBOX_CONTIG_SIZE)
        page = (uint32_t)((at - (uintptr_t)s_window) / PAGE);
    else if (s_tiled && at - (uintptr_t)s_tiled < s_tiled_bytes)
        page = (uint32_t)((at - (uintptr_t)s_tiled) / PAGE);
    else
        return 0;
    lock();
    if (s_since[page] != OPEN) {
        g_guest_writes_faults++;
        if (s_heat[page] < 255)
            s_heat[page]++;
    }
    done = open_pages(page, 1);
    unlock();
    return done;
}

void guest_writes_access(const void *p, size_t bytes)
{
    uintptr_t at = (uintptr_t)p;
    size_t off, size;

    if (!s_on || !bytes)
        return;
    if (at - (uintptr_t)s_window < XBOX_CONTIG_SIZE) {
        off = at - (uintptr_t)s_window;
        size = XBOX_CONTIG_SIZE;
    } else if (s_tiled && at - (uintptr_t)s_tiled < s_tiled_bytes) {
        off = at - (uintptr_t)s_tiled;
        size = s_tiled_bytes;
    } else {
        return;
    }
    if (bytes > size - off)
        bytes = size - off;
    lock();
    open_pages((uint32_t)(off / PAGE),
               (uint32_t)((off + bytes + PAGE - 1) / PAGE - off / PAGE));
    unlock();
}

#if defined(_WIN32)
static LONG CALLBACK fault(PEXCEPTION_POINTERS e)
{
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    DWORD error = GetLastError();
    int done = r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2
            && r->ExceptionInformation[0] == 1
            && guest_writes_fault((uintptr_t)r->ExceptionInformation[1]);

    SetLastError(error);
    return done ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif

int guest_writes_start(void)
{
    static int found = -1;
    uint32_t i;

    if (found < 0) {
        void *spare = NULL;
        size_t bytes = 0;

#if !defined(_WIN32)
        if (sysconf(_SC_PAGESIZE) != (long)PAGE)
            return found = 0;
#endif
        found = xbox_ContiguousViews((void **)&s_window, (void **)&s_tiled, &s_tiled_bytes,
                                     &spare, &bytes)
             && bytes == XBOX_CONTIG_SIZE;
        if (s_tiled_bytes > XBOX_CONTIG_SIZE)
            s_tiled_bytes = XBOX_CONTIG_SIZE;
#if defined(_WIN32)
        if (found)
            AddVectoredExceptionHandler(1, fault);
#endif
    }
    if (!found || s_on)
        return found;
    for (i = 0; i < PAGES; i++)
        s_since[i] = OPEN;
    InterlockedExchange(&s_on, 1);
    return 1;
}

void guest_writes_stop(void)
{
    if (!s_on)
        return;
    lock();
    open_pages(0, PAGES);
    InterlockedExchange(&s_on, 0);
    unlock();
}
