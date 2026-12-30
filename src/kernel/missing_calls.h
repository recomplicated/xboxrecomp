/*
 * missing_calls.h - calls to guest code the translator gave no function.
 *
 * Such a call is skipped and returns 0, so what goes wrong shows later and
 * elsewhere. Each address is logged at its 1st, 10th, 100th ... call, and
 * added once a run, with the time, to missing-calls.txt beside the exe.
 */
#ifndef MISSING_CALLS_H
#define MISSING_CALLS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t va;
    uint64_t calls;
} MissingCall;

/* A call to `va`: how, and the calls before it (" 00012340 ..."). */
void xbox_MissingCall(uint32_t va, const char *how, const char *before);

/* Counts a call to `va`, missing or to no code. Returns the count when it is
 * worth a line (1, 10, 100 ...: one for each call would slow the game), else 0. */
uint64_t xbox_CountCall(uint32_t va, int not_code);

/* The addresses met in this run, in order; returns how many, at most `most`. */
int xbox_MissingCalls(MissingCall *out, int most);
const char *xbox_MissingCallsFile(void);

#ifdef __cplusplus
}
#endif

#endif
