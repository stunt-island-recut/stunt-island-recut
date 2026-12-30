/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_WIDE_H
#define STUNT_WIDE_H

#include "hires.h"
#include "render.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <unicorn/unicorn.h>

/* The widest strip the game's frustum factors allow beside a 320-pixel
   view centered at x = 160: the factors hold at most 255 pixels from the
   center. */
enum { WIDE_MAX_SIDE = 95 };

/* Fills the pillarbox beside full-width 3D views by running the game's own
   sky and scene drawing once more for each side, with the projection
   center moved, on a snapshot of guest memory. See "Widescreen side
   passes" in docs/REVERSE_ENGINEERING.md. */
typedef struct Wide Wide;

/* Recovers from a divide fault during a side pass. Returns true and sets
   *resume when the pass can continue at the guest's fault handler. */
typedef bool (*WideFault)(void *user, uc_engine *cpu, uint64_t *resume);

/* Runs on the real guest while a pass is paused. The CPU is the guest that
   stopped at the camera setup, not the pass snapshot. */
typedef uc_err (*WideLive)(void *user, uc_engine *cpu, uint64_t resume);

/* Locates the view routine in the relocated image, which is loaded at the
   linear guest address image_address, and installs its hook. With hires,
   the strips are drawn at its scale. */
Wide *wide_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t image_address,
                  const Render *render, Hires *hires);
void wide_destroy(Wide *wide);

/* Sets the strip width on each side, 0 to WIDE_MAX_SIDE. 0 disables the
   side passes. */
void wide_set_side(Wide *wide, int side);
int wide_side(const Wide *wide);

/* True while a side pass runs. Hooks that react to guest time or draw
   calls must ignore that guest code. */
bool wide_in_pass(const Wide *wide);

/* True while wide_run has swapped the real guest in. The camera-setup hook
   stops there so the interrupt service does not continue into the view. */
bool wide_in_live(const Wide *wide);

/* Interrupts are enabled on the real guest parked behind the pass. */
bool wide_live_if(const Wide *wide);

/* Asks the pass loop to swap in the real guest and call its live callback. */
void wide_request_service(Wide *wide, uint64_t resume);

/* True once the live interrupt handler returns to the parked view. */
bool wide_live_returned(const Wide *wide);

/* Discards a snapshot when an interrupt stops the guest at the same time. */
void wide_cancel_pending(Wide *wide);

/* True when the view hook stopped emulation to run the side passes. */
bool wide_pending(const Wide *wide);

/* Runs the side passes, restores the guest, and sets *resume to the
   address where the stopped view continues. */
uc_err wide_run(Wide *wide, uc_engine *cpu, WideFault fault, WideLive live, void *user,
              uint64_t *resume);

/* Call on the flip's final ret: the strips drawn since the previous flip
   belong to the frame now in VGA memory. Returns true when the strips
   changed. */
bool wide_flip_done(Wide *wide);

/* Builds the displayed frame: center, the 320x200 frame at the strips'
   scale, in the middle and the strips beside it, color 0 where no strip
   was drawn. out holds (320 + 2 * side) x 200 pixels times the scale
   squared for the current side. */
void wide_compose(const Wide *wide, const uint8_t *center, uint8_t *out);

/* Forgets all strips, for example after a quickload. */
void wide_reset(Wide *wide);

#endif
