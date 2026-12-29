/**
 * Xbox Input Compatibility Layer
 *
 * Translates the Xbox controller API to a host gamepad backend.
 * Handles the structural differences between the Xbox gamepad
 * (analog buttons as bytes, separate trigger channels) and the host
 * (digital face buttons, trigger axes).
 *
 *   _WIN32 -> Windows XInput
 *   Android -> what the window's thread reports (xbox_InputPadSet)
 *   other POSIX -> SDL2 GameController
 */

#include "xinput_xbox.h"
#include "input_focus.h"
#include "keyboard.h"
#include "mkb_input.h"
#include "pad_gate.h"
#include "pad_hold.h"
#include "rumble_map.h"
#include <stdlib.h>
#include <string.h>

/* Merge the keyboard on top of a pad on port 0 rather than only standing in
 * for a missing one.
 *
 * The first version put the keyboard behind XInput's failure, on the
 * assumption that with nothing plugged in the call would fail. It does
 * not: under Wine XInputGetState returns ERROR_SUCCESS and a gamepad
 * with every button at rest, so the fallback was unreachable and
 * pressing a key did nothing at all.
 *
 * Merging is also the better rule. A real pad keeps working -- its
 * buttons are already in pState and the keyboard only adds to them --
 * and there is no special case left to get wrong. */
static void keyboard_merge(XBOX_INPUT_STATE *pState)
{
    XBOX_INPUT_STATE kb;
    int i;

    if (!xbox_InputKeyboardPoll(&kb))
        return;
    pState->Gamepad.wButtons |= kb.Gamepad.wButtons;
    for (i = 0; i < 8; i++)
        if (kb.Gamepad.bAnalogButtons[i] > pState->Gamepad.bAnalogButtons[i])
            pState->Gamepad.bAnalogButtons[i] = kb.Gamepad.bAnalogButtons[i];
    if (kb.Gamepad.sThumbLX) pState->Gamepad.sThumbLX = kb.Gamepad.sThumbLX;
    if (kb.Gamepad.sThumbLY) pState->Gamepad.sThumbLY = kb.Gamepad.sThumbLY;
    if (kb.Gamepad.sThumbRX) pState->Gamepad.sThumbRX = kb.Gamepad.sThumbRX;
    if (kb.Gamepad.sThumbRY) pState->Gamepad.sThumbRY = kb.Gamepad.sThumbRY;
    /* The input layer records edges, so an unchanged packet number is
     * read as the same state and the press never happens. */
    pState->dwPacketNumber = kb.dwPacketNumber;
}

#define IGNORED_MS 3000

static volatile int s_pad_used;
static volatile uint64_t s_pad_ignored_at;

int xbox_InputPadUsed(void) { return s_pad_used; }

int xbox_InputPadIgnored(void)
{
    uint64_t at = s_pad_ignored_at;

    return at && GetTickCount64() - at < IGNORED_MS;
}

static int touched(const XBOX_GAMEPAD *pad)
{
    int i, any = pad->wButtons != 0;

    for (i = 0; i < 8; i++)
        any |= pad->bAnalogButtons[i] >= XBOX_ANALOG_BUTTON_THRESHOLD;
    return any;
}

/* What the title gets of the pad on this port: nothing without the focus, Back
 * once it is known not to be held for the menu, and nothing while the menu is
 * open. */
static void title_pad(DWORD port, XBOX_GAMEPAD *pad)
{
    static XboxPadGate away[XBOX_MAX_CONTROLLERS], gate[XBOX_MAX_CONTROLLERS];
    static int was[XBOX_MAX_CONTROLLERS];
    int focused = xbox_InputFocused(), now = touched(pad);

    if (now && !was[port] && !focused)
        s_pad_ignored_at = GetTickCount64();
    was[port] = now;
    xbox_PadGate(&away[port], pad, !focused);
    if (!focused)
        xbox_PadHoldReset(port);        /* not a short press either */
    if (touched(pad))
        s_pad_used = 1;
    pad->wButtons = xbox_PadHoldApply(port, pad->wButtons, GetTickCount64());
    xbox_PadGate(&gate[port], pad, xbox_InputOverlay() == XBOX_OVERLAY_ALL);
}

