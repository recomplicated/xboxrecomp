/*
 * The keyboard as a pad on port 0. See keyboard.h.
 *
 * A title that waits on PRESS START is unreachable on a machine with no
 * controller plugged in, which is most machines someone brings this up on.
 * The whole point of a recompilation is to be able to look at the thing
 * running, and a build nobody can press a button in cannot be looked at.
 *
 * Off by default, because a keyboard silently acting as player 1 is
 * surprising when a real pad is what you meant to use. RECOMP_KEYBOARD=1
 * turns it on. It only ever answers for port 0, and is merged on top of a
 * pad connected there (xinput_device.c), so a real controller keeps working.
 *
 * Keys come from the game's window, which only receives them while it has
 * the focus, so typing in another window does not drive the game. Losing
 * the focus releases every key, or a key held across Alt-Tab or Cmd-Tab
 * would stay held for ever.
 */
#include "keyboard.h"
#include "input_map.h"
#include "platform/xr_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Reading this needs no lock. Each entry is written only by the window's
 * thread and read only by the game's poll, one byte at a time, and a press
 * seen a poll late is indistinguishable from one made a poll later. */
static volatile unsigned char s_key_down[256];
static volatile int s_overlay;

void xbox_InputSetOverlay(int what) { s_overlay = what; }
int  xbox_InputOverlay(void) { return s_overlay; }

void xbox_InputKeySet(int vk, int down)
{
    if ((unsigned)vk < 256)
        s_key_down[vk] = down ? 1 : 0;
}

void xbox_InputKeysClear(void)
{
    memset((void *)s_key_down, 0, sizeof s_key_down);
}

int xbox_InputWin32SideVk(int vk, uint32_t lparam)
{
    unsigned scan = (lparam >> 16) & 0xFF;
    int extended = (lparam >> 24) & 1;

    switch (vk) {
    case XBOX_VK_SHIFT:
        /* Right Shift is its own scan code, not an extended key. */
        return scan == 0x36 ? XBOX_VK_RSHIFT : XBOX_VK_LSHIFT;
    case XBOX_VK_CONTROL:
        return extended ? XBOX_VK_RCONTROL : XBOX_VK_LCONTROL;
    case XBOX_VK_MENU:
        return extended ? XBOX_VK_RMENU : XBOX_VK_LMENU;
    }
    return 0;
}

int xbox_InputWin32MouseVk(unsigned msg, uint32_t wparam, int *down)
{
    /* winuser.h's message numbers; no window header here. */
    switch (msg) {
    case 0x0201: *down = 1; return XBOX_VK_LBUTTON;   /* WM_LBUTTONDOWN */
    case 0x0202: *down = 0; return XBOX_VK_LBUTTON;   /* WM_LBUTTONUP */
    case 0x0204: *down = 1; return XBOX_VK_RBUTTON;   /* WM_RBUTTONDOWN */
    case 0x0205: *down = 0; return XBOX_VK_RBUTTON;   /* WM_RBUTTONUP */
    case 0x0207: *down = 1; return XBOX_VK_MBUTTON;   /* WM_MBUTTONDOWN */
    case 0x0208: *down = 0; return XBOX_VK_MBUTTON;   /* WM_MBUTTONUP */
    case 0x020B:                                      /* WM_XBUTTONDOWN */
    case 0x020C:                                      /* WM_XBUTTONUP */
        *down = msg == 0x020B;
        switch (wparam >> 16) {                       /* GET_XBUTTON_WPARAM */
        case 1: return XBOX_VK_XBUTTON1;
        case 2: return XBOX_VK_XBUTTON2;
        }
        return 0;
    }
    return 0;
}

int xbox_FramebufferKeyDown(int vk)
{
    if ((unsigned)vk > 255)
        return 0;
    return s_key_down[vk] != 0;
}

/* The one map, on every host. Z X C V for A B X Y is the usual emulator
 * row. The left thumb is W/S/A/D, because Mac laptops have no numeric
 * keypad and a title may walk on the stick, not the d-pad; keypad 8/2/4/6
 * drive the left stick too. Arrows stay the d-pad: as a stick
 * too they would feed the menus two sources for one press. */
