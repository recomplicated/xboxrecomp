/* Calls to guest code without a function (missing_calls.h). Apart from
 * icall_log.c, so that nv2a-replay has the menu without the kernel. */
#include "missing_calls.h"
#include "platform/host_log.h"

#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#define lock()   AcquireSRWLockExclusive(&s_lock)
#define unlock() ReleaseSRWLockExclusive(&s_lock)
#else
#include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock()   pthread_mutex_lock(&s_lock)
#define unlock() pthread_mutex_unlock(&s_lock)
#endif
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SLOTS 64                        /* addresses kept of each kind */

static struct {
    MissingCall of[SLOTS];
    int n;
} s_calls[2];                           /* 1: to no code; under the lock */

uint64_t xbox_CountCall(uint32_t va, int not_code)
{
    MissingCall *of = s_calls[not_code].of;
    uint64_t calls = 0, n;
    int i, *many = &s_calls[not_code].n;

    lock();
    for (i = 0; i < *many && of[i].va != va; i++)
        ;
    if (i < SLOTS) {
        if (i == *many) {
            of[i].va = va;
            ++*many;
        }
        calls = ++of[i].calls;
    }
    unlock();
    for (n = calls; n && n % 10 == 0; n /= 10)
        ;
    return n == 1 ? calls : 0;
}

int xbox_MissingCalls(MissingCall *out, int most)
{
    int n;

    lock();
    n = s_calls[0].n < most ? s_calls[0].n : most;
    memcpy(out, s_calls[0].of, (size_t)n * sizeof *out);
    unlock();
    return n;
}

const char *xbox_MissingCallsFile(void)
{
    static char path[1024];

    lock();
    if (!path[0]) {
#ifdef _WIN32
        char *end;
        DWORD n = GetModuleFileNameA(NULL, path, 900);

        end = n && n < 900 ? strrchr(path, '\\') : NULL;
        path[end ? end + 1 - path : 0] = 0;
#endif
        strcat(path, "missing-calls.txt");
    }
    unlock();
    return path;
}

void xbox_MissingCall(uint32_t va, const char *how, const char *before)
{
    uint64_t calls = xbox_CountCall(va, 0);
    char when[32];
    time_t now = time(NULL);
    struct tm *t;
    FILE *f;

    if (calls > 1)
        xbox_HostLog("[ICALL] Failed to resolve VA 0x%08X: %llu times\n",
                     (unsigned)va, (unsigned long long)calls);
    if (calls != 1)
        return;
    xbox_HostLog("[ICALL] Failed to resolve VA 0x%08X (%s, skipped)\n"
                 "  Indirect calls before it, latest first:%s\n", (unsigned)va, how, before);
    if ((f = fopen(xbox_MissingCallsFile(), "a")) == NULL)
        return;
    t = localtime(&now);
    if (!t || !strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", t))
        when[0] = 0;
    fprintf(f, "%s  0x%08X  %s, after%s\n", when, (unsigned)va, how, before);
    fclose(f);
}