#if defined(_WIN32) || defined(__ANDROID__)
/* Another pad's, for xbox_InputMenuPad(): whichever is held more. */
static void menu_pad_add(XBOX_GAMEPAD *out, const XBOX_GAMEPAD *pad)
{
    int i;

    out->wButtons |= pad->wButtons;
    for (i = 0; i < 8; i++)
        if (pad->bAnalogButtons[i] > out->bAnalogButtons[i])
            out->bAnalogButtons[i] = pad->bAnalogButtons[i];
    if (abs(pad->sThumbLX) > abs(out->sThumbLX)) out->sThumbLX = pad->sThumbLX;
    if (abs(pad->sThumbLY) > abs(out->sThumbLY)) out->sThumbLY = pad->sThumbLY;
    if (abs(pad->sThumbRX) > abs(out->sThumbRX)) out->sThumbRX = pad->sThumbRX;
    if (abs(pad->sThumbRY) > abs(out->sThumbRY)) out->sThumbRY = pad->sThumbRY;
}
#endif

/* ======================================================================== */
#if defined(_WIN32)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#pragma comment(lib, "xinput.lib")

static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS] = { FALSE };
static DWORD g_last_packet[XBOX_MAX_CONTROLLERS] = { 0 };

/* What the title last asked of each pad's motors. They stand still without the
 * focus: another program may have the pad. */
static XINPUT_VIBRATION s_rumble[XBOX_MAX_CONTROLLERS];
static int s_rumble_off[XBOX_MAX_CONTROLLERS];

/* As the focus goes and comes. */
static void rumble_focus(DWORD port)
{
    const int off = !xbox_InputFocused();
    XINPUT_VIBRATION v = { 0, 0 };

    if (off == s_rumble_off[port])
        return;
    s_rumble_off[port] = off;
    if (!s_rumble[port].wLeftMotorSpeed && !s_rumble[port].wRightMotorSpeed)
        return;
    if (!off)
        v = s_rumble[port];
    XInputSetState(port, &v);
}

/* The keyboard on port 0 (RECOMP_KEYBOARD=1) comes from keyboard.c, shared
 * with the SDL backend; the GDI window in host_window.c records the keys. */

void xbox_InputInit(void)
{
    for (DWORD i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        XINPUT_STATE state;
        DWORD result = XInputGetState(i, &state);
        g_controller_connected[i] = (result == ERROR_SUCCESS);
    }
}

/* An XInput pad in the Xbox's layout. */
static void from_xinput(const XINPUT_GAMEPAD *xi, XBOX_GAMEPAD *out)
{
    out->wButtons = xi->wButtons & 0x00FF;

    out->bAnalogButtons[XBOX_BUTTON_A] =
        (xi->wButtons & XINPUT_GAMEPAD_A) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_B] =
        (xi->wButtons & XINPUT_GAMEPAD_B) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_X] =
        (xi->wButtons & XINPUT_GAMEPAD_X) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_Y] =
        (xi->wButtons & XINPUT_GAMEPAD_Y) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_BLACK] =
        (xi->wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_WHITE] =
        (xi->wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 255 : 0;
    out->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = xi->bLeftTrigger;
    out->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = xi->bRightTrigger;

    out->sThumbLX = xi->sThumbLX;
    out->sThumbLY = xi->sThumbLY;
    out->sThumbRX = xi->sThumbRX;
    out->sThumbRY = xi->sThumbRY;
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    XINPUT_STATE xi_state;
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = XInputGetState(dwPort, &xi_state);
    if (result != ERROR_SUCCESS) {
        g_controller_connected[dwPort] = FALSE;
        xbox_PadHoldReset(dwPort);
        if (dwPort == 0) {
            /* Keyboard and mouse stand in for an absent pad, so the game is
             * playable with no controller plugged in. */
            int kb;
            memset(pState, 0, sizeof *pState);
            kb = xbox_InputKeyboardPoll(pState);
            if (mkb_merge(dwPort, pState))
                g_controller_connected[dwPort] = TRUE;
            if (kb || mkb_enabled())
                return ERROR_SUCCESS;
        }
        return result;
    }

    g_controller_connected[dwPort] = TRUE;
    g_last_packet[dwPort] = xi_state.dwPacketNumber;

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = xi_state.dwPacketNumber;
    from_xinput(&xi_state.Gamepad, &pState->Gamepad);
    title_pad(dwPort, &pState->Gamepad);
    rumble_focus(dwPort);

    if (dwPort == 0)
        keyboard_merge(pState);

    /* Mouse+keyboard merges on top of a real pad too: the mouse owns the
     * aim stick while it is moving, WASD owns movement while held. */
    if (dwPort == 0)
        mkb_merge(dwPort, pState);

    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    XBOX_VIBRATION v;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    xbox_RumbleMapApply(dwPort, pVibration, &v);
    rumble_focus(dwPort);
    s_rumble[dwPort].wLeftMotorSpeed = v.wLeftMotorSpeed;
    s_rumble[dwPort].wRightMotorSpeed = v.wRightMotorSpeed;
    if (s_rumble_off[dwPort])
        return g_controller_connected[dwPort] ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
    return XInputSetState(dwPort, &s_rumble[dwPort]);
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return g_controller_connected[dwPort];
}

