/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_CONTROLS_H
#define STUNT_CONTROLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    /* Port 201h pulse lengths, in port reads, that the host reports. */
    CONTROLS_AXIS_MIN = 100,
    CONTROLS_AXIS_CENTER = 400,
    CONTROLS_AXIS_MAX = 700,
    /* The game's engine power scale. */
    CONTROLS_THROTTLE_MAX = 0xfff,
    /* X, Y, and throttle calibration words, as loaded from GAME.VAR. */
    CONTROLS_CALIBRATION_BYTES = 16
};

typedef struct {
    bool active;
    /* Linear guest address of the joystick calibration table. */
    uint32_t calibration;
    /* Input selector, sampled X/Y/power/buttons and axis mask, engine power. */
    uint32_t device, samples, power;
} Controls;

/* Install the timer sampler independently of the startup device, use fixed
   calibration and route joystick B X to rudder. Require all signatures. */
bool controls_patch(uint8_t *image, size_t size, Controls *controls);

/* The calibration table that matches the pulse lengths the host reports. */
void controls_calibration(uint8_t table[CONTROLS_CALIBRATION_BYTES]);

#endif
