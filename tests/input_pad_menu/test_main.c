/*
 * input_pad_menu test: see CMakeLists.txt. Presses at made-up times, and
 * what the title sees of them.
 */
#include "pad_menu.h"
#include "xinput_xbox.h"
#include <stdio.h>

#define BACK  XBOX_GAMEPAD_BACK
#define START XBOX_GAMEPAD_START
#define BOTH  (BACK | START)
#define UP    XBOX_GAMEPAD_DPAD_UP

static int g_fail, g_menu, g_refuse;

#define SEES(port, in, at, want) do { \
    unsigned got_ = xbox_PadMenuApply(port, in, at); \
    if (got_ != (unsigned)(want)) { g_fail++; \
        printf("FAIL line %d: sees 0x%02X, want 0x%02X\n", __LINE__, got_, (unsigned)(want)); } \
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

    xbox_PadMenuHandler(menu);
    if (argc > 1) {                     /* RECOMP_PAD_MENU=0 */
        SEES(0, BACK, 10000, BACK);
        SEES(0, BOTH, 10016, BOTH);
        SEES(0, 0, 10032, 0);
        MENU(0);
        goto done;
    }

    /* Alone and short: hidden while down, played after; the rest passes. */
    SEES(0, BACK, 10000, 0);
    SEES(0, BACK | UP, 10079, UP);
    SEES(0, UP, 10079, BACK | UP);
    SEES(0, 0, 10178, BACK);
    SEES(0, 0, 10179, 0);
    SEES(0, START, 11000, 0);
    SEES(0, 0, 11030, START);
    SEES(0, 0, 11130, 0);
    /* And long: the title's from the limit on, for as long. */
    SEES(0, START, 12000, 0);
    SEES(0, START, 12080, START);
    SEES(0, START, 19000, START);
    SEES(0, 0, 19001, 0);
    MENU(0);

    /* Together, either first or in one report: the menu once, never the title. */
    SEES(0, BACK, 20000, 0);
    SEES(0, BOTH | UP, 20050, UP);
    MENU(1);
    SEES(0, BOTH, 29000, 0);
    SEES(0, START, 29001, 0);
    SEES(0, BOTH, 29002, 0);            /* one of them let go is not the end */
    SEES(0, BACK, 29003, 0);
    SEES(0, 0, 29004, 0);
    SEES(0, 0, 29005, 0);
    MENU(0);
    SEES(0, START, 30000, 0);
    SEES(0, BOTH, 30030, 0);
    SEES(0, 0, 30060, 0);
    MENU(1);
    SEES(0, BOTH, 31000, 0);
    SEES(0, 0, 31010, 0);
    MENU(1);

    /* Start long after Back: the menu too, and Back ends for the title. */
    SEES(0, BACK, 40000, 0);
    SEES(0, BACK, 40100, BACK);
    SEES(0, BOTH, 41000, 0);
    SEES(0, BACK, 41100, 0);
    SEES(0, 0, 41200, 0);
    MENU(1);

    /* The menu cannot be shown: the title gets both, until released. */
    g_refuse = 1;
    SEES(0, BOTH, 60000, BOTH);
    g_refuse = 0;
    SEES(0, BOTH, 62000, BOTH);
    SEES(0, BACK, 62001, BACK);
    SEES(0, 0, 62002, 0);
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

    /* Pulled out while down: nothing left for the next pad. */
    SEES(0, BACK, 80000, 0);
    xbox_PadMenuReset(0);
    SEES(0, 0, 80040, 0);
    MENU(0);

    /* Each port on its own: one button each is not both. */
    SEES(0, BACK, 90000, 0);
    SEES(3, START, 90010, 0);
    SEES(0, BOTH, 90020, 0);
    MENU(1);
    SEES(3, 0, 90030, START);
    SEES(0, 0, 90030, 0);
    SEES(3, 0, 90130, 0);
    MENU(0);

done:
    printf(g_fail ? "%d failed\n" : "input_pad_menu: ok\n", g_fail);
    return g_fail != 0;
}