int xbox_InputMenuPad(XBOX_GAMEPAD *out, int shut)
{
    static XboxPadGate gate;
    int any = 0;
    DWORD port;

    memset(out, 0, sizeof *out);
    for (port = 0; port < XBOX_MAX_CONTROLLERS; port++) {
        XINPUT_STATE xi;
        XBOX_GAMEPAD pad;

        /* Asking for a pad that is not there is slow. */
        if (!g_controller_connected[port] || XInputGetState(port, &xi) != ERROR_SUCCESS)
            continue;
        any = 1;
        from_xinput(&xi.Gamepad, &pad);
        menu_pad_add(out, &pad);
    }
    xbox_PadGate(&gate, out, shut);
    return any;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    XINPUT_CAPABILITIES xi_caps;
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = XInputGetCapabilities(dwPort, dwFlags, &xi_caps);
    if (result != ERROR_SUCCESS) return result;

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type = xi_caps.Type;
    pCaps->SubType = xi_caps.SubType;
    pCaps->Flags = xi_caps.Flags;
    return ERROR_SUCCESS;
}

/* ======================================================================== */
#elif defined(__ANDROID__)
/* ====================  Android  ========================================= */
/* ======================================================================== */

static SRWLOCK s_pad_lock = SRWLOCK_INIT;
static XBOX_GAMEPAD s_pad[XBOX_MAX_CONTROLLERS];
static int s_pad_there[XBOX_MAX_CONTROLLERS];
static DWORD s_packet[XBOX_MAX_CONTROLLERS];

void xbox_InputPadSet(DWORD dwPort, const XBOX_GAMEPAD *pad)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS)
        return;
    AcquireSRWLockExclusive(&s_pad_lock);
    s_pad_there[dwPort] = pad != NULL;
    if (pad)
        s_pad[dwPort] = *pad;
    s_packet[dwPort]++;
    ReleaseSRWLockExclusive(&s_pad_lock);
}

void xbox_InputInit(void) {}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    return dwPort < XBOX_MAX_CONTROLLERS && s_pad_there[dwPort];
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!s_pad_there[dwPort]) {
        xbox_PadHoldReset(dwPort);
        if (dwPort == 0 && xbox_InputKeyboardPoll(pState))
            return ERROR_SUCCESS;
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    memset(pState, 0, sizeof *pState);
    AcquireSRWLockShared(&s_pad_lock);
    pState->Gamepad = s_pad[dwPort];
    pState->dwPacketNumber = s_packet[dwPort];
    ReleaseSRWLockShared(&s_pad_lock);
    title_pad(dwPort, &pState->Gamepad);
    if (dwPort == 0)
        keyboard_merge(pState);
    return ERROR_SUCCESS;
}

int xbox_InputMenuPad(XBOX_GAMEPAD *out, int shut)
{
    static XboxPadGate gate;
    int any = 0;
    DWORD port;

    memset(out, 0, sizeof *out);
    AcquireSRWLockShared(&s_pad_lock);
    for (port = 0; port < XBOX_MAX_CONTROLLERS; port++)
        if (s_pad_there[port]) {
            any = 1;
            menu_pad_add(out, &s_pad[port]);
        }
    ReleaseSRWLockShared(&s_pad_lock);
    xbox_PadGate(&gate, out, shut);
    return any;
}

/* No rumble yet. */
DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    XBOX_VIBRATION v;

    if (!pVibration || !xbox_InputIsConnected(dwPort))
        return ERROR_DEVICE_NOT_CONNECTED;
    xbox_RumbleMapApply(dwPort, pVibration, &v);
    return ERROR_SUCCESS;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (!pCaps || !xbox_InputIsConnected(dwPort))
        return ERROR_DEVICE_NOT_CONNECTED;
    memset(pCaps, 0, sizeof *pCaps);
    pCaps->Type = pCaps->SubType = 1;       /* a gamepad */
    return ERROR_SUCCESS;
}

/* ======================================================================== */
#else /* other POSIX hosts */
/* ====================  SDL2 GameController backend  ===================== */
/* ======================================================================== */

#include <SDL.h>

static SDL_GameController *g_pads[XBOX_MAX_CONTROLLERS];
static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS];
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

/* Set while the framebuffer window's main thread pumps SDL events
 * (src/video/host_window_sdl.c). The pump already updates the controllers,
 * and SDL_GameControllerUpdate pumps events itself, which on macOS must only
 * happen on the main thread; so then this side only reads them. */
static SDL_atomic_t g_main_pump;

