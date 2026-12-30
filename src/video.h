/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_VIDEO_H
#define STUNT_VIDEO_H

#include <SDL3/SDL.h>

enum {
    STUNT_WIDTH = 320,
    STUNT_HEIGHT = 200,
    STUNT_DISPLAY_HEIGHT = 240,
    STUNT_FRAME_BYTES = STUNT_WIDTH * STUNT_HEIGHT,
    STUNT_PALETTE_BYTES = 256 * 3
};

typedef struct {
    SDL_Texture *texture;
    int width, height, logical_width, display_height;
    Uint32 colors[256];
} StuntVideo;

/* The frame is scale times width x 200, shown at a width x display_height
   logical size. width is 320, or more when the 3D view fills the
   pillarbox. */
bool stunt_video_init(StuntVideo *video, SDL_Renderer *renderer, int display_height,
                      int width, int scale);
/* Changes the frame size. Keeps the texture when the size is unchanged. */
bool stunt_video_resize(StuntVideo *video, SDL_Renderer *renderer, int width, int scale);
bool stunt_video_resize_pixels(StuntVideo *video, SDL_Renderer *renderer, int logical_width,
                               int width, int height);
bool stunt_video_fullscreen_key(SDL_Window *window, const SDL_KeyboardEvent *key);
bool stunt_video_set_palette(StuntVideo *video, const Uint8 *rgb6);
bool stunt_video_draw(StuntVideo *video, SDL_Renderer *renderer,
                      const Uint8 *indices);
bool stunt_video_draw_rgb(StuntVideo *video, SDL_Renderer *renderer, const Uint32 *pixels);
void stunt_video_destroy(StuntVideo *video);

#endif
