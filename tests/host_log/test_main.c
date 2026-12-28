/*
 * Log lines written by a thread of their own (host_log.h).
 *
 * Each thread's lines arrive whole and in its order; a call returns while
 * stderr is blocked; what does not fit is counted; a text too long for a call
 * is cut and still ends its line. The CMake file has the exit and the crash.
 */
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif
#include "host_log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define THREADS 4
#define LINES   5000

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* A line in three calls has only one thread: others would get between. */
static void lines(int who)
{
    int i;

    for (i = 0; i < LINES; i++)
        xbox_HostLog("thread %d line %d end\n", who, i);
}

#ifdef _WIN32
typedef HANDLE Thread;
static DWORD WINAPI entry(LPVOID p) { lines((int)(intptr_t)p); return 0; }
static Thread go(int who) { return CreateThread(NULL, 0, entry, (LPVOID)(intptr_t)who, 0, NULL); }
static void join(Thread t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#define make_pipe(p) _pipe(p, 512, _O_BINARY)
#define dup2 _dup2
#define dup _dup
#define fileno _fileno
#define read(f, b, n) _read(f, b, (unsigned)(n))
#else
typedef pthread_t Thread;
static void *entry(void *p) { lines((int)(intptr_t)p); return NULL; }
static Thread go(int who) { pthread_t t; pthread_create(&t, NULL, entry, (void *)(intptr_t)who); return t; }
static void join(Thread t) { pthread_join(t, NULL); }
#define make_pipe(p) pipe(p)
#endif

static void order(const char *path)
{
    Thread t[THREADS];
    int next[THREADS] = { 0 }, i, who, n, bad = 0, all = 1, joined = 0;
    char line[256];
    FILE *f;

    if (!freopen(path, "w", stderr)) exit(2);
    for (i = 0; i < 100; i++) {
        xbox_HostLog("one ");
        xbox_HostLog("line %d", i);
        xbox_HostLog("\n");
    }
    for (i = 0; i < THREADS; i++)
        t[i] = go(i);
    for (i = 0; i < THREADS; i++)
        join(t[i]);
    xbox_HostLogFlush();
    f = fopen(path, "r");
    if (!f) exit(2);
    while (fgets(line, sizeof line, f)) {
        char end[8];

        if (sscanf(line, "thread %d line %d %7s", &who, &n, end) == 3 && who >= 0
            && who < THREADS && !strcmp(end, "end"))
            bad += n != next[who]++;
        else if (sscanf(line, "one line %d", &n) == 1)
            bad += n != joined++;
        else
            bad++;
    }
    fclose(f);
    for (i = 0; i < THREADS; i++)
        all &= next[i] == LINES;
    check(!bad, "every line whole, each thread's in its order");
    check(all && joined == 100, "none missing after a flush");
}

/* stderr is a full pipe nobody reads: the calls return, and all of it is
 * there once somebody does. Were a call to wait, the test would hang. */
static void blocked(const char *path)
{
    int p[2], i, got = 0, n;
    char b[4096];

    (void)path;
    if (make_pipe(p) != 0 || dup2(p[1], fileno(stderr)) < 0) exit(2);
    for (i = 0; i < 2000; i++)
        xbox_HostLog("0123456789012345678901234567890\n");
    check(1, "2000 lines kept with stderr blocked");
    while (got < 2000 * 32 && (n = (int)read(p[0], b, sizeof b)) > 0)
        for (i = 0; i < n; i++)
            got += b[i] != '\r';
    check(got == 2000 * 32, "and all of them written afterwards");
}

static void full(const char *path)
{
    int p[2], i, n, told = 0;
    size_t k = 0;
    static char b[1 << 20];

    (void)path;
    if (make_pipe(p) != 0 || dup2(p[1], fileno(stderr)) < 0) exit(2);
    for (i = 0; i < 20000; i++)
        xbox_HostLog("0123456789012345678901234567890\n");
    while (!told && k < sizeof b - 1 && (n = (int)read(p[0], b + k, sizeof b - 1 - k)) > 0) {
        k += (size_t)n;
        b[k] = 0;
        told = strstr(b, "messages dropped") != NULL;
    }
    check(told, "what did not fit is counted in the log");
}

static void too_long(const char *path)
{
    static char big[5000], line[8192];
    FILE *f;

    if (!freopen(path, "w", stderr)) exit(2);
    memset(big, 'x', sizeof big - 1);
    xbox_HostLog("%s\n", big);
    xbox_HostLog("next\n");
    xbox_HostLogFlush();
    f = fopen(path, "r");
    if (!f) exit(2);
    check(fgets(line, sizeof line, f) && strlen(line) == 2047, "a long text is cut");
    check(fgets(line, sizeof line, f) && !strcmp(line, "next\n"), "and still ends its line");
    fclose(f);
}

#ifdef _WIN32
/* Set before the log's own, which calls it: the crash ends as a success. */
static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
    (void)e;
    TerminateProcess(GetCurrentProcess(), 0);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

static void late(void) { xbox_HostLog("a line from atexit\n"); }

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "", *path = argc > 2 ? argv[2] : "";

    if (!strcmp(what, "late")) {
        atexit(late);           /* before the log's own, so it runs after it */
        xbox_HostLog("a line\n");
        return 0;
    }
    if (!strcmp(what, "exit") || !strcmp(what, "crash") || !strcmp(what, "abort")) {
#ifdef _WIN32
        SetUnhandledExceptionFilter(crashed);
#endif
        xbox_HostLog("a line\nthe last line, no newline");
        if (what[0] == 'c')
            *(volatile int *)(intptr_t)16 = 1;
        if (what[0] == 'a') {
#ifdef _WIN32
            _set_abort_behavior(0, _CALL_REPORTFAULT);  /* or ctest calls it a crash */
#endif
            abort();
        }
        return 0;
    }
    if (!strcmp(what, "order")) order(path);
    else if (!strcmp(what, "blocked")) blocked(path);
    else if (!strcmp(what, "full")) full(path);
    else if (!strcmp(what, "long")) too_long(path);
    else return 2;
    printf("%s\n", failures ? "FAILED" : "ok");
    fflush(stdout);
    return failures != 0;
}
