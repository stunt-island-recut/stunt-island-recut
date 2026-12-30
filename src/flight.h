/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_FLIGHT_H
#define STUNT_FLIGHT_H

#include <stdint.h>
#include <unicorn/unicorn.h>

typedef struct {
    int32_t roll_fraction;
    int32_t pitch_fraction;
    uc_err error;
} FlightPhysics;

/* Installs hooks and patches the image before it is copied into guest memory.
   UC_ERR_ARG indicates that the original instruction sequences did not match. */
uc_err flight_patch(uc_engine *cpu, uint8_t *image, size_t size,
                    uint32_t image_address, FlightPhysics *physics);

#endif
