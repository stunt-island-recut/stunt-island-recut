/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STUNT_FILM_RENDER_H
#define STUNT_FILM_RENDER_H

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

int film_main(int argc, char **argv);

enum { LIVE_OBJECTS = 40 };
typedef struct {
    int left, top, right, bottom, cx, cy;
    float focal;
    bool pilot_view, mirrored;
    /* Desktop output in physical pixels, with side in guest pixels. */
    int width, height, side, row_start, row_end;
    uint16_t yaw, pitch, roll;
    unsigned count, eye, sun, time, brightness, saturation, gear, propeller;
    unsigned spin; /* Of the propeller, since the step before */
    /* The live record through the model parameter. Film packets use the same
       position and attitude encoding at offsets 4 through 21. */
    uint8_t objects[LIVE_OBJECTS][24];
} LiveView;

typedef struct GameMenu GameMenu;
GameMenu *game_menu_create(const char *directory, bool gl);
bool game_menu_open(const GameMenu *game);
bool game_menu_event(GameMenu *game, SDL_Window *window, const SDL_Event *event,
                     SDL_KeyboardEvent *key);
void game_menu_paint(GameMenu *game, uint32_t *pixels);

typedef struct FilmRenderer FilmRenderer;
/* Open leaves the context current for transfer to the drawing thread.
   Release it there before closing on the main thread. */
FilmRenderer *film_renderer_open(const char *directory, bool vr, GameMenu *game,
                                 const uint8_t *image, size_t size, uint16_t ss);
typedef struct {
    bool hit, pressed;
    float u, v;
} LivePointer;
LivePointer film_mirror_hit(const FilmRenderer *renderer, float x, float y);
bool film_renderer_screen(FilmRenderer *renderer, const uint8_t *panel, LivePointer *pointer);
bool film_renderer_draw(FilmRenderer *renderer, LiveView *view, const uint8_t *panel,
                        uint8_t *rgba, uint32_t *frame, LivePointer *pointer);
/* The main thread edits settings between draws. */
void film_renderer_complete(FilmRenderer *renderer);
/* Whether to show motion between the steps of the game */
bool film_smooth(const FilmRenderer *renderer);
void film_layout(FilmRenderer *renderer, SDL_Window *window, LiveView *view);
void film_renderer_close(FilmRenderer *renderer);

#endif
