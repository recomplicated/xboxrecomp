/* input_focus.c: with no window input is the title's; with one, as it is in front. */
#include "input_focus.h"
#include <stdio.h>
#include <windows.h>

int main(void)
{
    int fail = !xbox_InputFocused();
    HWND w = CreateWindowExA(WS_EX_NOACTIVATE, "STATIC", "", WS_POPUP, 0, 0, 1, 1, NULL, NULL,
                             NULL, NULL);

    /* Never shown, so never in front. */
    fail |= !w || xbox_InputForeground();
    xbox_InputFocusWindow(w);
    fail |= xbox_InputFocused();
    xbox_InputFocusWindow(NULL);
    fail |= !xbox_InputFocused();
    puts(fail ? "failed" : "input_focus_window: ok");
    return fail;
}
