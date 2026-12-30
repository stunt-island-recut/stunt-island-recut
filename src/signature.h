/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_SIGNATURE_H
#define STUNT_SIGNATURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Byte signatures for locating routines across game releases; ANY matches
   any byte. */
typedef struct {
    const short *bytes;
    size_t count;
} Signature;

#define SIGNATURE(...) { (const short[]){ __VA_ARGS__ }, \
                         sizeof((const short[]){ __VA_ARGS__ }) / sizeof(short) }
#define ANY -1

bool signature_matches(const uint8_t *image, size_t size, size_t offset,
                       const Signature *signature);

/* Succeeds only when the signature occurs exactly once. */
bool signature_find_unique(const uint8_t *image, size_t size, const Signature *signature,
                           size_t *found);

#endif
