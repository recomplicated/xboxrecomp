/*
 * The settings (nv2a_vk_settings.h) as a menu over the picture: F1, or Back held
 * on a pad (../input/pad_hold.h). While it is
 * open the keyboard, the mouse and the pads are its own. Built
 * with XBOXRECOMP_IMGUI, and drawn where the performance panel is.
 */
#ifndef NV2A_VK_MENU_H
#define NV2A_VK_MENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  nv2a_vk_menu_open(void);
/* The window's thread. */
void nv2a_vk_menu_show(int on);
/* A pad asked for the next of those (pad_hold.h), not F1. */
void nv2a_vk_menu_by_pad(void);
/* A window message; nonzero, it is the menu's. */
int  nv2a_vk_menu_message(unsigned message, uintptr_t w, intptr_t l);
/* While it is open, on the panel's thread (nv2a_vk_panel.h), in its context:
 * before Dear ImGui's new frame, and in it. */
void nv2a_vk_menu_input(void);
void nv2a_vk_menu_draw(void);
/* How it is opened, at the bottom: for a while after the first press on a pad or
 * the keyboard, until it was opened that way once (kept with the settings), and
 * while Back is being held for it. And, for a button pressed on a pad without the
 * focus, that the window has to have it. That thread's too; the first, whether it is up. */
int  nv2a_vk_menu_hint(void);
void nv2a_vk_menu_hint_draw(void);

#ifdef __cplusplus
}
#endif
#endif
