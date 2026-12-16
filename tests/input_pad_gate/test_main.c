/*
 * input_pad_gate test: see CMakeLists.txt.
 */
#include "pad_gate.h"
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static XBOX_GAMEPAD pad(WORD buttons, BYTE a, BYTE rt, SHORT lx)
{
    XBOX_GAMEPAD p;

    memset(&p, 0, sizeof p);
    p.wButtons = buttons;
    p.bAnalogButtons[XBOX_BUTTON_A] = a;
    p.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = rt;
    p.sThumbLX = lx;
    return p;
}

static int same(const XBOX_GAMEPAD *a, const XBOX_GAMEPAD *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

int main(void)
{
    static const XBOX_GAMEPAD none;
    XboxPadGate g = { 0, 0, 0 };
    XBOX_GAMEPAD p, was;

    /* Never shut: untouched, a stick's drift too. */
    was = p = pad(XBOX_GAMEPAD_START, 255, 10, 300);
    xbox_PadGate(&g, &p, 0);
    CHECK(same(&p, &was));

    /* Shut: nothing. */
    p = pad(XBOX_GAMEPAD_START, 255, 200, -30000);
    xbox_PadGate(&g, &p, 1);
    CHECK(same(&p, &none));

    /* Open again with the same held, and another pressed: only that one. */
    p = pad(XBOX_GAMEPAD_START | XBOX_GAMEPAD_DPAD_UP, 255, 200, -30000);
    xbox_PadGate(&g, &p, 0);
    CHECK(p.wButtons == XBOX_GAMEPAD_DPAD_UP && !p.bAnalogButtons[XBOX_BUTTON_A]
          && !p.bAnalogButtons[XBOX_BUTTON_RTRIGGER] && !p.sThumbLX);

    /* Each comes back once released, on its own. */
    p = pad(0, 255, 0, 0);
    xbox_PadGate(&g, &p, 0);
    CHECK(same(&p, &none));
    was = p = pad(XBOX_GAMEPAD_START, 0, 200, -30000);
    xbox_PadGate(&g, &p, 0);
    CHECK(same(&p, &was));
    was = p = pad(0, 255, 0, 0);
    xbox_PadGate(&g, &p, 0);
    CHECK(same(&p, &was));

    /* Pressed and released while shut: nothing is left. */
    p = pad(0, 255, 0, 0);
    xbox_PadGate(&g, &p, 1);
    p = pad(0, 0, 0, 0);
    xbox_PadGate(&g, &p, 1);
    was = p = pad(0, 255, 0, 0);
    xbox_PadGate(&g, &p, 0);
    CHECK(same(&p, &was));

    printf(g_fail ? "%d failed\n" : "input_pad_gate: ok\n", g_fail);
    return g_fail != 0;
}
