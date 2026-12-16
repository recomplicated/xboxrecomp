/*
 * input_pad_hold test: see CMakeLists.txt. Presses at made-up times, and
 * what the title sees of them.
 */
#include "pad_hold.h"
#include "xinput_xbox.h"
#include <stdio.h>

#define BACK  XBOX_GAMEPAD_BACK
#define START XBOX_GAMEPAD_START
#define UP    XBOX_GAMEPAD_DPAD_UP

static int g_fail, g_menu, g_refuse;

#define SEES(port, in, at, want) do { \
    unsigned got_ = xbox_PadHoldApply(port, in, at); \
    if (got_ != (unsigned)(want)) { g_fail++; \
        printf("FAIL line %d: sees 0x%02X, want 0x%02X\n", __LINE__, got_, (unsigned)(want)); } \
} while (0)
#define FAR(at, want) do { \
    unsigned got_ = xbox_PadHoldProgress(at); \
    if (got_ != (want)) { g_fail++; \
        printf("FAIL line %d: progress %u, want %u\n", __LINE__, got_, (unsigned)(want)); } \
} while (0)
#define MENU(want) do { \
    if (g_menu != (want)) { g_fail++; \
        printf("FAIL line %d: menu %d, want %d\n", __LINE__, g_menu, (want)); } \
    g_menu = 0; \
} while (0)

static int menu(void)
{
    if (g_refuse)
        return 0;
    g_menu++;
    return 1;
}

int main(int argc, char **argv)
{
    (void)argv;

    /* No menu in the program: untouched. */
    SEES(0, BACK, 1000, BACK);
    SEES(0, BACK, 9000, BACK);
    SEES(0, 0, 9001, 0);

    xbox_PadHoldHandler(menu);
    if (argc > 1) {                     /* RECOMP_PAD_MENU_MS=0 */
        SEES(0, BACK, 10000, BACK);
        SEES(0, BACK, 20000, BACK);
        FAR(20000, 0);
        SEES(0, 0, 20001, 0);
        MENU(0);
        goto done;
    }

    /* Short: hidden while down, played after; the rest passes through. */
    SEES(0, BACK, 10000, 0);
    SEES(0, BACK | UP, 10749, UP);
    SEES(0, UP, 10749, BACK | UP);
    SEES(0, 0, 10848, BACK);
    SEES(0, 0, 10849, 0);
    SEES(0, 0, 10900, 0);
    MENU(0);

    /* Long: the menu once, at the limit, and never the title. */
    SEES(0, BACK, 20000, 0);
    FAR(20250, 0);                      /* not for a short press */
    FAR(20251, 2);
    FAR(20500, 500);
    SEES(0, BACK, 20749, 0);
    FAR(20749, 998);
    MENU(0);
    FAR(20800, 1000);                   /* not asked for since */
    FAR(21501, 0);
    SEES(0, BACK, 20750, 0);
    FAR(20751, 0);
    MENU(1);
    SEES(0, BACK, 29000, 0);
    SEES(0, 0, 29001, 0);
    SEES(0, 0, 29002, 0);
    MENU(0);
    /* And again, which closes it. */
    SEES(0, BACK, 30000, 0);
    SEES(0, BACK, 30750, 0);
    SEES(0, 0, 30751, 0);
    MENU(1);

    /* With Start, before or after: the title's at once, for as long. */
    SEES(0, BACK, 40000, 0);
    SEES(0, BACK | START, 40100, BACK | START);
    FAR(40500, 0);
    SEES(0, BACK, 49000, BACK);
    SEES(0, 0, 49001, 0);
    SEES(0, START, 50000, START);
    SEES(0, BACK | START, 50001, BACK | START);
    SEES(0, 0, 50002, 0);
    MENU(0);

    /* The menu cannot be shown: the title gets the rest of the press. */
    g_refuse = 1;
    SEES(0, BACK, 60000, 0);
    SEES(0, BACK, 60750, BACK);
    g_refuse = 0;
    SEES(0, BACK, 62000, BACK);
    SEES(0, 0, 62001, 0);
    MENU(0);

    /* Two quick presses are two, with a released report between. */
    SEES(0, BACK, 70000, 0);
    SEES(0, 0, 70050, BACK);
    SEES(0, BACK, 70120, BACK);
    SEES(0, BACK, 70150, 0);
    SEES(0, BACK, 70160, 0);
    SEES(0, 0, 70200, BACK);
    SEES(0, 0, 70300, 0);
    MENU(0);

    /* Pulled out while down: no menu, and nothing left for the next pad. */
    SEES(0, BACK, 80000, 0);
    xbox_PadHoldReset(0);
    SEES(0, 0, 80400, 0);
    SEES(0, BACK, 81000, 0);
    SEES(0, BACK, 81700, 0);
    MENU(0);
    xbox_PadHoldReset(0);

    /* Each port on its own. */
    SEES(0, BACK, 90000, 0);
    SEES(3, BACK, 90700, 0);
    SEES(0, BACK, 90750, 0);
    MENU(1);
    SEES(3, 0, 90751, BACK);
    SEES(0, 0, 90751, 0);
    SEES(3, 0, 90900, 0);
    MENU(0);

done:
    printf(g_fail ? "%d failed\n" : "input_pad_hold: ok\n", g_fail);
    return g_fail != 0;
}
