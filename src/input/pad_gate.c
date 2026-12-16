/*
 * The pad is the title's or the menu's (pad_gate.h).
 */
#include "pad_gate.h"
#include <string.h>

#define STICK_HELD 8000     /* past XInput's own dead zone for the left one */

static int moved(SHORT x, SHORT y)
{
    return x > STICK_HELD || x < -STICK_HELD || y > STICK_HELD || y < -STICK_HELD;
}

void xbox_PadGate(XboxPadGate *g, XBOX_GAMEPAD *pad, int shut)
{
    uint8_t analog = 0, sticks = 0;
    int i;

    for (i = 0; i < 8; i++)
        if (pad->bAnalogButtons[i] >= XBOX_ANALOG_BUTTON_THRESHOLD)
            analog |= (uint8_t)(1u << i);
    if (moved(pad->sThumbLX, pad->sThumbLY))
        sticks |= 1;
    if (moved(pad->sThumbRX, pad->sThumbRY))
        sticks |= 2;

    if (shut) {
        g->buttons = pad->wButtons;
        g->analog = analog;
        g->sticks = sticks;
        memset(pad, 0, sizeof *pad);
        return;
    }
    g->buttons &= pad->wButtons;
    g->analog &= analog;
    g->sticks &= sticks;
    pad->wButtons &= (WORD)~g->buttons;
    for (i = 0; i < 8; i++)
        if (g->analog & (1u << i))
            pad->bAnalogButtons[i] = 0;
    if (g->sticks & 1)
        pad->sThumbLX = pad->sThumbLY = 0;
    if (g->sticks & 2)
        pad->sThumbRX = pad->sThumbRY = 0;
}
