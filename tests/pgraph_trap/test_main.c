/*
 * Software-method traps.
 *
 * The pushbuffer executor latches a NO_OPERATION carrying a value into
 * PGRAPH's trap registers and raises the graphics interrupt, and the title's
 * own handler acknowledges it by writing PGRAPH_INTR's bits back. The
 * aperture is plain memory, so write-1-to-clear is modelled by a read-only
 * page whose writes single-step. Driven here against the real memory layout
 * on the synthetic XBE from tools/conformance, with a second thread playing
 * the title's handler. No title and no game files.
 *
 * What the console's GPU does (measured):
 *     1. The raise latches the method and value, sets PGRAPH_INTR's error
 *        bit and NSOURCE 2, and closes PGRAPH_FIFO itself.
 *     2. Acknowledging PGRAPH_INTR does not start the GPU: the wait ends
 *        only when 1 is written to PGRAPH_FIFO. A write of 0 to
 *        PGRAPH_INTR clears nothing.
 *     3. With PGRAPH_INTR_EN off the trap still stops the GPU and stays
 *        pending, PMC_INTR_0's PGRAPH bit down; the bit rises when the
 *        enable returns.
 *     4. A trap left unacknowledged with its enable off is not raised
 *        again; the GPU goes on when the FIFO is opened, PGRAPH_INTR as
 *        the handler left it.
 *     5. There is no timeout: 300 ms with the FIFO closed, still waiting.
 *     6. The flip indices in PGRAPH_SURFACE.
 *     7. The PFB flush bit clears while the GPU is stopped at a flip.
 *
 * In 7 the GPU thread sleeps, and the title's own poll of the flush bit is
 * what clears it. That poll is still a loop back edge: a thread above the
 * poller takes the CPU there.
 * Traps need the Windows page handler; elsewhere they stay off.
 */
#include "kernel.h"
#include "nv2a_flip_counters.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define PMC_INTR_0          0x000100u
#define PGRAPH_INTR         0x400100u
#define PGRAPH_NSOURCE      0x400108u
#define PGRAPH_INTR_EN      0x400140u
#define PGRAPH_TRAPPED_ADDR 0x400704u
#define PGRAPH_TRAPPED_DATA 0x400708u
#define PGRAPH_FIFO         0x400720u
#define PGRAPH_STATUS       0x400700u
#define PGRAPH_SURFACE      0x400710u
#define PGRAPH_INCREMENT    0x40071Cu
#define PFB_FLUSH           0x100410u
#define PFB_FLUSH_VA        (0xFD000000u + PFB_FLUSH)
#define FLUSH_BUSY          (1u << 16)
#define INTR_ERROR          (1u << 20)
#define NSOURCE_METHOD      (1u << 1)
#define PMC_PGRAPH          (1u << 12)

