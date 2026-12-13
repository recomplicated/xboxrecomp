/*
 * Which vblank RECOMP_VBLANK selects (xbox_VblankMode): 0 or empty is off,
 * any other value the display mode's schedule.
 */
#include "kernel.h"

#include <stdio.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-58s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    check(xbox_VblankMode(NULL) == XBOX_VBLANK_OFF,
          "unset: no vblanks");
    check(xbox_VblankMode("0") == XBOX_VBLANK_OFF
          && xbox_VblankMode("") == XBOX_VBLANK_OFF,
          "RECOMP_VBLANK=0 (or empty): off");
    check(xbox_VblankMode("paced") == XBOX_VBLANK_PACED
          && xbox_VblankMode("1") == XBOX_VBLANK_PACED,
          "RECOMP_VBLANK=paced (or any other value): the schedule");
    printf("vblank_mode: %s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
