/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_REPORT_H
#define STUNT_REPORT_H

#include <stddef.h>
#include <stdint.h>
#include <unicorn/unicorn.h>

/* Prints the game's state to stdout: the active mode (the main loop's idle
   and key handlers) and each 3D view's camera, zoom, and viewport. Level 2
   adds a once-per-second camera summary. See "Game modes" and "Camera,
   field of view, and stereo" in docs/REVERSE_ENGINEERING.md. */
typedef struct Report Report;

/* Locates the main loop and the view routines in the relocated image,
   which is loaded at the linear guest address image_address, and installs
   the hooks. Returns NULL when a routine is missing or a hook cannot be
   installed. */
Report *report_create(uc_engine *cpu, const uint8_t *image, size_t size,
                      uint32_t image_address, int level);
void report_destroy(Report *report);

/* Guest time in nanoseconds, used to timestamp the report lines. */
void report_set_time(Report *report, uint64_t guest_ns);

#endif