/* A NO_OPERATION on subchannel 0 carrying 0x304, as the executor raises it. */
#define TRAP_ADDR           0x00000100u
#define TRAP_DATA           0x00000304u

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static volatile uint32_t *reg(uint32_t off)
{
    return xbox_Nv2aRegPtr(off);
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    rewind(f);
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

#ifdef _WIN32
static long long now_us(void)
{
    LARGE_INTEGER f, c;

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000000 / f.QuadPart;
}

/* The title's handler, on a thread of its own. Each write to the PGRAPH
 * page goes through the page's handler, as a recompiled title's would. What
 * it saw is checked by the caller once the wait is over. */
enum { H_ACK, H_MASKED, H_UNACKED, H_LATE };
static volatile LONG s_kind;
static volatile long long s_fifo_opened_us;
static volatile uint32_t s_seen[6];

static DWORD WINAPI handler_thread(LPVOID unused)
{
    (void)unused;
    Sleep(20);
    switch (s_kind) {
    case H_ACK:
        s_seen[0] = *reg(PGRAPH_FIFO);
        s_seen[1] = *reg(PGRAPH_STATUS);
        *reg(PGRAPH_INTR) = 0;                  /* clears nothing */
        s_seen[2] = *reg(PGRAPH_INTR);
        *reg(PGRAPH_INTR) = INTR_ERROR;         /* acknowledged */
        s_seen[3] = *reg(PGRAPH_INTR);
        s_seen[4] = *reg(PMC_INTR_0) & PMC_PGRAPH;
        Sleep(30);                              /* the FIFO still closed */
        break;
    case H_MASKED:
        s_seen[0] = *reg(PGRAPH_INTR);
        s_seen[1] = *reg(PMC_INTR_0) & PMC_PGRAPH;
        *reg(PGRAPH_INTR_EN) = INTR_ERROR;
        Sleep(10);
        s_seen[2] = *reg(PMC_INTR_0) & PMC_PGRAPH;
        *reg(PGRAPH_INTR) = INTR_ERROR;
        break;
    case H_UNACKED:
        *reg(PGRAPH_INTR_EN) = 0;               /* returns without the ack */
        Sleep(10);
        s_seen[0] = *reg(PMC_INTR_0) & PMC_PGRAPH;
        Sleep(20);
        break;
    case H_LATE:
        Sleep(280);
        *reg(PGRAPH_INTR) = INTR_ERROR;
        break;
    }
    s_fifo_opened_us = now_us();
    *reg(PGRAPH_FIFO) = 1;
    return 0;
}

/* Raise a trap with the FIFO open, let the handler of `kind` answer it, and
 * return how long the GPU waited (microseconds); the wait must not return
 * before the handler opened the FIFO. */
static long long trap(LONG kind, const char *what)
{
    HANDLE h;
    long long t0, t1;

    memset((void *)s_seen, 0xEE, sizeof(s_seen));
    s_kind = kind;
    s_fifo_opened_us = 0;
    *reg(PGRAPH_FIFO) = 1;
    check(xbox_Nv2aPgraphRaise(TRAP_ADDR, TRAP_DATA) == 1, what);
    h = CreateThread(NULL, 0, handler_thread, NULL, 0, NULL);
    t0 = now_us();
    xbox_Nv2aPgraphTrapWait();
    t1 = now_us();
    check(s_fifo_opened_us != 0 && t1 >= s_fifo_opened_us,
          "   the GPU goes on only once 1 is written to PGRAPH_FIFO");
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return t1 - t0;
}

/* The title's vblank routine, late: it completes the flip. */
static DWORD WINAPI increment_later(LPVOID arg)
{
    (void)arg;
    Sleep(30);
    *reg(PGRAPH_INCREMENT) = 2;
    return 0;
}

/* The flip indices in PGRAPH_SURFACE, and FLIP_STALL waiting on them. */
static void run_flip(void)
{
    HANDLE h;
    long long t0, waited;
    int r;

    xbox_Nv2aFlipMethod(0x0128, 3);
    xbox_Nv2aFlipMethod(0x0120, 0);
    xbox_Nv2aFlipMethod(0x0124, 1);
    check(*reg(PGRAPH_SURFACE) == 0x30100000u,
          "6. the flip methods set PGRAPH_SURFACE's indices");
    xbox_Nv2aFlipMethod(0x012C, 0);
    check(*reg(PGRAPH_SURFACE) == 0x30200000u, "   FLIP_INCREMENT_WRITE moves the write index");
    check(xbox_Nv2aFlipStall() == 0, "   indices differ: FLIP_STALL passes");
    *reg(PGRAPH_INCREMENT) = 2;
    check(*reg(PGRAPH_SURFACE) == 0x31200000u,
          "   a write of PGRAPH_INCREMENT moves the read index");
    check(*reg(PGRAPH_INCREMENT) == 0, "   and reads back 0");
    xbox_Nv2aFlipMethod(0x012C, 0);
    xbox_Nv2aFlipMethod(0x012C, 0);
    check(*reg(PGRAPH_SURFACE) == 0x31100000u, "   the write index wraps at the modulo");
    h = CreateThread(NULL, 0, increment_later, NULL, 0, NULL);
    t0 = now_us();
    r = xbox_Nv2aFlipStall();
    waited = now_us() - t0;
    check(r == 1 && waited >= 25000, "   indices equal: FLIP_STALL waits for the increment");
    check(*reg(PGRAPH_SURFACE) == 0x32100000u && *reg(PGRAPH_STATUS) == 0,
          "   and goes on with the read index moved, PGRAPH_STATUS idle");
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
}

/* A guest thread above the one that polls. */
static volatile LONG s_above_ran;
static DWORD WINAPI above_thread(LPVOID id)
{
    xbox_CpuThreadAdopt((int)(intptr_t)id);
    xbox_GuestCpuJoin();
    s_above_ran = 1;
    xbox_GuestCpuPart();
    return 0;
}

static DWORD WINAPI stall_thread(LPVOID unused)
{
    (void)unused;
    return (DWORD)xbox_Nv2aFlipStall();
}

/* 1 once the thread in FLIP_STALL is asleep: only then the poll answers. */
static int wait_asleep(void)
{
    ULONGLONG t0 = GetTickCount64();

    while (!xbox_Nv2aKickoffAsleep(PFB_FLUSH_VA))
        if (GetTickCount64() - t0 > 5000)
            return 0;
    return 1;
}

static void run_flush_poll(void)
{
    HANDLE stall, above;
    DWORD waited = 0;
    int id, prev, i, ran = 0, cleared = 0;

    xbox_GuestCpuJoin();
    while (!nv2a_flip_stalled(*reg(PGRAPH_SURFACE)))
        xbox_Nv2aFlipMethod(0x012C, 0);
    stall = CreateThread(NULL, 0, stall_thread, NULL, 0, NULL);
    check(wait_asleep(), "7. the GPU thread sleeps at the FLIP_STALL");

    *reg(PFB_FLUSH) |= FLUSH_BUSY;
    for (i = 0; i < 5000 && !cleared; i++) {
        xbox_GuestCpuPoll(0x1000, PFB_FLUSH_VA);
        cleared = !(*reg(PFB_FLUSH) & FLUSH_BUSY);
    }
    check(cleared, "   the title's poll finds the flush bit clear");

    /* Twenty times: a poll that lands between two sleeps takes another way
     * to the same end. */
    for (i = 0; i < 20; i++) {
        s_above_ran = 0;
        id = xbox_CpuThreadCreate(0);
        above = CreateThread(NULL, 0, above_thread, (LPVOID)(intptr_t)id, 0, NULL);
        xbox_CpuThreadBind(id, above);
        xbox_CpuSetPriority(above, 5, &prev);
        wait_asleep();
        xbox_GuestCpuPoll(0x1000, PFB_FLUSH_VA);
        ran += s_above_ran;
        while (!s_above_ran)
            xbox_GuestCpuPreempt(0x1004);
        WaitForSingleObject(above, INFINITE);
        CloseHandle(above);
    }
    printf("  (a thread above ran at %d of 20 polls)\n", ran);
    check(ran == 20, "   a thread above the poller runs at that poll");

    *reg(PGRAPH_INCREMENT) = 2;
    WaitForSingleObject(stall, INFINITE);
    GetExitCodeThread(stall, &waited);
    CloseHandle(stall);
    check(waited == 1, "   the increment ends the stall");
    xbox_GuestCpuPart();
}

static void run_on(void)
{
    long long waited;

    check(xbox_Nv2aPgraphTrapOn() == 1, "traps are on");

    /* 1 */
    *reg(PGRAPH_INTR_EN) = INTR_ERROR;
    *reg(PGRAPH_FIFO) = 1;
    check(xbox_Nv2aPgraphRaise(TRAP_ADDR, TRAP_DATA) == 1, "1. the raise returns 1");
    check(*reg(PGRAPH_TRAPPED_ADDR) == TRAP_ADDR, "   TRAPPED_ADDR holds the method");
    check(*reg(PGRAPH_TRAPPED_DATA) == TRAP_DATA, "   TRAPPED_DATA holds the value");
    check(*reg(PGRAPH_INTR) == INTR_ERROR, "   PGRAPH_INTR is 0x00100000");
    check(*reg(PGRAPH_NSOURCE) == NSOURCE_METHOD, "   NSOURCE is 2");
    check(*reg(PGRAPH_FIFO) == 0, "   the GPU closed PGRAPH_FIFO");
    Sleep(50);  /* several passes of the ack thread */
    check(*reg(PGRAPH_INTR) == INTR_ERROR, "   the ack thread leaves PGRAPH_INTR alone");
    check((*reg(PMC_INTR_0) & PMC_PGRAPH) != 0, "   PMC_INTR_0's PGRAPH bit is set, and stays");
    *reg(PGRAPH_INTR) = INTR_ERROR;
    check(*reg(PGRAPH_INTR) == 0, "   a write of the bit clears it");
    check(!(*reg(PMC_INTR_0) & PMC_PGRAPH), "   and PMC_INTR_0's bit drops");
    *reg(PGRAPH_FIFO) = 1;
    xbox_Nv2aPgraphTrapWait();
    check(1, "   with the FIFO opened the wait returns");

    /* 2 */
    waited = trap(H_ACK, "2. a handler that acknowledges, then opens the FIFO later");
    check(s_seen[0] == 0, "   the handler finds PGRAPH_FIFO closed");
    check(s_seen[1] == 0, "   and PGRAPH_STATUS idle");
    check(s_seen[2] == INTR_ERROR, "   a write of 0 to PGRAPH_INTR clears nothing");
    check(s_seen[3] == 0 && s_seen[4] == 0, "   a write of the bit clears it and PMC_INTR_0's");
    check(waited >= 45000, "   the acknowledgement alone did not start the GPU");

    /* 3 */
    *reg(PGRAPH_INTR_EN) = 0;
    waited = trap(H_MASKED, "3. PGRAPH_INTR_EN off: the raise still returns 1");
    check(s_seen[0] == INTR_ERROR, "   the trap stays pending in PGRAPH_INTR");
    check(s_seen[1] == 0, "   PMC_INTR_0's PGRAPH bit is down while the enable is off");
    check(s_seen[2] != 0, "   and rises when the enable returns");
    check(waited >= 25000, "   the GPU waited meanwhile");

    /* 4 */
    waited = trap(H_UNACKED, "4. a handler that turns the enable off and does not acknowledge");
    check(s_seen[0] == 0, "   PMC_INTR_0's PGRAPH bit is down: not raised again");
    check(*reg(PGRAPH_INTR) == INTR_ERROR, "   PGRAPH_INTR is as the handler left it");
    *reg(PGRAPH_INTR) = INTR_ERROR;
    *reg(PGRAPH_INTR_EN) = INTR_ERROR;

    /* 5 */
    waited = trap(H_LATE, "5. a handler 300 ms late");
    check(waited >= 280000, "   the GPU waited for it: no timeout");
    check(*reg(PGRAPH_INTR) == 0, "   and nothing was cleared for it");

    /* 6 */
    run_flip();

    /* 7 */
    run_flush_poll();
}

#endif

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe;

    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    _putenv("RECOMP_CPU_SETTLE_MS=10000");  /* the order, not the time limit */
    _putenv("RECOMP_GPU_SLEEP=1");
#endif
    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len) || !reg(PGRAPH_INTR)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
#ifdef _WIN32
    run_on();
#else
    /* Traps need the Windows page handler; elsewhere they stay off. */
    check(xbox_Nv2aPgraphTrapOn() == 0, "traps cannot be armed on this host");
    check(xbox_Nv2aPgraphRaise(TRAP_ADDR, TRAP_DATA) == 0, "the raise returns 0");
    xbox_Nv2aPgraphTrapWait();
    check(1, "the wait has nothing to wait for");
#endif

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
