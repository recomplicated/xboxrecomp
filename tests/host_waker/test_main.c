/*
 * A sleep another thread can end (xbox_HostWaker).
 *
 * A wake before the sleep is kept and ends it at once, however many there
 * were, and only that one; a sleep nobody ends runs out and says so; a wake
 * from another thread ends a sleep under way; two wakers do not reach each
 * other; and two threads that wake each other in turn lose no wake. The
 * sleeps that must be ended are 10 s long: a lost wake shows as a sleep
 * that ran out, not as a number of microseconds.
 */
#include "host_time.h"

#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#define MS     1000000ull
#define LONG_S (10000 * MS)
#define ROUNDS 20000

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static XboxHostWaker *s_a, *s_b;

/* Wakes a sleep under way: late enough that it is one, as a rule. */
static void wake_later(void)
{
    xbox_HostSleepNs(20 * MS);
    xbox_HostWakerWake(s_a);
}

static int s_partner_lost;
static void partner(void)
{
    int i;

    for (i = 0; i < ROUNDS && !s_partner_lost; i++) {
        s_partner_lost = !xbox_HostWakerSleepNs(s_b, LONG_S);
        xbox_HostWakerWake(s_a);
    }
}

#ifdef _WIN32
typedef HANDLE Thread;
static DWORD WINAPI entry(LPVOID p) { ((void (*)(void))p)(); return 0; }
static Thread start(void (*f)(void)) { return CreateThread(NULL, 0, entry, (LPVOID)f, 0, NULL); }
static void join(Thread t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#else
typedef pthread_t Thread;
static void *entry(void *p) { ((void (*)(void))p)(); return NULL; }
static Thread start(void (*f)(void)) { pthread_t t; pthread_create(&t, NULL, entry, (void *)f); return t; }
static void join(Thread t) { pthread_join(t, NULL); }
#endif

int main(void)
{
    Thread t;
    int i, lost = 0;

    s_a = xbox_HostWakerNew();
    s_b = xbox_HostWakerNew();
    check(s_a && s_b, "two wakers");
    if (!s_a || !s_b)
        return 1;

    check(!xbox_HostWakerSleepNs(s_a, 1 * MS), "a sleep nobody ends runs out");

    xbox_HostWakerWake(s_a);
    check(xbox_HostWakerSleepNs(s_a, LONG_S), "a wake before the sleep ends it");
    check(!xbox_HostWakerSleepNs(s_a, 1 * MS), "and only that one");

    xbox_HostWakerWake(s_a);
    xbox_HostWakerWake(s_a);
    check(xbox_HostWakerSleepNs(s_a, LONG_S), "two wakes before the sleep end it");
    check(!xbox_HostWakerSleepNs(s_a, 1 * MS), "and count as one");

    xbox_HostWakerWake(s_b);
    check(!xbox_HostWakerSleepNs(s_a, 1 * MS), "a wake of another waker does not end it");
    check(xbox_HostWakerSleepNs(s_b, LONG_S), "and is kept for its own");

    t = start(wake_later);
    check(xbox_HostWakerSleepNs(s_a, LONG_S), "another thread ends a sleep under way");
    join(t);

    t = start(partner);
    for (i = 0; i < ROUNDS && !lost; i++) {
        xbox_HostWakerWake(s_b);
        lost = !xbox_HostWakerSleepNs(s_a, LONG_S);
    }
    join(t);
    check(!lost && !s_partner_lost, "two threads waking each other in turn lose no wake");

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
