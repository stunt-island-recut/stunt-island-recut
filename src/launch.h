/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_LAUNCH_H
#define STUNT_LAUNCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <unicorn/unicorn.h>

/* Implements --set: starts a take of a scene file right after startup.
   The intro is skipped, the contest question is answered as free play,
   and the game then runs the set designer's own path to a take. That path
   reloads the scene from SETS\TEMP.$$$, which the DOS layer serves from
   the chosen file. See "Starting a take from the command line" in
   docs/REVERSE_ENGINEERING.md. */
typedef struct Launch Launch;

/* Locates the routines in the relocated image, which is loaded at the
   linear guest address image_address, and installs the hooks. Returns
   NULL when a routine is missing or a hook cannot be installed. */
Launch *launch_create(uc_engine *cpu, const uint8_t *image, size_t size,
                      uint32_t image_address);
void launch_destroy(Launch *launch);

/* True when a hook stopped emulation for launch_run. */
bool launch_pending(const Launch *launch);

/* Drops a pending step when the run loop handles an interrupt first. The
   hook fires again when the guest comes back to it. */
void launch_cancel_pending(Launch *launch);

/* Performs the pending step outside emulation and sets where to resume. */
uc_err launch_run(Launch *launch, uc_engine *cpu, uint64_t *resume);

/* Checks that a file has the layout of a .SET scene: the header, the
   event slots it counts, and whole props. */
bool launch_valid_set(const uint8_t *data, size_t size);

/* Disables events with a non-success Finish action in a validated .SET. */
void launch_disable_failures(uint8_t *data);

#endif
