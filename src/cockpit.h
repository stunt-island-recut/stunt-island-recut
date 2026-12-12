/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */

#ifndef STUNT_COCKPIT_H
#define STUNT_COCKPIT_H

#include <stdbool.h>
#include <stdint.h>

/* Identify the padded rim of FASTSPR 43 on the finished frame. This
   follows panel toggles and restored saves without tracking script state.
   Supply either scaled VGA indices or the HUD's index-plus-one pixels. */
bool cockpit_light(const uint8_t *vga, int scale, const uint16_t *hud);

/* Distance from either edge starts at one. Zero is transparent,
   240..255 are the guest's current cockpit scheme. */
uint8_t cockpit_light_pixel(int distance, int y);

#endif
