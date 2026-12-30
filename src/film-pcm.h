/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_FILM_PCM_H
#define STUNT_FILM_PCM_H
#include <stddef.h>
#include <stdint.h>

/* Decode one type 0, 1 or 2 resource into caller-owned unsigned mono PCM. */
uint8_t *film_pcm(const uint8_t *data, size_t size, size_t *length);

#endif