void xbox_InputSetMainPump(int on)
{
    SDL_AtomicSet(&g_main_pump, on);
}

static void update_controllers(void)
{
    if (!SDL_AtomicGet(&g_main_pump))
        SDL_GameControllerUpdate();
}

static int controller_is_open_locked(SDL_JoystickID instance_id)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot]) {
            SDL_Joystick *joystick = SDL_GameControllerGetJoystick(g_pads[slot]);
            if (joystick && SDL_JoystickInstanceID(joystick) == instance_id)
                return 1;
        }
    }
    return 0;
}

static void refresh_controllers_locked(void)
{
    int count;

    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot] && !SDL_GameControllerGetAttached(g_pads[slot])) {
            SDL_GameControllerClose(g_pads[slot]);
            g_pads[slot] = NULL;
            g_controller_connected[slot] = FALSE;
        }
    }

    count = SDL_NumJoysticks();
    for (int i = 0; i < count; i++) {
        SDL_GameController *controller;
        SDL_JoystickID instance_id;
        int slot;

        if (!SDL_IsGameController(i))
            continue;
        instance_id = SDL_JoystickGetDeviceInstanceID(i);
        if (instance_id < 0 || controller_is_open_locked(instance_id))
            continue;
        for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
            if (!g_pads[slot])
                break;
        if (slot == XBOX_MAX_CONTROLLERS)
            break;
        controller = SDL_GameControllerOpen(i);
        if (controller) {
            g_pads[slot] = controller;
            g_controller_connected[slot] = TRUE;
        }
    }
}

static SDL_GameController *controller_for_port_locked(DWORD port)
{
    SDL_GameController *controller = g_pads[port];

    if (!controller || !SDL_GameControllerGetAttached(controller)) {
        refresh_controllers_locked();
        controller = g_pads[port];
    }
    g_controller_connected[port] =
        controller && SDL_GameControllerGetAttached(controller);
    return g_controller_connected[port] ? controller : NULL;
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    int any = 0;

    update_controllers();
    SDL_LockJoysticks();
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (g_pads[i] && !SDL_GameControllerGetAttached(g_pads[i])) {
            SDL_GameControllerClose(g_pads[i]);
            g_pads[i] = NULL;
            g_controller_connected[i] = FALSE;
        }
        any |= g_pads[i] != NULL;
    }
    SDL_UnlockJoysticks();
    return any;
}

void xbox_InputInit(void)
{
    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    SDL_LockJoysticks();
    refresh_controllers_locked();
    SDL_UnlockJoysticks();
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        xbox_PadHoldReset(dwPort);
        if (dwPort == 0 && xbox_InputKeyboardPoll(pState))
            return ERROR_SUCCESS;
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = ++g_packet[dwPort];

    WORD btn = 0;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP))    btn |= XBOX_GAMEPAD_DPAD_UP;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  btn |= XBOX_GAMEPAD_DPAD_DOWN;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  btn |= XBOX_GAMEPAD_DPAD_LEFT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) btn |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))      btn |= XBOX_GAMEPAD_START;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))       btn |= XBOX_GAMEPAD_BACK;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK))  btn |= XBOX_GAMEPAD_LEFT_THUMB;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) btn |= XBOX_GAMEPAD_RIGHT_THUMB;
    pState->Gamepad.wButtons = btn;

    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) ? 255 : 0;

    /* SDL trigger axes are 0..32767 -> Xbox analog button 0..255 */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7);
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7);

    /* SDL Y axis points down; the Xbox Y axis points up -- invert.
     * Use (-1 - v) so v = -32768 does not overflow SHORT. */
    pState->Gamepad.sThumbLX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    pState->Gamepad.sThumbLY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY));
    pState->Gamepad.sThumbRX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
    pState->Gamepad.sThumbRY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY));
    SDL_UnlockJoysticks();
    title_pad(dwPort, &pState->Gamepad);

    if (dwPort == 0)
        keyboard_merge(pState);
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    /* SDL rumble needs a duration; refresh for ~1s on each call (the game
     * polls vibration continuously). */
    XBOX_VIBRATION v;
    xbox_RumbleMapApply(dwPort, pVibration, &v);
    SDL_GameControllerRumble(c, v.wLeftMotorSpeed, v.wRightMotorSpeed, 1000);
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    BOOL connected;

    if (dwPort >= XBOX_MAX_CONTROLLERS)
        return FALSE;
    update_controllers();
    SDL_LockJoysticks();
    connected = controller_for_port_locked(dwPort) != NULL;
    SDL_UnlockJoysticks();
    return connected;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    if (!controller_for_port_locked(dwPort)) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    pCaps->Flags   = 0;
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

#endif /* _WIN32 */
