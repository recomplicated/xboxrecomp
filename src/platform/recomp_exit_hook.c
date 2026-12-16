/*
 * recomp_exit_hook.c - the hooks a window runs before ExitProcess
 * (recomp_exit_hook.h).
 */
#include "recomp_exit_hook.h"

#include <stddef.h>

#define HOOKS 4

/* Read by the window's thread: an aligned pointer store, so it sees a hook or
 * none. */
static recomp_exit_hook_fn volatile s_hooks[HOOKS];

void recomp_exit_hook_add(recomp_exit_hook_fn fn)
{
    int i;

    for (i = 0; i < HOOKS; i++)
        if (s_hooks[i] == NULL) {
            s_hooks[i] = fn;
            return;
        }
}

void recomp_exit_hook_run(const char *why)
{
    int i;

    for (i = 0; i < HOOKS && s_hooks[i] != NULL; i++)
        s_hooks[i](why);
}
