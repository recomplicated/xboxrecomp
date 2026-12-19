/*
 * A game's keyboard layout and settings.ini's [keys] over it (keyboard.c).
 *
 * The layout replaces the built-in map: a control it does not name has no
 * key. [keys] then changes the controls it names, "none" clearing one. Lines
 * that are no control, and names that are no key, are skipped. The list the
 * launcher shows (xbox_InputKeyboardKeys) reads the same bindings.
 */
#include "keyboard.h"
#include "input_map.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); } \
} while (0)

static const char *const k_layout[] = {
    "a = Space",
    "right_trigger = W, Up",
    "dpad_up=Up",
    "black = E",
    "y = Ctrl, Nokey",          /* Nokey is skipped, Ctrl kept */
    "bogus = Q",                /* no such control */
    "no equals sign",
    NULL
};

static void put(const char *name, const char *text)
{
    FILE *f = fopen(name, "wb");

    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int main(void)
{
    const char *file = "input_keyboard_layout_settings.ini";
    InputBindings b;
    XBOX_GAMEPAD pad;
    uint8_t down[INPUT_KEY_COUNT] = {0};
    char keys[64];
    const char *guest = NULL;
    int c;

    put(file, "[keys]\n"
              "a = Z\n"                 /* the player's own over the game's */
              "black = none\n"
              "left_trigger = S, Down\n" /* a control the layout left out */
              "[video]\nscale = 3x\n");
    set_env("RECOMP_SETTINGS", file);
    xbox_InputKeyboardLayout(k_layout);
    xbox_InputKeyboardBindings(&b);

    CHECK(b.count[INPUT_A] == 1 && b.key[INPUT_A][0] == 'Z');
    CHECK(b.count[INPUT_RIGHT_TRIGGER] == 2 && b.key[INPUT_RIGHT_TRIGGER][0] == 'W'
          && b.key[INPUT_RIGHT_TRIGGER][1] == XBOX_VK_UP);
    CHECK(b.count[INPUT_DPAD_UP] == 1 && b.key[INPUT_DPAD_UP][0] == XBOX_VK_UP);
    CHECK(b.count[INPUT_BLACK] == 0);
    CHECK(b.count[INPUT_Y] == 1 && b.key[INPUT_Y][0] == XBOX_VK_CONTROL);
    CHECK(b.count[INPUT_LEFT_TRIGGER] == 2 && b.key[INPUT_LEFT_TRIGGER][1] == XBOX_VK_DOWN);
    /* What neither names has no key: not the built-in map's Q for White. */
    CHECK(b.count[INPUT_WHITE] == 0 && b.count[INPUT_LSTICK_UP] == 0 && b.count[INPUT_START] == 0);
    for (c = 0, keys[0] = 0; c < INPUT_CONTROL_COUNT; c++)
        if (c != INPUT_A && c != INPUT_RIGHT_TRIGGER && c != INPUT_DPAD_UP && c != INPUT_Y
            && c != INPUT_LEFT_TRIGGER)
            CHECK(b.count[c] == 0);

    /* Up is both the trigger and the d-pad. */
    down[XBOX_VK_UP] = 1;
    xbox_InputMap_KeysResolve(&b, down, &pad);
    CHECK(pad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255);
    CHECK(pad.wButtons & XBOX_GAMEPAD_DPAD_UP);
    down[XBOX_VK_UP] = 0;
    down['Q'] = 1;
    xbox_InputMap_KeysResolve(&b, down, &pad);
    CHECK(pad.bAnalogButtons[XBOX_BUTTON_WHITE] == 0);

    /* The launcher's list. */
    CHECK(xbox_InputKeyboardKeys(INPUT_RIGHT_TRIGGER, keys, sizeof keys, &guest) == 1);
    CHECK(!strcmp(keys, "W or Up") && guest && !strcmp(guest, "Right trigger"));
    CHECK(xbox_InputKeyboardKeys(INPUT_Y, keys, sizeof keys, &guest) == 1 && !strcmp(keys, "Ctrl"));
    CHECK(xbox_InputKeyboardKeys(INPUT_BLACK, keys, sizeof keys, &guest) == 0);
    CHECK(xbox_InputKeyboardKeys(INPUT_CONTROL_COUNT, keys, sizeof keys, &guest) == 0);

    remove(file);
    if (g_fail) {
        fprintf(stderr, "input_keyboard_layout: %d of %d checks failed\n", g_fail, g_checks);
        return 1;
    }
    printf("input_keyboard_layout: %d checks passed\n", g_checks);
    return 0;
}
