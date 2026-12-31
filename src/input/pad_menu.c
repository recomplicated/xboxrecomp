/*
 * Back and Start together open the menu (pad_menu.h).
 */
#include "pad_menu.h"
#include "xinput_xbox.h"
#include <stdlib.h>

#define BOTH (XBOX_GAMEPAD_BACK | XBOX_GAMEPAD_START)

enum {
    IDLE,       /* both are up */
    WAITING,    /* one is down, the other may follow: hidden */
    TAPPING,    /* a short press, played to the title */
    PASSING,    /* one is down, and the title's */
    REFUSED,    /* both were, and no menu came: the title's */
    TAKEN       /* both were, for the menu: hidden */
};

static struct {
    int      state;
    uint16_t which;     /* WAITING, TAPPING: the one pressed */
    uint64_t since;     /* WAITING: pressed; TAPPING: the tap began */
} s_pad[XBOX_MAX_CONTROLLERS];

/* Set by the presenter's thread, read by the one that polls. */
static int (*volatile s_menu)(void);

void xbox_PadMenuHandler(int (*menu)(void)) { s_menu = menu; }

int xbox_PadMenuOn(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PAD_MENU");

        on = !e || atoi(e) != 0;
    }
    return on;
}

void xbox_PadMenuReset(unsigned port)
{
    if (port < XBOX_MAX_CONTROLLERS)
        s_pad[port].state = IDLE;
}

uint16_t xbox_PadMenuApply(unsigned port, uint16_t buttons, uint64_t now)
{
    const uint16_t held = (uint16_t)(buttons & BOTH), rest = (uint16_t)(buttons & ~BOTH);
    int (*menu)(void) = s_menu;

    if (port >= XBOX_MAX_CONTROLLERS)
        return buttons;

    if (held == BOTH && s_pad[port].state != REFUSED && s_pad[port].state != TAKEN)
        s_pad[port].state = menu && xbox_PadMenuOn() && menu() ? TAKEN : REFUSED;

    switch (s_pad[port].state) {
    case IDLE:
        if (!held)
            return buttons;
        if (!menu || !xbox_PadMenuOn()) {
            s_pad[port].state = PASSING;
            return buttons;
        }
        s_pad[port].state = WAITING;
        s_pad[port].which = held;
        s_pad[port].since = now;
        return rest;
    case WAITING:
        if (!held) {
            s_pad[port].state = TAPPING;
            s_pad[port].since = now;
            return (uint16_t)(rest | s_pad[port].which);
        }
        if (now - s_pad[port].since < XBOX_PAD_MENU_WAIT_MS)
            return rest;
        s_pad[port].state = PASSING;
        return buttons;
    case TAPPING:
        if (now - s_pad[port].since < XBOX_PAD_MENU_TAP_MS)
            return (uint16_t)(rest | s_pad[port].which);
        /* A press since then starts after this released report. */
        s_pad[port].state = IDLE;
        return rest;
    case TAKEN:
        if (!held)
            s_pad[port].state = IDLE;
        return rest;
    default:        /* PASSING, REFUSED */
        if (!held)
            s_pad[port].state = IDLE;
        return buttons;
    }
}
