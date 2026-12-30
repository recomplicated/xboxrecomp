/*
 * The settings (nv2a_vk_settings.h) as a menu over the picture: Esc, or Back held
 * on a pad (../input/pad_hold.h). F1 opens the other one, the developer options
 * (the Glitches, DSP, Rumble and Frames tabs), none of which is saved. While the
 * settings are open the keyboard, the mouse and the pads are theirs; the other has
 * the mouse only, so that the game can be played beside it. Built
 * with XBOXRECOMP_IMGUI, and drawn where the performance panel is.
 */
#ifndef NV2A_VK_MENU_H
#define NV2A_VK_MENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { NV2A_VK_MENU_SETTINGS = 1, NV2A_VK_MENU_DEBUG = 2 };

/* Which is open; 0: none. */
int  nv2a_vk_menu_open(void);
/* The window's thread. One of those, or 0 to shut it. */
void nv2a_vk_menu_show(int which);
/* A pad asked for the next of those (pad_hold.h), not Esc. */
void nv2a_vk_menu_by_pad(void);
/* A window message; nonzero, it is the menu's. */
int  nv2a_vk_menu_message(unsigned message, uintptr_t w, intptr_t l);
/* While it is open, on the panel's thread (nv2a_vk_panel.h), in its context:
 * before Dear ImGui's new frame (`rows`: Nv2aVkPanel's), and in it. */
void nv2a_vk_menu_input(float rows);
void nv2a_vk_menu_draw(void);
/* How many pixels the settings take at the left, once drawn; 0: they are shut. */
float nv2a_vk_menu_side(void);
/* How it is opened, at the bottom: for a while after the first press on a pad or
 * the keyboard, until it was opened that way once (kept with the settings), and
 * while Back is being held for it. And, for a button pressed on a pad without the
 * focus, that the window has to have it. That thread's too; the first, whether it is up. */
int  nv2a_vk_menu_hint(void);
void nv2a_vk_menu_hint_draw(void);
/* On Android, with frame capture on and no menu: a touch anywhere captures, so that it
 * can be done while driving. _touch: a finger went down; 1 if it was for this. The other
 * two: whether the note about it is up, at the top, and drawing it. */
int  nv2a_vk_capture_touch(void);
int  nv2a_vk_capture_hint(void);
void nv2a_vk_capture_hint_draw(void);

#ifdef __cplusplus
}
#endif
#endif
