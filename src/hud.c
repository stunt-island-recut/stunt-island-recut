/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "hud.h"
#include "signature.h"

#include <stdlib.h>
#include <string.h>

static uint16_t word(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

static uint16_t reg(uc_engine *cpu, int id)
{
    uint32_t v = 0;
    uc_reg_read(cpu, id, &v);
    return v;
}

static void dot(Hud *h, int x, int y, uint8_t color)
{
    if ((unsigned)x < STUNT_WIDTH && (unsigned)y < STUNT_HEIGHT)
        h->layer.pixels[y * STUNT_WIDTH + x] = color + 1;
}

/* The driver orders the endpoints by X and rounds ties toward the
   starting point. DI carries the color until the driver's xchg di,ax. */
static void line(Hud *h, int x, int y, int x1, int y1, uint8_t color)
{
    if (x >= x1) {
        int tx = x, ty = y;
        x = x1;
        y = y1;
        x1 = tx;
        y1 = ty;
    }
    int dx = x1 - x, dy = abs(y1 - y), step = y1 < y ? -1 : 1;
    int major = SDL_max(dx, dy), minor = SDL_min(dx, dy);
    for (int i = 0, error = major; i <= major; ++i) {
        dot(h, x, y, color);
        error -= 2 * minor;
        if (dx >= dy || error < 0)
            ++x;
        if (dy > dx || error < 0)
            y += step;
        if (error < 0)
            error += 2 * major;
    }
}

static void text(Hud *h, uc_engine *cpu, uint32_t ds, uint16_t si, int x, int y, uint16_t ink)
{
    uint8_t shades[7] = {0};
    if (ink >> 8)
        uc_mem_read(cpu, ds + h->shades, shades, sizeof shades);
    for (int n = 0; n < STUNT_WIDTH && x < STUNT_WIDTH; ++n) {
        uint8_t c, rows[9] = {0}, width;
        if (uc_mem_read(cpu, ds + si++, &c, 1) || !c ||
            uc_mem_read(cpu, ds + h->glyphs + 8 * c, rows, 8) ||
            uc_mem_read(cpu, ds + h->widths + c, &width, 1))
            break;
        for (int j = 0; j < 9; ++j) {
            unsigned prev = (ink >> 8) && j ? rows[j - 1] : 0;
            for (int k = 0; k < 8; ++k) {
                unsigned bit = 128 >> k;
                if (!((rows[j] | prev) & bit))
                    continue;
                uint8_t color = ink;
                if (ink >> 8)
                    color = prev & bit ? (rows[j] & bit ? shades[0] : shades[4]) : shades[6];
                dot(h, x + k, y + j, color);
            }
        }
        x += width;
    }
}

static int bound(uc_engine *cpu, uint32_t ds, uint16_t offset)
{
    uint8_t p[2] = {0};
    uc_mem_read(cpu, ds + offset, p, 2);
    return (int16_t)word(p);
}

/* FASTSPR stores either an opaque rectangle or a sequence of runs
   per scanline. A zero-length run ends the row, not a black pixel. */
static void sprite(Hud *h, uc_engine *cpu, uint32_t ds, uint32_t es, int x, int y)
{
    uint8_t header[8], data[STUNT_WIDTH];
    if (uc_mem_read(cpu, es, header, sizeof header))
        return;
    int w = word(header + 2), height = word(header + 4);
    if (!w || w > STUNT_WIDTH || height > STUNT_HEIGHT)
        return;
    uint32_t pos = es + 8;
    if (!word(header + 6)) {
        int left = bound(cpu, ds, h->map.left), right = bound(cpu, ds, h->map.right);
        int top = bound(cpu, ds, h->map.top), bottom = bound(cpu, ds, h->map.bottom);
        for (int j = 0; j < height; ++j, pos += w) {
            if (y + j < top || y + j > bottom)
                continue;
            if (uc_mem_read(cpu, pos, data, w))
                return;
            for (int i = SDL_max(0, left - x); i < w && x + i <= right; ++i)
                dot(h, x + i, y + j, data[i]);
        }
    } else {
        for (int j = 0; j < height; ++j) {
            for (;;) {
                uint8_t run[3];
                if (pos - es > 65533 || uc_mem_read(cpu, pos, run, sizeof run))
                    return;
                ++pos;
                if (!run[0])
                    break;
                int start = word(run + 1);
                if (uc_mem_read(cpu, pos + 2, data, run[0]))
                    return;
                for (int i = 0; i < run[0]; ++i)
                    dot(h, x + start + i, y + j, data[i]);
                pos += 2 + run[0];
            }
        }
    }
}

static void fill(Hud *h, uc_engine *cpu, uint32_t ds, uint16_t si, uint8_t color)
{
    int left = SDL_max(0, bound(cpu, ds, h->map.left));
    int right = SDL_min(STUNT_WIDTH - 1, bound(cpu, ds, h->map.right));
    for (int count = 0; si && count < STUNT_HEIGHT; ++count) {
        uint8_t header[6], spans[STUNT_HEIGHT * 4];
        if (uc_mem_read(cpu, ds + si + 4, header, 6))
            return;
        int y = word(header), end = word(header + 2);
        if (y <= end) {
            if (end >= STUNT_HEIGHT || uc_mem_read(cpu, ds + si + 10, spans, 4 * (end - y + 1)))
                return;
            for (int i = 0; y <= end; ++y, i += 4) {
                int a = (int16_t)word(spans + i), b = (int16_t)word(spans + i + 2);
                for (int x = SDL_max(a, left); x <= SDL_min(b, right); ++x)
                    dot(h, x, y, color);
            }
        }
        si = word(header + 4);
    }
}

static void draw(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)size;
    Hud *h = user;
    if (!h->active)
        return;
    int x = (int16_t)reg(cpu, UC_X86_REG_AX), y = (int16_t)reg(cpu, UC_X86_REG_BX);
    uint16_t cx = reg(cpu, UC_X86_REG_CX);
    uint32_t ds = reg(cpu, UC_X86_REG_DS) * 16u;
    if (address == h->text)
        text(h, cpu, ds, reg(cpu, UC_X86_REG_SI), x, y, cx);
    else if (address == h->sprite)
        sprite(h, cpu, ds, reg(cpu, UC_X86_REG_ES) * 16u, x, y);
    else if (address == h->line)
        line(h, x, y, (int16_t)cx, (int16_t)reg(cpu, UC_X86_REG_DX), reg(cpu, UC_X86_REG_DI));
    else if (address == h->pixel)
        dot(h, x, y, cx);
    else
        fill(h, cpu, ds, reg(cpu, UC_X86_REG_SI), cx);
}

