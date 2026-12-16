/*
 * Back held opens the menu (pad_hold.h).
 */
#include "pad_hold.h"
#include "xinput_xbox.h"
#include <stdio.h>
#include <stdlib.h>

enum {
    IDLE,       /* Back is up */
    WAITING,    /* down, short or long not known yet: hidden */
    TAPPING,    /* a short press, played to the title */
    PASSING,    /* down, and the title's */
    TAKEN       /* down, and the menu's: hidden */
};

static volatile struct {
    int      state;
    uint64_t since;     /* WAITING: pressed; TAPPING: the tap began */
} s_pad[XBOX_MAX_CONTROLLERS];

/* Set by the presenter's thread, read by the one that polls. */
static int (*volatile s_menu)(void);

void xbox_PadHoldHandler(int (*menu)(void)) { s_menu = menu; }

unsigned xbox_PadHoldMs(void)
{
    static int ms = -1;

    if (ms < 0) {
        const char *e = getenv("RECOMP_PAD_MENU_MS");
        int v = XBOX_PAD_HOLD_MS;

        if (e && (sscanf(e, "%d", &v) != 1 || v < 0)) {
            fprintf(stderr, "[INPUT] RECOMP_PAD_MENU_MS=%s: want milliseconds, or 0\n", e);
            v = XBOX_PAD_HOLD_MS;
        }
        ms = v;
    }
    return (unsigned)ms;
}

void xbox_PadHoldReset(unsigned port)
{
    if (port < XBOX_MAX_CONTROLLERS)
        s_pad[port].state = IDLE;
}

unsigned xbox_PadHoldProgress(uint64_t now)
{
    const uint64_t limit = xbox_PadHoldMs(), from = limit / 3;
    unsigned port, most = 0;

    for (port = 0; port < XBOX_MAX_CONTROLLERS; port++) {
        uint64_t since = s_pad[port].since, ms = now > since ? now - since : 0;
        unsigned done;

        /* Much past the limit, the title has stopped asking for the pad. */
        if (s_pad[port].state != WAITING || ms <= from || ms > 2 * limit)
            continue;
        done = ms >= limit ? 1000 : 1 + (unsigned)((ms - from) * 999 / (limit - from));
        if (done > most)
            most = done;
    }
    return most;
}

uint16_t xbox_PadHoldApply(unsigned port, uint16_t buttons, uint64_t now)
{
    const uint16_t hidden = (uint16_t)(buttons & ~XBOX_GAMEPAD_BACK);
    const uint16_t shown = (uint16_t)(buttons | XBOX_GAMEPAD_BACK);
    const int down = (buttons & XBOX_GAMEPAD_BACK) != 0;
    int (*menu)(void) = s_menu;

    if (port >= XBOX_MAX_CONTROLLERS)
        return buttons;

    switch (s_pad[port].state) {
    case TAPPING:
        if (now - s_pad[port].since < XBOX_PAD_HOLD_TAP_MS)
            return shown;
        s_pad[port].state = IDLE;
        /* A press since then starts here, after one released report. */
        return hidden;
    case IDLE:
        if (!down)
            return buttons;
        s_pad[port].since = now;        /* first: xbox_PadHoldProgress() */
        s_pad[port].state = menu && xbox_PadHoldMs() ? WAITING : PASSING;
        break;
    default:
        break;
    }

    if (s_pad[port].state == WAITING) {
        if (!down) {
            s_pad[port].state = TAPPING;
            s_pad[port].since = now;
            return shown;
        }
        if (buttons & XBOX_GAMEPAD_START)
            s_pad[port].state = PASSING;
        else if (now - s_pad[port].since >= xbox_PadHoldMs())
            s_pad[port].state = menu && menu() ? TAKEN : PASSING;
        else
            return hidden;
    }
    if (!down) {
        s_pad[port].state = IDLE;
        return buttons;
    }
    return s_pad[port].state == TAKEN ? hidden : buttons;
}
