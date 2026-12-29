/*
 * Events in the POSIX Win32 shim: a signal releases the threads blocked at
 * that moment, even when the event is reset before any of them has run. A
 * waiter gives no sign that it has blocked, so each check signals again until
 * the waiters are through, with a deadline for the failure.
 */
#include "win32_compat.h"

#include <stdatomic.h>
#include <stdio.h>

static int failures = 0;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static atomic_int through;

static DWORD WINAPI waiter(LPVOID ev)
{
    if (WaitForSingleObject((HANDLE)ev, 5000) == WAIT_OBJECT_0)
        atomic_fetch_add(&through, 1);
    return 0;
}

static void pulse(HANDLE ev)     { PulseEvent(ev); }
static void set_reset(HANDLE ev) { SetEvent(ev); ResetEvent(ev); }

/* Signals until all `n` waiters are through; the most one signal let go. */
static int release(BOOL manual, int n, void (*signal)(HANDLE), int *left_set)
{
    HANDLE ev = CreateEventA(NULL, manual, FALSE, NULL), th[4];
    int i, before, most = 0, tries;

    atomic_store(&through, 0);
    for (i = 0; i < n; i++)
        th[i] = CreateThread(NULL, 0, waiter, ev, 0, NULL);
    for (tries = 0; atomic_load(&through) < n && tries < 400; tries++) {
        before = atomic_load(&through);
        signal(ev);
        Sleep(10);
        if (atomic_load(&through) - before > most)
            most = atomic_load(&through) - before;
    }
    for (i = 0; i < n; i++) {
        WaitForSingleObject(th[i], INFINITE);
        CloseHandle(th[i]);
    }
    *left_set = WaitForSingleObject(ev, 0) == WAIT_OBJECT_0;
    CloseHandle(ev);
    return atomic_load(&through) == n ? most : -1;
}

int main(void)
{
    int set;
    HANDLE ev;

    setvbuf(stdout, NULL, _IONBF, 0);

    check(release(TRUE, 3, pulse, &set) > 0, "PulseEvent releases the waiters, manual reset");
    check(!set, "...and leaves the event reset");
    check(release(FALSE, 3, pulse, &set) == 1, "PulseEvent releases one waiter, auto reset");
    check(!set, "...and leaves the event reset");
    check(release(TRUE, 3, set_reset, &set) > 0, "SetEvent, ResetEvent releases the waiters, manual reset");
    check(!set, "...and leaves the event reset");
    check(release(FALSE, 3, set_reset, &set) == 1, "SetEvent, ResetEvent releases one waiter, auto reset");
    check(!set, "...and leaves the event reset");

    ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    SetEvent(ev);
    check(WaitForSingleObject(ev, 0) == WAIT_OBJECT_0, "a set with no waiter is kept for the next wait");
    check(WaitForSingleObject(ev, 0) == WAIT_TIMEOUT, "...which takes it, auto reset");
    PulseEvent(ev);
    check(WaitForSingleObject(ev, 0) == WAIT_TIMEOUT, "a pulse with no waiter is lost");
    CloseHandle(ev);

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
