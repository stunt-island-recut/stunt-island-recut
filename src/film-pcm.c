/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "film-pcm.h"
#include "film-audio.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Portable decoders for MAKEONE and ESS/SMP banks. See formats/smp.txt
 * and the reference decoders and level tables in extract-assets.py. */
static const int8_t delta[16][16] = {
    {0, -7, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 6, 7},
    {0, -10, -8, -6, -5, -3, -2, -1, 0, 1, 2, 3, 5, 6, 8, 10},
    {0, -16, -13, -10, -8, -6, -4, -2, 0, 2, 4, 6, 8, 10, 13, 16},
    {0, -22, -18, -14, -11, -8, -5, -2, 0, 2, 5, 8, 11, 14, 18, 22},
    {0, -29, -24, -19, -14, -10, -6, -3, 0, 3, 6, 10, 14, 19, 24, 29},
    {0, -36, -29, -23, -17, -12, -8, -4, 0, 4, 8, 12, 17, 23, 29, 36},
    {0, -43, -35, -28, -21, -15, -9, -4, 0, 4, 9, 15, 21, 28, 35, 43},
    {0, -51, -41, -33, -25, -18, -11, -5, 0, 5, 11, 17, 24, 32, 41, 50},
    {0, -59, -48, -38, -29, -20, -13, -6, 0, 6, 13, 20, 28, 37, 47, 58},
    {0, -67, -54, -43, -33, -23, -15, -7, 0, 7, 15, 23, 33, 43, 54, 67},
    {0, -76, -62, -49, -37, -26, -17, -8, 0, 8, 17, 26, 37, 49, 62, 76},
    {0, -86, -70, -55, -42, -30, -19, -9, 0, 9, 19, 29, 41, 54, 69, 85},
    {0, -95, -77, -61, -46, -33, -21, -10, 0, 10, 21, 33, 46, 61, 77, 95},
    {0, -106, -86, -68, -52, -37, -23, -11, 0, 11, 23, 36, 51, 67, 85, 105},
    {0, -117, -95, -75, -57, -40, -26, -12, 0, 12, 25, 40, 56, 74, 94, 116},
    {0, -128, -104, -82, -62, -44, -28, -13, 0, 13, 28, 44, 62, 81, 103, 127},
};

static const uint8_t levels3[16][8] = {
    {128, 125, 126, 127, 128, 129, 130, 131},
    {128, 124, 125, 127, 128, 129, 131, 132},
    {128, 123, 125, 126, 128, 130, 131, 133},
    {128, 122, 124, 126, 128, 130, 132, 134},
    {128, 120, 123, 125, 128, 131, 133, 136},
    {128, 118, 121, 125, 128, 131, 135, 138},
    {128, 115, 119, 124, 128, 132, 137, 141},
    {128, 111, 117, 122, 128, 134, 139, 145},
    {128, 106, 113, 121, 128, 135, 143, 150},
    {128, 100, 109, 119, 128, 137, 147, 156},
    {128, 92, 104, 116, 128, 140, 152, 164},
    {128, 81, 97, 112, 128, 144, 159, 175},
    {128, 68, 88, 108, 128, 148, 168, 188},
    {128, 51, 77, 102, 128, 154, 179, 205},
    {128, 29, 62, 95, 128, 161, 194, 227},
    {128, 1, 43, 86, 128, 170, 213, 255},
};

static const uint8_t levels4[16][16] = {
    {128, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135},
    {128, 120, 121, 122, 123, 124, 126, 127, 128, 129, 130, 132, 133, 134, 135, 136},
    {128, 118, 119, 121, 122, 124, 125, 127, 128, 129, 131, 132, 134, 135, 137, 138},
    {128, 116, 117, 119, 121, 123, 124, 126, 128, 130, 132, 133, 135, 137, 139, 140},
    {128, 113, 115, 117, 119, 122, 124, 126, 128, 130, 132, 134, 137, 139, 141, 143},
    {128, 110, 112, 115, 117, 120, 123, 125, 128, 131, 133, 136, 139, 141, 144, 146},
    {128, 106, 109, 112, 115, 118, 122, 125, 128, 131, 134, 138, 141, 144, 147, 150},
    {128, 101, 105, 109, 113, 116, 120, 124, 128, 132, 136, 140, 143, 147, 151, 155},
    {128, 95, 100, 105, 109, 114, 119, 123, 128, 133, 137, 142, 147, 151, 156, 161},
    {128, 88, 94, 100, 105, 111, 117, 122, 128, 134, 139, 145, 151, 156, 162, 168},
    {128, 80, 87, 93, 100, 107, 114, 121, 128, 135, 142, 149, 156, 163, 169, 176},
    {128, 69, 78, 86, 94, 103, 111, 120, 128, 136, 145, 153, 162, 170, 178, 187},
    {128, 57, 67, 77, 87, 98, 108, 118, 128, 138, 148, 158, 169, 179, 189, 199},
    {128, 42, 54, 66, 79, 91, 103, 116, 128, 140, 153, 165, 177, 190, 202, 214},
    {128, 23, 38, 53, 68, 83, 98, 113, 128, 143, 158, 173, 188, 203, 218, 233},
    {128, 1, 19, 37, 55, 74, 92, 110, 128, 146, 164, 182, 201, 219, 237, 255},
};

