/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_COCKPIT_H
#define STUNT_COCKPIT_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    COCKPIT_NONE, COCKPIT_LIGHT, COCKPIT_JET, COCKPIT_AIRLINER,
    COCKPIT_BIPLANE, COCKPIT_FIGHTER
} Cockpit;

/* The airliner script reserves eight columns for the windshield post.
   The world resumes beyond the post at the original projection. */
static inline bool cockpit_airliner_view(int left, int top, int right, int bottom)
{
    return left == 0 && top == 6 && right == 311 && bottom == 131;
}

Cockpit cockpit_view(int left, int top, int right, int bottom);

/* Distance from either edge starts at one. Zero is transparent,
   240..255 are the guest's current cockpit scheme. */
uint8_t cockpit_pixel(Cockpit panel, bool right, int distance, int y);

#endif
