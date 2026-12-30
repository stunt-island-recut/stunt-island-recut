/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STUNT_LIVE_H
#define STUNT_LIVE_H

#include "film-render.h"
#include "render.h"
#include "hud.h"
#include "cpu.h"

typedef struct Live Live;
Live *live_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t base, uint16_t ss,
                  const Render *render, const char *directory, bool vr, GameMenu *menu);
void live_destroy(Live *live);
HudLayer *live_hud(Live *live);
void live_reset(Live *live);
bool live_menu_ready(Live *live);
/* Call once per flip, with the time of the guest in nanoseconds. The view is a
   step of the game that live_draw will show. Never waits for a view. Returns
   true if presentation needs a redraw without one. */
bool live_step(Live *live, bool enhanced, uint64_t now);
/* Let the worker draw the view for this time, between two steps of the game.
   Does nothing while it is busy or if the picture would stay the same. */
void live_draw(Live *live, SDL_Window *window, const uint8_t *palette, uint64_t now);
bool live_mirror_pointer(const Live *live, SDL_Renderer *renderer, const SDL_Event *event,
                         LivePointer *pointer);
bool live_pointer(Live *live, LivePointer *pointer);
void live_screen(Live *live, const uint8_t *indices, const uint32_t *colors);
bool live_needs_vga(const Live *live);
bool live_drawing(const Live *live);
/* Publishes a completed frame if there is one. The rest of this file, except for
   live_step, needs the worker to be idle: see live_drawing. */
bool live_finish(Live *live);
typedef struct {
    int width, height, side;
    uint32_t *pixels;
} LiveFrame;
LiveFrame live_compose(Live *live, const uint8_t *indices, const uint32_t *colors);

#endif
