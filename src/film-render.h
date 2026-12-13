/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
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
    bool pilot_view;
    /* Desktop output in physical pixels, with side in guest pixels. */
    int width, height, side, row_start, row_end;
    uint16_t yaw, pitch, roll;
    unsigned count, eye, sun, time, brightness, saturation, gear, propeller;
    /* The live record through the model parameter. Film packets use the same
       position and attitude encoding at offsets 4 through 21. */
    uint8_t objects[LIVE_OBJECTS][24];
} LiveView;

typedef struct FilmRenderer FilmRenderer;
/* Open leaves the context current for transfer to the drawing thread.
   Release it there before closing on the main thread. */
FilmRenderer *film_renderer_open(const char *directory, bool vr,
                                 const uint8_t *image, size_t size, uint16_t ss);
typedef struct {
    bool hit, pressed;
    float u, v;
} LivePointer;
bool film_renderer_screen(FilmRenderer *renderer, const uint8_t *panel, LivePointer *pointer);
bool film_renderer_draw(FilmRenderer *renderer, const LiveView *view,
                        const uint8_t *panel, uint8_t *rgba, LivePointer *pointer);
/* The main thread edits settings between draws. */
void film_renderer_complete(FilmRenderer *renderer);
bool film_menu_open(const FilmRenderer *renderer);
bool film_menu_event(FilmRenderer *renderer, SDL_Window *window, const SDL_Event *event);
void film_menu_paint(FilmRenderer *renderer, uint32_t *pixels);
void film_layout(FilmRenderer *renderer, SDL_Window *window, LiveView *view);
void film_renderer_close(FilmRenderer *renderer);

#endif
