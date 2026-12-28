/* Log lines written by a thread of their own (host_log.h). */
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif
#include "host_log.h"

#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define LINE_MOST  2048u
#define FIRST_SIZE (64u << 10)
#ifndef HOST_LOG_MOST                   /* the test's is smaller */
#define HOST_LOG_MOST (64u << 20)
#endif
#define FLUSH_MS   2000

/* s_lock: the text, held for a copy only. s_out: who writes to stderr, so that
 * the text stays in order; always taken first. */
#ifdef _WIN32
static SRWLOCK s_lock = SRWLOCK_INIT, s_out = SRWLOCK_INIT;
static CONDITION_VARIABLE s_more = CONDITION_VARIABLE_INIT;
#define lock(l)     AcquireSRWLockExclusive(l)
#define try_lock(l) TryAcquireSRWLockExclusive(l)
#define unlock(l)   ReleaseSRWLockExclusive(l)
#define wait_more() SleepConditionVariableSRW(&s_more, &s_lock, INFINITE, 0)
#define wake()      WakeConditionVariable(&s_more)
#define nap()       Sleep(1)
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER, s_out = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_more = PTHREAD_COND_INITIALIZER;
#define lock(l)     pthread_mutex_lock(l)
#define try_lock(l) (pthread_mutex_trylock(l) == 0)
#define unlock(l)   pthread_mutex_unlock(l)
#define wait_more() pthread_cond_wait(&s_more, &s_lock)
#define wake()      pthread_cond_signal(&s_more)
#define nap()       nanosleep(&(struct timespec){ 0, 1000000 }, NULL)
#endif

static struct {
    char *text;
    size_t n, size;
    size_t lines;               /* of n, up to the last newline */
    unsigned lost;              /* calls dropped */
    int started;
    int ended;                  /* exit() has begun: the writer may be gone */
} s_log;

/* With s_lock. */
static int keep(const char *text, size_t n)
{
    size_t i;

    if (s_log.n + n > s_log.size) {
        size_t size = s_log.size ? s_log.size : FIRST_SIZE;
        char *more;

        while (size < s_log.n + n)
            size *= 2;
        if (size > HOST_LOG_MOST || (more = realloc(s_log.text, size)) == NULL)
            return 0;
        s_log.text = more;
        s_log.size = size;
    }
    memcpy(s_log.text + s_log.n, text, n);
    for (i = n; i && text[i - 1] != '\n'; i--)
        ;
    if (i)
        s_log.lines = s_log.n + i;
    s_log.n += n;
    return 1;
}

/* With s_out: writes the whole lines there are, or everything. */
static void write_out(int all)
{
    char *text;
    size_t n, tail;
    unsigned lost;

    lock(&s_lock);
    n = all ? s_log.n : s_log.lines;
    text = s_log.text;
    tail = s_log.n - n;
    lost = s_log.lost;
    if (n) {
        s_log.text = NULL;
        s_log.n = s_log.size = s_log.lines = 0;
        if (tail)
            keep(text + n, tail);
    }
    s_log.lost = 0;
    unlock(&s_lock);
    if (n) {
        fwrite(text, 1, n, stderr);
        free(text);
    }
    if (lost)
        fprintf(stderr, "[LOG] %u messages dropped: too many waiting to be written\n", lost);
    if (n || lost)
        fflush(stderr);
}

#ifdef _WIN32
static DWORD WINAPI writer(LPVOID unused)
#else
static void *writer(void *unused)
#endif
{
    (void)unused;
    for (;;) {
        lock(&s_lock);
        while (!s_log.lines && !s_log.lost)
            wait_more();
        unlock(&s_lock);
        lock(&s_out);
        write_out(0);
        unlock(&s_out);
    }
}

#ifdef _WIN32
static LPTOP_LEVEL_EXCEPTION_FILTER s_next_filter;

static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
    xbox_HostLogFlush();
    return s_next_filter ? s_next_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}
#endif

static void at_exit(void)
{
    lock(&s_lock);
    s_log.ended = 1;
    unlock(&s_lock);
    xbox_HostLogFlush();
}

/* Returns, and abort() ends the process. */
static void aborted(int signal_number)
{
    (void)signal_number;
    xbox_HostLogFlush();
}

static int start(void)
{
#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 0, writer, NULL, 0, NULL);

    if (!t)
        return 0;
    CloseHandle(t);
    s_next_filter = SetUnhandledExceptionFilter(crashed);
#else
    pthread_t t;

    if (pthread_create(&t, NULL, writer, NULL) != 0)
        return 0;
    pthread_detach(t);
#endif
    signal(SIGABRT, aborted);
    atexit(at_exit);
    return 1;
}

void xbox_HostLog(const char *format, ...)
{
    char text[LINE_MOST];
    va_list ap;
    int n, first, ready, ended;

    va_start(ap, format);
    n = vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof text) {             /* cut, and still a line */
        n = (int)sizeof text - 1;
        text[n - 1] = '\n';
    }
    lock(&s_lock);
    first = !s_log.started;
    s_log.started = 1;
    if (!keep(text, (size_t)n))
        s_log.lost++;
    ready = s_log.lines || s_log.lost;
    ended = s_log.ended;
    unlock(&s_lock);
    if (first && !start()) {                    /* no thread: written here */
        lock(&s_lock);
        s_log.started = 0;
        unlock(&s_lock);
        xbox_HostLogFlush();
    } else if (ended) {                         /* another atexit's line */
        xbox_HostLogFlush();
    } else if (ready) {
        wake();
    }
}

void xbox_HostLogFlush(void)
{
    int ms;

    /* The writer may have died with s_out, or be the thread that crashed. */
    for (ms = 0; !try_lock(&s_out); ms++) {
        if (ms == FLUSH_MS)
            return;
        nap();
    }
    write_out(1);
    unlock(&s_out);
}
