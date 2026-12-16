/*
 * Who gets a pad when the host's menu opens or closes over the title: the
 * menu while it is open, else the title. What is held at the change belongs
 * to the old one, so the new one does not get a button until it has been
 * released, nor a stick until it has been let go.
 */
#ifndef PAD_GATE_H
#define PAD_GATE_H

#include <stdint.h>
#include "xinput_xbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What is held back; zero: nothing. */
typedef struct {
    uint16_t buttons;
    uint8_t  analog;        /* a bit per bAnalogButtons */
    uint8_t  sticks;        /* 1 the left, 2 the right */
} XboxPadGate;

/* Shut, the pad reads as untouched, and what is held is held back from then
 * on; not shut, all but that passes. */
void xbox_PadGate(XboxPadGate *g, XBOX_GAMEPAD *pad, int shut);

#ifdef __cplusplus
}
#endif
#endif
