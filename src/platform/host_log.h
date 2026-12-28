/*
 * host_log.h - log lines for a thread that must not wait for a file.
 *
 * A write to stderr can block for tens of milliseconds, on the disk or on
 * another thread's write. These lines are kept in memory, and a thread of
 * their own writes them to stderr. A crash or freeze report may write directly,
 * after xbox_HostLogFlush.
 */
#ifndef XBOX_HOST_LOG_H
#define XBOX_HOST_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__MINGW_PRINTF_FORMAT)
#define XBOX_HOST_LOG_FORMAT __attribute__((format(__MINGW_PRINTF_FORMAT, 1, 2)))
#elif defined(__GNUC__)
#define XBOX_HOST_LOG_FORMAT __attribute__((format(printf, 1, 2)))
#else
#define XBOX_HOST_LOG_FORMAT
#endif

/* As fprintf(stderr, ...), from any thread. Text is written a whole line at a
 * time, so a line may be put together from several calls. A call's text ends
 * at 2047 characters. With 64 MB waiting, more is dropped and counted. */
void xbox_HostLog(const char *format, ...) XBOX_HOST_LOG_FORMAT;

/* Returns when all of it is written; gives up after 2 s. It runs by itself at
 * exit(), at abort() and when the process crashes (Windows): call it before _Exit,
 * ExitProcess or TerminateProcess. */
void xbox_HostLogFlush(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_HOST_LOG_H */
