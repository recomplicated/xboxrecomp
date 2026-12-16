/*
 * A pad's Back button held opens the host's menu; a short press is the
 * title's. The title polls the pad's state, so Back reads as released until
 * it is known which it is:
 *
 *   released before the limit -> the title gets a press of XBOX_PAD_HOLD_TAP_MS
 *   held to the limit         -> the menu is asked for, once; the title never
 *                                sees this press
 *   Start pressed meanwhile, or the menu cannot be shown
 *                             -> the title gets Back as it is, until released
 *
 * Without a handler (no menu in this program) Back is never held back.
 * RECOMP_PAD_MENU_MS sets the limit (default 750; 0 turns this off).
 */
#ifndef PAD_HOLD_H
#define PAD_HOLD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XBOX_PAD_HOLD_MS     750
#define XBOX_PAD_HOLD_TAP_MS 100    /* two frames of a title at 20 fps */

/* Who opens or closes the menu; called on the thread that polls the pad.
 * Returns 0 when it cannot now (the window has no focus). NULL: no menu. */
void xbox_PadHoldHandler(int (*menu)(void));

/* The input backends: the buttons (XBOX_GAMEPAD_*) the title gets for the
 * ones the pad on this port reports at this time. */
uint16_t xbox_PadHoldApply(unsigned port, uint16_t buttons, uint64_t now_ms);
/* The pad on this port is gone. */
void xbox_PadHoldReset(unsigned port);

/* For what the host shows of it, on any thread: the limit (0: turned off), and
 * how far a press that may be the menu's is, 1 to 1000 from a third of the limit
 * on, past most short presses; else 0. */
unsigned xbox_PadHoldMs(void);
unsigned xbox_PadHoldProgress(uint64_t now_ms);

#ifdef __cplusplus
}
#endif
#endif
