/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
#ifndef STUNT_FILM_RENDER_H
#define STUNT_FILM_RENDER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

int film_main(int argc, char **argv);

enum { LIVE_OBJECTS = 40, LIVE_SCALE = 2 };
typedef struct {
    int left, top, right, bottom, cx, cy;
    float focal;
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
bool film_renderer_draw(FilmRenderer *renderer, const LiveView *view,
                        const uint8_t *panel, uint8_t *rgba);
void film_renderer_close(FilmRenderer *renderer);

#endif
