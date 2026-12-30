/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STUNT_LIVE_H
#define STUNT_LIVE_H

#include "film-render.h"
#include "render.h"
#include "hud.h"
#include <unicorn/unicorn.h>

typedef struct Live Live;
Live *live_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t base, uint16_t ss,
                  const Render *render, const char *directory, bool vr, GameMenu *menu);
void live_destroy(Live *live);
HudLayer *live_hud(Live *live);
void live_reset(Live *live);
bool live_menu_ready(Live *live);
/* Submit once per flip. Returns true if presentation needs a redraw. */
bool live_submit(Live *live, SDL_Window *window, bool enhanced, const uint8_t *palette);
bool live_mirror_pointer(const Live *live, SDL_Renderer *renderer, const SDL_Event *event,
                         LivePointer *pointer);
bool live_pointer(Live *live, LivePointer *pointer);
void live_screen(Live *live, const uint8_t *indices, const uint32_t *colors);
bool live_needs_vga(const Live *live);
bool live_drawing(const Live *live);
/* Wait up to one millisecond, publishing a completed frame if available. */
void live_wait(Live *live);
typedef struct {
    int width, height, side;
    uint32_t *pixels;
} LiveFrame;
LiveFrame live_compose(Live *live, const uint8_t *indices, const uint32_t *colors);

#endif
