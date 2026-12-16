/*
 * Who has the focus (input_focus.h).
 */
#include "input_focus.h"

#if defined(_WIN32)
#include <windows.h>

static void *volatile s_window;

void xbox_InputFocusWindow(void *window) { s_window = window; }

int xbox_InputForeground(void)
{
    HWND front = GetForegroundWindow();
    DWORD pid = 0;

    if (front)
        GetWindowThreadProcessId(front, &pid);
    return pid == GetCurrentProcessId();
}

int xbox_InputFocused(void) { return !s_window || xbox_InputForeground(); }
#else
void xbox_InputFocusWindow(void *window) { (void)window; }
int  xbox_InputFocused(void) { return 1; }
#endif
