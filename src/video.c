/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "video.h"

bool stunt_video_init(StuntVideo *video, SDL_Renderer *renderer, int display_height,
                      int width, int scale)
{
    video->display_height = display_height;
    video->texture = NULL;
    return stunt_video_resize(video, renderer, width, scale);
}

static bool resize_texture(StuntVideo *video, SDL_Renderer *renderer, int logical_width,
                               int width, int height, SDL_RendererLogicalPresentation mode)
{
    if (video->texture && video->width == width && video->height == height &&
        video->logical_width == logical_width)
        return true;
    if (video->texture)
        SDL_DestroyTexture(video->texture);
    video->width = width;
    video->height = height;
    video->logical_width = logical_width;
    video->texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                                       SDL_TEXTUREACCESS_STREAMING,
                                       video->width, video->height);
    if (!video->texture)
        return false;

    /* A high-resolution frame is usually shown smaller than its size. */
    SDL_ScaleMode filter = width > logical_width ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST;
    return SDL_SetTextureScaleMode(video->texture, filter) &&
           SDL_SetRenderLogicalPresentation(renderer, logical_width, video->display_height, mode);
}

bool stunt_video_resize(StuntVideo *video, SDL_Renderer *renderer, int width, int scale)
{
    return resize_texture(video, renderer, width, width * scale, STUNT_HEIGHT * scale,
                          SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

bool stunt_video_resize_pixels(StuntVideo *video, SDL_Renderer *renderer, int logical_width,
                               int width, int height)
{
    return resize_texture(video, renderer, logical_width, width, height,
                          logical_width > STUNT_WIDTH ? SDL_LOGICAL_PRESENTATION_STRETCH
                                                      : SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

bool stunt_video_fullscreen_key(SDL_Window *window, const SDL_KeyboardEvent *key)
{
    bool enter = key->key == SDLK_RETURN || key->key == SDLK_KP_ENTER;
    bool f11 = key->key == SDLK_F11 && !(key->mod & SDL_KMOD_SHIFT);
    if (!f11 && !(enter && (key->mod & SDL_KMOD_ALT)))
        return false;

    bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (!key->repeat && !SDL_SetWindowFullscreen(window, !fullscreen))
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Fullscreen: %s", SDL_GetError());
    return true;
}

static Uint32 expand_dac(Uint8 component)
{
    return (Uint32)((component << 2) | (component >> 4));
}

bool stunt_video_set_palette(StuntVideo *video, const Uint8 *rgb6)
{
    for (int component = 0; component < STUNT_PALETTE_BYTES; ++component) {
        if (rgb6[component] > 63)
            return SDL_SetError("VGA DAC component %d is outside 0–63", component);
    }

    for (int index = 0; index < 256; ++index) {
        const Uint8 *rgb = rgb6 + index * 3;
        video->colors[index] = 0xff000000u | (expand_dac(rgb[0]) << 16) |
                               (expand_dac(rgb[1]) << 8) | expand_dac(rgb[2]);
    }
    return true;
}

bool stunt_video_draw(StuntVideo *video, SDL_Renderer *renderer,
                      const Uint8 *indices)
{
    void *pixels;
    int pitch;
    if (!SDL_LockTexture(video->texture, NULL, &pixels, &pitch))
        return false;

    for (int y = 0; y < video->height; ++y) {
        Uint32 *row = (Uint32 *)((Uint8 *)pixels + y * pitch);
        const Uint8 *source = indices + (size_t)y * video->width;
        for (int x = 0; x < video->width; ++x)
            row[x] = video->colors[source[x]];
    }
    SDL_UnlockTexture(video->texture);

    return SDL_RenderClear(renderer) &&
           SDL_RenderTexture(renderer, video->texture, NULL, NULL);
}

bool stunt_video_draw_rgb(StuntVideo *video, SDL_Renderer *renderer, const Uint32 *pixels)
{
    return SDL_UpdateTexture(video->texture, NULL, pixels, video->width * sizeof *pixels) &&
           SDL_RenderClear(renderer) &&
           SDL_RenderTexture(renderer, video->texture, NULL, NULL);
}

void stunt_video_destroy(StuntVideo *video)
{
    if (video->texture)
        SDL_DestroyTexture(video->texture);
}