void hud_begin(Hud *h, int left, int top, int right, int bottom)
{
    /* The panel and lamps outside the viewport only redraw on changes. */
    for (int y = top; y <= bottom; ++y)
        memset(h->layer.pixels + y * STUNT_WIDTH + left, 0, (right - left + 1) * sizeof(uint16_t));
    h->active = true;
}

bool hud_init(Hud *h, uc_engine *cpu, const uint8_t *image, size_t size,
              uint32_t base, uint32_t flip, const SceneMap *map)
{
    const Signature font = SIGNATURE(0x06,0x50,0x53,0x51,0x55,0x57,0xd1,0xe3,
        0x8b,0xbf,ANY,ANY,0x03,0xf8,0xac,0x84,0xc0,0x74,0x46,0x8e,0x06,ANY,ANY,
        0x84,0xed,0x75,0x45,0x32,0xe4,0xc1,0xe0,3,5);
    size_t f;
    if (!signature_find_unique(image, size, &font, &f) || f + 0xb0 > size)
        return false;
    /* Identify the driver table by the known flip and font entries. */
    const uint8_t *table = NULL;
    for (size_t i = 0; i + 34 <= size; ++i) {
        if (word(image + i + 2) == flip - base && word(image + i + 26) == f) {
            if (table)
                return false;
            table = image + i;
        }
    }
    if (!table)
        return false;
    h->map = *map;
    h->glyphs = word(image + f + 33);
    h->widths = word(image + f + 0x4e);
    h->shades = word(image + f + 0x97);
    h->line = base + word(table + 4);
    h->fill = base + word(table + 6);
    h->pixel = base + word(table + 8);
    h->text = base + f;
    h->sprite = base + word(table + 28);
    uint32_t targets[] = {h->line, h->pixel, h->fill, h->text, h->sprite};
    for (size_t i = 0; i < SDL_arraysize(targets); ++i) {
        if (uc_hook_add(cpu, &h->hooks[i], UC_HOOK_CODE, draw, h, targets[i], targets[i]))
            return false;
    }
    return true;
}

void hud_destroy(Hud *h, uc_engine *cpu)
{
    for (size_t i = 0; i < SDL_arraysize(h->hooks); ++i)
        if (h->hooks[i])
            uc_hook_del(cpu, h->hooks[i]);
}
