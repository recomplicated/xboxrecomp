/*
 * Whose the host's input is: the title and its menu get the keyboard, the
 * mouse and the pads only while the title's window has the focus. Windows
 * gives a program the pads (XInput) and raw input without it, so whoever reads
 * those asks here; SDL already withholds its pads.
 */
#ifndef INPUT_FOCUS_H
#define INPUT_FOCUS_H

#ifdef __cplusplus
extern "C" {
#endif

/* The host's window (an HWND; NULL: closed). Until there is one there is nothing
 * to have the focus, and input is the title's. */
void xbox_InputFocusWindow(void *window);
/* Any thread. */
int  xbox_InputFocused(void);
#if defined(_WIN32)
/* Whether a window of this program is in front, the host's or not. */
int  xbox_InputForeground(void);
#endif

#ifdef __cplusplus
}
#endif
#endif
