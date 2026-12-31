/*
 * A pad's Back and Start pressed together open and close the host's menu;
 * each alone is the title's. The title polls the pad's state, so the first of
 * the two reads as released until it is known which it is:
 *
 *   the other one joins it, soon or late -> the menu is asked for, once; the
 *                                title gets neither until both are released
 *   released within XBOX_PAD_MENU_WAIT_MS -> the title gets a press of
 *                                XBOX_PAD_MENU_TAP_MS
 *   held longer               -> the title gets it as it is
 *   the menu cannot be shown  -> the title gets both as they are
 *
 * Without a handler (no menu in this program) nothing is held back.
 * RECOMP_PAD_MENU=0 turns this off.
 */
#ifndef PAD_MENU_H
#define PAD_MENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_PAD_MENU_WAIT_MS 80    /* two thumbs are not down at once */
#define XBOX_PAD_MENU_TAP_MS  100   /* two frames of a title at 20 fps */

/* Who opens or closes the menu; called on the thread that polls the pad.
 * Returns 0 when it cannot now. NULL: no menu. */
void xbox_PadMenuHandler(int (*menu)(void));
/* 0: turned off. */
int  xbox_PadMenuOn(void);

/* The input backends: the buttons (XBOX_GAMEPAD_*) the title gets for the
 * ones the pad on this port reports at this time. */
uint16_t xbox_PadMenuApply(unsigned port, uint16_t buttons, uint64_t now_ms);
/* The pad on this port is gone. */
void xbox_PadMenuReset(unsigned port);

#ifdef __cplusplus
}
#endif
#endif
