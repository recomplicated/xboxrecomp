/*
 * input_focus test: see CMakeLists.txt.
 */
#include "xinput_xbox.h"
#include "pad_hold.h"
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <xinput.h>

static int g_fail, g_focused = 1, g_menu, g_sends;
static XINPUT_GAMEPAD g_pad;
static XINPUT_VIBRATION g_motors;

#define CHECK(c) do { if (!(c)) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int xbox_InputFocused(void) { return g_focused; }
int xbox_InputOverlay(void) { return 0; }
int xbox_InputKeyboardPoll(XBOX_INPUT_STATE *s) { (void)s; return 0; }
int mkb_enabled(void) { return 0; }
int mkb_merge(DWORD port, XBOX_INPUT_STATE *s) { (void)port; (void)s; return 0; }

DWORD WINAPI XInputGetState(DWORD port, XINPUT_STATE *s)
{
    memset(s, 0, sizeof *s);
    s->Gamepad = g_pad;
    return port ? ERROR_DEVICE_NOT_CONNECTED : ERROR_SUCCESS;
}

DWORD WINAPI XInputSetState(DWORD port, XINPUT_VIBRATION *v)
{
    (void)port;
    g_motors = *v;
    g_sends++;
    return ERROR_SUCCESS;
}

DWORD WINAPI XInputGetCapabilities(DWORD port, DWORD flags, XINPUT_CAPABILITIES *c)
{
    (void)port; (void)flags; (void)c;
    return ERROR_DEVICE_NOT_CONNECTED;
}

static int menu(void) { g_menu++; return 1; }

/* What the title gets: the digital buttons, and A above them. */
static unsigned title(unsigned held)
{
    XBOX_INPUT_STATE s;

    g_pad.wButtons = (WORD)held;
    if (xbox_InputGetState(0, &s) != 0)
        return 0xBAD;
    return s.Gamepad.wButtons | (s.Gamepad.bAnalogButtons[XBOX_BUTTON_A] ? XINPUT_GAMEPAD_A : 0);
}

static void rumble(WORD speed)
{
    XBOX_VIBRATION v;

    v.wLeftMotorSpeed = v.wRightMotorSpeed = speed;
    CHECK(xbox_InputSetState(0, &v) == ERROR_SUCCESS);
}

int main(void)
{
    const unsigned A = XINPUT_GAMEPAD_A, BACK = XINPUT_GAMEPAD_BACK;
    XBOX_GAMEPAD m;
    int sends;

    xbox_PadHoldHandler(menu);

    /* Without the focus nobody gets a press; it is noted. */
    g_focused = 0;
    CHECK(title(0) == 0 && !xbox_InputPadIgnored());
    CHECK(title(A) == 0 && xbox_InputPadIgnored() && !xbox_InputPadUsed());
    /* What is held as it comes waits for its release. */
    g_focused = 1;
    CHECK(title(A) == 0 && !xbox_InputPadUsed());
    CHECK(title(0) == 0);
    CHECK(title(A) == A && xbox_InputPadUsed());
    /* And as it goes. */
    g_focused = 0;
    CHECK(title(A) == 0);
    g_focused = 1;
    CHECK(title(A) == 0 && title(0) == 0);

    /* Back, held without the focus or across its change: not the menu, and not a
     * short press either. */
    g_focused = 0;
    CHECK(title(BACK) == 0);
    Sleep(80);
    CHECK(title(BACK) == 0);
    g_focused = 1;
    CHECK(title(BACK) == 0);
    Sleep(80);
    CHECK(title(BACK) == 0 && title(0) == 0 && g_menu == 0);
    CHECK(title(BACK) == 0);
    g_focused = 0;
    CHECK(title(BACK) == 0 && title(0) == 0);
    g_focused = 1;
    CHECK(title(0) == 0 && g_menu == 0);
    /* With it, the menu. */
    CHECK(title(BACK) == 0);
    Sleep(80);
    CHECK(title(BACK) == 0 && g_menu == 1 && title(0) == 0);

    /* The menu's reading is shut by its caller without the focus. */
    g_pad.wButtons = (WORD)A;
    CHECK(xbox_InputMenuPad(&m, 1) && !m.bAnalogButtons[XBOX_BUTTON_A]);
    g_pad.wButtons = 0;

    /* The motors stop with the focus, once, and go on as last asked. */
    rumble(1000);
    CHECK(g_motors.wLeftMotorSpeed == 1000);
    g_focused = 0;
    CHECK(title(0) == 0 && g_motors.wLeftMotorSpeed == 0 && g_motors.wRightMotorSpeed == 0);
    sends = g_sends;
    rumble(2000);
    CHECK(title(0) == 0 && g_sends == sends);
    g_focused = 1;
    CHECK(title(0) == 0 && g_motors.wLeftMotorSpeed == 2000);
    rumble(0);
    sends = g_sends;
    g_focused = 0;
    CHECK(title(0) == 0 && g_sends == sends);   /* nothing to stop */

    printf(g_fail ? "%d failed\n" : "input_focus: ok\n", g_fail);
    return g_fail != 0;
}
