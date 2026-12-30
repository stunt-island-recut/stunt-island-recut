/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_MZ_H
#define STUNT_MZ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t cs, ip, ss, sp, psp;
    size_t image_size, relocations;
} MzEntry;

/* The output image starts at offset zero and is relocated to load_segment. */
const char *mz_load(const uint8_t *file, size_t size, uint16_t load_segment,
                    uint8_t *image, size_t capacity, MzEntry *entry);

const char *mz_load_lz91(const uint8_t *file, size_t size, uint16_t load_segment,
                         uint8_t *image, size_t capacity, MzEntry *entry);

#endif