typedef struct {
    uint8_t *pcm;
    size_t used, cap;
} Samples;

static bool adpcm(const uint8_t *data, size_t size, Samples *out)
{
    uint8_t predictor = 128;
    int row = 0;
    for (size_t i = 1; i < size; i++) {
        unsigned b = data[i];
        if (b < 16) {
            if (!b && (i + 1 == size || data[i + 1] < 16))
                break;
            row = b;
            continue;
        }
        if (out->cap - out->used < 2)
            return false;
        predictor += delta[row][b >> 4];
        out->pcm[out->used++] = predictor;
        while (!(b & 15)) {
            if (++i == size || !(b = data[i]))
                return true;
            row = b >> 4;
        }
        predictor += delta[row][b & 15];
        out->pcm[out->used++] = predictor;
    }
    return true;
}

/* Return the byte following the terminating code, or zero on error. */
static size_t grain(const uint8_t *data, size_t size, size_t pos, int bits, Samples *out)
{
    while (pos < size) {
        if (!bits) {
            uint8_t sample = data[pos++];
            if (!sample)
                return pos;
            if (out->used == out->cap)
                return 0;
            out->pcm[out->used++] = sample;
            continue;
        }
        int row = data[pos] & 15;
        const uint8_t *levels = bits == 3 ? levels3[row] : levels4[row];
        unsigned word = data[pos++] >> 4;
        int available = 4;
        for (int n = bits == 3 ? 20 : 19; n; n--) {
            if (available < bits) {
                if (pos == size)
                    return 0;
                word |= (unsigned)data[pos++] << available;
                available += 8;
            }
            unsigned code = word & ((1u << bits) - 1);
            if (!code)
                return pos;
            if (out->used == out->cap)
                return 0;
            out->pcm[out->used++] = levels[code];
            word >>= bits;
            available -= bits;
        }
    }
    return 0;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool granular(const uint8_t *data, size_t size, Samples *out)
{
    /* Offsets are relative to the byte after the type. Play entry 0. */
    if (size < 8 || !le32(data) || le32(data) > (size - 4) / 4)
        return false;
    size_t pos = le32(data + 4);
    while (pos < size) {
        static const int lengths[] = {1, 2, 4, 5, 5, 0, 2, 1};
        const uint8_t *cmd = data + pos;
        int op = cmd[0] & 7;
        size_t length = lengths[op];
        if (!length || length > size - pos)
            return false;
        if (op == 1) {
            size_t n = 4096 - ((cmd[0] >> 4) * 256 + cmd[1]);
            if (n > out->cap - out->used)
                return false;
            memset(out->pcm + out->used, 128, n);
            out->used += n;
        } else if (op >= 2 && op <= 4) {
            int bits = (cmd[0] >> 4) & 7;
            if (bits != 0 && bits != 3 && bits != 4)
                return false;
            int stride = bits == 3 ? 8 : bits == 4 ? 10 : 20;
            size_t start = (le32(cmd) >> 8) & 0x7ffff;
            int rounds = op == 2 ? 1 : 32 - (cmd[3] >> 3);
            int flags = op == 2 ? 0 : cmd[4];
            int group = (flags >> 5) + 1;
            int carry = 0;
            for (int r = 0; r < rounds; r++) {
                carry += flags & 3;
                int count = op == 2 ? 1 : 8 - ((flags >> 2) & 7) + carry / 4;
                carry %= 4;
                size_t end = start;
                for (int i = 0; i < count; i++) {
                    size_t at = op == 3 ? start + (i % group) * stride : end;
                    end = grain(data, size, at, bits, out);
                    if (!end)
                        return false;
                }
                start = end;
            }
        }
        if (cmd[0] & 8)
            return true;
        pos += length;
    }
    return false;
}

uint8_t *film_pcm(const uint8_t *data, size_t size, size_t *length)
{
    *length = 0;
    if (size < 2 || data[0] > 2)
        return NULL;
    /* Bound expansion even for cyclic or damaged grain lists. */
    size_t cap = (size_t)(FILM_AUDIO_RATE * 60);
    if (data[0] == 0 && size - 1 > cap)
        return NULL;
    Samples out = {.pcm = malloc(cap), .cap = cap};
    if (!out.pcm)
        return NULL;
    bool ok = true;
    if (data[0] == 0) {
        out.used = size - 1;
        memcpy(out.pcm, data + 1, out.used);
    } else if (data[0] == 1) {
        ok = granular(data + 1, size - 1, &out);
    } else {
        ok = adpcm(data, size, &out);
    }
    if (!ok || !out.used) {
        free(out.pcm);
        return NULL;
    }
    *length = out.used;
    uint8_t *trimmed = realloc(out.pcm, out.used);
    return trimmed ? trimmed : out.pcm;
}
