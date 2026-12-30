/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "mz.h"

#include <string.h>

typedef struct {
    const uint8_t *next;
    const uint8_t *end;
    unsigned bits;
    unsigned remaining;
    bool exhausted;
} LzStream;

static unsigned read_word(const uint8_t *data)
{
    return data[0] | ((unsigned)data[1] << 8);
}

const char *mz_load(const uint8_t *file, size_t size, uint16_t load_segment,
                    uint8_t *image, size_t capacity, MzEntry *entry)
{
    if (size < 28 || memcmp(file, "MZ", 2) != 0)
        return "Expected an MZ executable";
    unsigned pages = read_word(file + 4), tail = read_word(file + 2);
    if (!pages || tail >= 512)
        return "Invalid MZ file size";
    size_t end = (size_t)(pages - 1) * 512 + (tail ? tail : 512);
    size_t header = (size_t)read_word(file + 8) * 16;
    size_t table = read_word(file + 24), count = read_word(file + 6);
    if (end > size || header < 28 || header > end ||
        table > header || count > (header - table) / 4 ||
        (count && table < 28))
        return "Invalid MZ header or relocation table";

    size_t length = end - header;
    unsigned cs = read_word(file + 22), ip = read_word(file + 20);
    unsigned ss = read_word(file + 14), sp = read_word(file + 16);
    /* DOS zero-fills the last partial image paragraph and extra memory. */
    size_t allocation = (length + 15) / 16 * 16
                        + (size_t)read_word(file + 10) * 16;
    if (allocation > capacity || load_segment < 0x10 ||
        cs + load_segment > UINT16_MAX || ss + load_segment > UINT16_MAX ||
        (size_t)cs * 16 + ip >= length || (size_t)ss * 16 + sp > allocation)
        return "Invalid or oversized MZ load image";
    memcpy(image, file + header, length);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *record = file + table + i * 4;
        size_t offset = (size_t)read_word(record + 2) * 16 + read_word(record);
        if (offset >= length || length - offset < 2)
            return "Invalid MZ relocation target";
        unsigned value = read_word(image + offset) + load_segment;
        image[offset] = (uint8_t)value;
        image[offset + 1] = (uint8_t)(value >> 8);
    }
    *entry = (MzEntry){ .cs = cs + load_segment, .ip = ip,
                        .ss = ss + load_segment, .sp = sp,
                        .psp = load_segment - 0x10,
                        .image_size = length, .relocations = count };
    return NULL;
}

static unsigned read_byte(LzStream *stream)
{
    if (stream->next == stream->end) {
        stream->exhausted = true;
        return 0;
    }
    return *stream->next++;
}

static unsigned read_stream_word(LzStream *stream)
{
    unsigned low = read_byte(stream);
    return low | (read_byte(stream) << 8);
}

static unsigned read_bit(LzStream *stream)
{
    unsigned bit = stream->bits & 1;
    stream->bits >>= 1;
    if (--stream->remaining == 0) {
        stream->bits = read_stream_word(stream);
        stream->remaining = 16;
    }
    return bit;
}

static bool decompress(LzStream *stream, uint8_t *image, size_t capacity,
                       size_t *size)
{
    size_t written = 0;
    stream->bits = read_stream_word(stream);
    stream->remaining = 16;

    while (!stream->exhausted) {
        if (read_bit(stream)) {
            if (written == capacity)
                return false;
            image[written++] = read_byte(stream);
            continue;
        }

        unsigned length, distance;
        if (read_bit(stream)) {
            unsigned low = read_byte(stream);
            unsigned high = read_byte(stream);
            distance = 8192 - ((high >> 3) * 256 + low);
            length = (high & 7) + 2;
            if (length == 2) {
                unsigned marker = read_byte(stream);
                if (stream->exhausted)
                    return false;
                if (marker == 0) {
                    *size = written;
                    return true;
                }
                if (marker == 1)
                    continue;
                length = marker + 1;
            }
        } else {
            unsigned high_bit = read_bit(stream);
            length = 2 + 2 * high_bit + read_bit(stream);
            distance = 256 - read_byte(stream);
        }

        if (stream->exhausted || distance > written || length > capacity - written)
            return false;
        for (unsigned index = 0; index < length; ++index) {
            image[written] = image[written - distance];
            ++written;
        }
    }
    return false;
}

static bool relocate(LzStream *stream, uint8_t *image, size_t size,
                     uint16_t load_segment, size_t *count)
{
    size_t offset = 0;
    *count = 0;
    while (!stream->exhausted) {
        unsigned distance = read_byte(stream);
        if (distance == 0) {
            distance = read_stream_word(stream);
            if (stream->exhausted)
                return false;
            if (distance == 1)
                return true;
            if (distance == 0) {
                if (0xfff0 > size - offset)
                    return false;
                offset += 0xfff0;
                continue;
            }
        }
        if (distance > size - offset || size - offset - distance < 2)
            return false;
        offset += distance;
        unsigned segment = read_word(image + offset) + load_segment;
        image[offset] = (uint8_t)segment;
        image[offset + 1] = (uint8_t)(segment >> 8);
        ++*count;
    }
    return false;
}

const char *mz_load_lz91(const uint8_t *file, size_t size, uint16_t load_segment,
                         uint8_t *image, size_t capacity, MzEntry *entry)
{
    if (size < 32 || memcmp(file, "MZ", 2) != 0 ||
        memcmp(file + 28, "LZ91", 4) != 0)
        return "Expected an LZEXE 0.91 MZ executable";

    unsigned pages = read_word(file + 4);
    unsigned final_page = read_word(file + 2);
    if (pages == 0 || final_page >= 512)
        return "Invalid MZ file size";
    size_t mz_size = (size_t)(pages - 1) * 512 + (final_page ? final_page : 512);
    size_t header = (size_t)read_word(file + 8) * 16;
    size_t stub = header + (size_t)read_word(file + 22) * 16;

    /* The 0.91 stub reads relocation deltas from CS:0158. */
    const size_t relocations_offset = 0x158;
    if (mz_size > size || header < 32 || stub + relocations_offset >= mz_size ||
        read_word(file + 20) != 0x000e)
        return "Invalid or unsupported LZEXE 0.91 stub";

    size_t compressed = (size_t)read_word(file + stub + 8) * 16;
    if (compressed == 0 || compressed > stub - header)
        return "Invalid LZEXE compressed image offset";

    MzEntry state = {0};
    LzStream data = { .next = file + stub - compressed, .end = file + stub };
    if (!decompress(&data, image, capacity, &state.image_size))
        return "Invalid or oversized LZEXE compressed image";

    unsigned cs = read_word(file + stub + 2);
    unsigned ss = read_word(file + stub + 6);
    state.ip = (uint16_t)read_word(file + stub);
    state.sp = (uint16_t)read_word(file + stub + 4);
    if (load_segment < 0x10 || cs + load_segment > UINT16_MAX ||
        ss + load_segment > UINT16_MAX ||
        (size_t)cs * 16 + state.ip >= state.image_size)
        return "Invalid MZ entry or load segment";

    LzStream relocations = { .next = file + stub + relocations_offset,
                             .end = file + mz_size };
    if (!relocate(&relocations, image, state.image_size, load_segment,
                  &state.relocations))
        return "Invalid LZEXE relocation table";

    state.cs = (uint16_t)(cs + load_segment);
    state.ss = (uint16_t)(ss + load_segment);
    state.psp = (uint16_t)(load_segment - 0x10);
    *entry = state;
    return NULL;
}
