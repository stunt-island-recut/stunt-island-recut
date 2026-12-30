/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STUNT_HUD_H
#define STUNT_HUD_H

#include "scene.h"
#include "video.h"
#include <unicorn/unicorn.h>

/* Zero is transparent. Store palette index + 1 so black is opaque. */
typedef struct {
    uint16_t pixels[STUNT_FRAME_BYTES];
} HudLayer;

typedef struct {
    HudLayer layer;
    uc_hook hooks[5];
    uint32_t line, pixel, fill, text, sprite;
    uint16_t glyphs, widths, shades;
    SceneMap map;
    bool active;
} Hud;

bool hud_init(Hud *hud, uc_engine *cpu, const uint8_t *image, size_t size,
              uint32_t base, uint32_t flip, const SceneMap *map);
void hud_destroy(Hud *hud, uc_engine *cpu);
void hud_begin(Hud *hud, int left, int top, int right, int bottom);

#endif
