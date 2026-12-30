/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_WEBXR_H
#define STUNT_WEBXR_H

#include "vr.h"

/* Only film playback offers an immersive session. The model viewer
 * shares its window and frame scheduler. */
void webxr_enable(int enabled);
void webxr_next_frame(void);
Vr *webxr_current(void);
int webxr_views(VrEye eyes[2]);

#endif
