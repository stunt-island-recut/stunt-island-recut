/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "film-pack.h"

#include <stdio.h>
#include <stdlib.h>

struct FilmPack {
    int count;
    uint8_t bytes[];
};

int film_pack_count(const FilmPack *pack)
{
    return pack->count;
}

uint16_t film_pack_key(const FilmPack *pack, int index)
{
    const uint8_t *p = pack->bytes + 2 + index * 2;
    return p[0] | p[1] << 8;
}

static uint32_t offset(const FilmPack *pack, int index)
{
    const uint8_t *p = pack->bytes + 2 + pack->count * 2 + index * 4;
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

FilmPack *film_pack_open(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    rewind(file);
    FilmPack *pack = NULL;
    if (size >= 12 && size <= 32 * 1024 * 1024)
        pack = malloc(sizeof *pack + (size_t)size);
    int ok = pack && fread(pack->bytes, 1, (size_t)size, file) == (size_t)size;
    fclose(file);
    if (!ok)
        goto invalid;
    int count = pack->count = pack->bytes[0] | pack->bytes[1] << 8;
    /* N keys followed by N+1 offsets, including the end of the last member. */
    if (!count || 6 + 6 * count > size || offset(pack, 0) != (unsigned)(6 + 6 * count))
        goto invalid;
    for (int i = 0; i < count; i++) {
        if ((i && film_pack_key(pack, i) <= film_pack_key(pack, i - 1)) ||
            offset(pack, i) > offset(pack, i + 1) || offset(pack, i) > (size_t)size)
            goto invalid;
    }
    /* Some distributed copies (BRIEFING.ALL) end partway through a cue. */
    if (offset(pack, count) > (size_t)size) {
        fprintf(stderr, "stunt-film: %s truncated, skipping last resource\n", path);
        /* Keep the directory layout intact, mark that member empty. */
        uint8_t *end = pack->bytes + 2 + count * 6;
        for (int i = 0; i < 4; i++)
            end[i] = end[i - 4];
    }
    return pack;

invalid:
    free(pack);
    return NULL;
}

void film_pack_close(FilmPack *pack)
{
    free(pack);
}

const uint8_t *film_pack_get(const FilmPack *pack, uint16_t key, size_t *size)
{
    int lo = 0, hi = pack->count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (film_pack_key(pack, mid) < key)
            lo = mid + 1;
        else
            hi = mid;
    }
    *size = 0;
    if (lo == pack->count || film_pack_key(pack, lo) != key)
        return NULL;
    uint32_t start = offset(pack, lo);
    *size = offset(pack, lo + 1) - start;
    return *size ? pack->bytes + start : NULL;
}