const xbox_key_row xbox_key_map[] = {
    { "Up arrow",        { XBOX_VK_UP },     XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_UP,     0, "D-pad up" },
    { "Down arrow",      { XBOX_VK_DOWN },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_DOWN,   0, "D-pad down" },
    { "Left arrow",      { XBOX_VK_LEFT },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_LEFT,   0, "D-pad left" },
    { "Right arrow",     { XBOX_VK_RIGHT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_RIGHT,  0, "D-pad right" },
    { "Enter",           { XBOX_VK_RETURN }, XBOX_KEY_BUTTON, XBOX_GAMEPAD_START,       0, "START" },
    { "Backspace",       { XBOX_VK_BACK },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_BACK,        0, "BACK" },
    { "Shift",           { XBOX_VK_SHIFT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_LEFT_THUMB,  0, "Left stick click" },
    { "Ctrl",            { XBOX_VK_CONTROL },XBOX_KEY_BUTTON, XBOX_GAMEPAD_RIGHT_THUMB, 0, "Right stick click" },
    { "Z",               { 'Z' },            XBOX_KEY_ANALOG, XBOX_BUTTON_A,            0, "A" },
    { "X",               { 'X' },            XBOX_KEY_ANALOG, XBOX_BUTTON_B,            0, "B" },
    { "C",               { 'C' },            XBOX_KEY_ANALOG, XBOX_BUTTON_X,            0, "X" },
    { "V",               { 'V' },            XBOX_KEY_ANALOG, XBOX_BUTTON_Y,            0, "Y" },
    { "Q",               { 'Q' },            XBOX_KEY_ANALOG, XBOX_BUTTON_WHITE,        0, "White" },
    { "E",               { 'E' },            XBOX_KEY_ANALOG, XBOX_BUTTON_BLACK,        0, "Black" },
    { "1",               { '1' },            XBOX_KEY_ANALOG, XBOX_BUTTON_LTRIGGER,     0, "Left trigger" },
    { "3",               { '3' },            XBOX_KEY_ANALOG, XBOX_BUTTON_RTRIGGER,     0, "Right trigger" },
    { "W or keypad 8",   { 'W', XBOX_VK_NUMPAD8 }, XBOX_KEY_AXIS, XBOX_KEY_LY, +1, "Left stick up" },
    { "S or keypad 2",   { 'S', XBOX_VK_NUMPAD2 }, XBOX_KEY_AXIS, XBOX_KEY_LY, -1, "Left stick down" },
    { "A or keypad 4",   { 'A', XBOX_VK_NUMPAD4 }, XBOX_KEY_AXIS, XBOX_KEY_LX, -1, "Left stick left" },
    { "D or keypad 6",   { 'D', XBOX_VK_NUMPAD6 }, XBOX_KEY_AXIS, XBOX_KEY_LX, +1, "Left stick right" },
    { "I",               { 'I' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             +1, "Right stick up" },
    { "K",               { 'K' },            XBOX_KEY_AXIS,   XBOX_KEY_RY,             -1, "Right stick down" },
    { "J",               { 'J' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             -1, "Right stick left" },
    { "L",               { 'L' },            XBOX_KEY_AXIS,   XBOX_KEY_RX,             +1, "Right stick right" },
};
const size_t xbox_key_map_count = sizeof xbox_key_map / sizeof xbox_key_map[0];

/* The control a row of the map drives. The digital controls are the
 * wButtons bits in order and the analog ones the bAnalogButtons[] slots
 * (input_map.h), so the row's target says which. */
static int row_control(const xbox_key_row *r)
{
    static const uint8_t axis_control[4][2] = {      /* [axis][sign > 0] */
        [XBOX_KEY_LX] = { INPUT_LSTICK_LEFT, INPUT_LSTICK_RIGHT },
        [XBOX_KEY_LY] = { INPUT_LSTICK_DOWN, INPUT_LSTICK_UP },
        [XBOX_KEY_RX] = { INPUT_RSTICK_LEFT, INPUT_RSTICK_RIGHT },
        [XBOX_KEY_RY] = { INPUT_RSTICK_DOWN, INPUT_RSTICK_UP },
    };
    int bit;

    switch (r->kind) {
    case XBOX_KEY_BUTTON:
        for (bit = 0; bit < 8; bit++)
            if (r->target == 1u << bit)
                return INPUT_DPAD_UP + bit;
        break;
    case XBOX_KEY_ANALOG:
        if (r->target < 8)
            return INPUT_A + r->target;
        break;
    case XBOX_KEY_AXIS:
        if (r->target < 4)
            return axis_control[r->target][r->sign > 0];
        break;
    }
    return -1;
}

static const char *const *s_layout;

void xbox_InputKeyboardLayout(const char *const *lines)
{
    s_layout = lines;
}

/* "control = keys" into b; what is not a control or a key is said and skipped. */
static void layout_line(InputBindings *b, const char *line, const char *where)
{
    char name[32];
    const char *eq = strchr(line, '=');
    size_t n;
    int c;

    while (*line == ' ')
        line++;
    n = eq ? (size_t)(eq - line) : 0;
    while (n && line[n - 1] == ' ')
        n--;
    c = -1;
    if (eq && n && n < sizeof name) {
        memcpy(name, line, n);
        name[n] = 0;
        c = xbox_InputMap_ControlFromName(name);
    }
    if (c < 0)
        fprintf(stderr, "[KEYS] %s: \"%s\" ignored: not control = keys\n", where, line);
    else if (xbox_InputMap_BindingsParse(b, c, eq + 1) > 0)
        fprintf(stderr, "[KEYS] %s: %s has a name that is no key, skipped\n", where, line);
}

/* The game's layout, or the map above; then settings.ini's [keys], control by control. */
static void bindings_make(InputBindings *b)
{
    char value[128], line[160];

    memset(b, 0, sizeof *b);
    /* Full deflection on a diagonal, as this map has always given. */
    b->diagonal = INPUT_DIAGONAL_FULL;
    if (s_layout) {
        for (const char *const *l = s_layout; *l; l++)
            layout_line(b, *l, "the game's layout");
    } else {
        for (size_t i = 0; i < xbox_key_map_count; i++) {
            const xbox_key_row *r = &xbox_key_map[i];
            int c = row_control(r);
            for (int k = 0; k < 2; k++)
                if (c >= 0 && r->vk[k] && b->count[c] < INPUT_BINDINGS_PER_CONTROL)
                    b->key[c][b->count[c]++] = r->vk[k];
        }
    }
    for (int c = 0; c < INPUT_CONTROL_COUNT; c++)
        if (xr_setting_get("keys", xbox_InputMap_ControlName(c), value, sizeof value)) {
            snprintf(line, sizeof line, "%s = %s", xbox_InputMap_ControlName(c), value);
            layout_line(b, line, "settings.ini [keys]");
        }
}

void xbox_InputKeyboardBindings(InputBindings *b)
{
    /* Made once: the layout is set before the first poll, and [keys] is read at a start. */
    static InputBindings made;
    static volatile int ready;

    if (!ready) {
        bindings_make(&made);
        ready = 1;
    }
    *b = made;
}

/* What the pad's controls are called, for a list of the keys. */
static const char *const k_guest[INPUT_CONTROL_COUNT] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "START", "BACK",
    "Left stick click", "Right stick click", "A", "B", "X", "Y", "Black", "White",
    "Left trigger", "Right trigger",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};

int xbox_InputKeyboardKeys(int control, char *keys, size_t n, const char **guest)
{
    InputBindings b;
    size_t at = 0;

    if (control < 0 || control >= INPUT_CONTROL_COUNT || !n)
        return 0;
    xbox_InputKeyboardBindings(&b);
    keys[0] = 0;
    for (int k = 0; k < b.count[control]; k++) {
        const char *name = xbox_InputMap_KeyName(b.key[control][k]);
        int w;

        if (!name)
            continue;
        w = snprintf(keys + at, n - at, "%s%c%s", at ? " or " : "",
                     name[0] >= 'a' && name[0] <= 'z' ? name[0] - 'a' + 'A' : name[0], name + 1);
        if (w < 0 || (size_t)w >= n - at)
            break;
        at += (size_t)w;
    }
    *guest = k_guest[control];
    return keys[0] != 0;
}

void xbox_InputKeyboardState(XBOX_INPUT_STATE *out)
{
    static DWORD packet;
    InputBindings b;
    uint8_t down[INPUT_KEY_COUNT];
    int taken = s_overlay == XBOX_OVERLAY_ALL;

    /* One snapshot of the table, so a poll sees one set of keys. */
    for (int vk = 0; vk < INPUT_KEY_COUNT; vk++)
        down[vk] = taken ? 0 : s_key_down[vk];
    xbox_InputKeyboardBindings(&b);

    memset(out, 0, sizeof *out);
    /* Buttons set their bit, analog keys read 255 (a title that reads
     * these as a pressure never sees a press if they are 1), stick keys
     * are full deflection and opposite keys cancel. */
    xbox_InputMap_KeysResolve(&b, down, &out->Gamepad);

    /* The title's input layer looks for button edges, so the packet number
     * has to move whenever the state does or a press is never noticed. */
    out->dwPacketNumber = ++packet;
}

int xbox_InputKeyboardOn(void)
{
    static const char *const kOnOff[] = { "off", "on", NULL };

    return xr_setting_word("input", "keyboard", "RECOMP_KEYBOARD", kOnOff, 0);
}

int xbox_InputKeyboardPoll(XBOX_INPUT_STATE *out)
{
    if (!xbox_InputKeyboardOn())
        return 0;
    xbox_InputKeyboardState(out);
    return 1;
}
