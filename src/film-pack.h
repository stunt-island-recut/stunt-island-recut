/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_FILM_PACK_H
#define STUNT_FILM_PACK_H

#include <stddef.h>
#include <stdint.h>

/* MAKEONE's sorted resource directory. Member pointers borrow the pack. */
typedef struct FilmPack FilmPack;
FilmPack *film_pack_open(const char *path);
void film_pack_close(FilmPack *pack);
int film_pack_count(const FilmPack *pack);
uint16_t film_pack_key(const FilmPack *pack, int index);
const uint8_t *film_pack_get(const FilmPack *pack, uint16_t key, size_t *size);

#endif
