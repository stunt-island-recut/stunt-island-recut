/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "video.h"

#include <stdio.h>
#include <string.h>

static bool load_frame(const char *path, Uint8 *indices, Uint8 *rgb6)
{
    size_t size;
    Uint8 *data = SDL_LoadFile(path, &size);
    if (!data)
        return false;

    if (size != STUNT_FRAME_BYTES + STUNT_PALETTE_BYTES) {
        SDL_free(data);
        return SDL_SetError("Expected %d index bytes followed by %d palette bytes",
                            STUNT_FRAME_BYTES, STUNT_PALETTE_BYTES);
    }

    memcpy(indices, data, STUNT_FRAME_BYTES);
    memcpy(rgb6, data + STUNT_FRAME_BYTES, STUNT_PALETTE_BYTES);
    SDL_free(data);
    return true;
}

static bool save_frame(SDL_Renderer *renderer, const char *path)
{
    SDL_Surface *surface = SDL_RenderReadPixels(renderer, NULL);
    if (!surface)
        return false;

    bool saved = SDL_SaveBMP(surface, path);
    SDL_DestroySurface(surface);
    return saved;
}

static bool display_frame(StuntVideo *video, SDL_Renderer *renderer, SDL_Window *window,
                          const Uint8 *indices)
{
    if (!stunt_video_draw(video, renderer, indices) || !SDL_RenderPresent(renderer))
        return false;

    SDL_Event event;
    while (SDL_WaitEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT ||
            (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE))
            return true;

        if (event.type == SDL_EVENT_KEY_DOWN &&
            stunt_video_fullscreen_key(window, &event.key))
            continue;

        if (event.type == SDL_EVENT_WINDOW_EXPOSED ||
            event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
            event.type == SDL_EVENT_RENDER_TARGETS_RESET) {
            if (!stunt_video_draw(video, renderer, indices) ||
                !SDL_RenderPresent(renderer))
                return false;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        puts("Display a captured VGA framebuffer.\n\n"
             "Usage: stunt-frame-viewer [--] FRAME [OUTPUT.bmp]\n\n"
             "  FRAME        64,000 pixel indices followed by 768 VGA palette bytes.\n"
             "  OUTPUT.bmp   Render a 320x200 BMP instead of opening a visible window.\n"
             "  -h, --help   Show this help and exit.\n"
             "  --           Treat all remaining arguments as paths.\n\n"
             "Press Escape to close the window or Alt+Enter to toggle fullscreen.");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--")) {
        --argc;
        ++argv;
    } else {
        for (int index = 1; index < argc; ++index) {
            if (argv[index][0] == '-') {
                fprintf(stderr, "stunt-frame-viewer: unknown option '%s'. See --help.\n",
                        argv[index]);
                return 2;
            }
        }
    }
    if (argc != 2 && argc != 3) {
        fprintf(stderr, "stunt-frame-viewer: expected FRAME and optional OUTPUT.bmp. See --help.\n");
        return 2;
    }

    Uint8 indices[STUNT_FRAME_BYTES];
    Uint8 palette[STUNT_PALETTE_BYTES];
    if (!load_frame(argv[1], indices, palette)) {
        fprintf(stderr, "stunt-frame-viewer: could not read '%s': %s\n", argv[1], SDL_GetError());
        return 1;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "stunt-frame-viewer: could not initialize SDL3 video: %s\n", SDL_GetError());
        return 1;
    }

    bool snapshot = argc == 3;
    int scale = snapshot ? 1 : 2;
    int display_height = snapshot ? STUNT_HEIGHT : STUNT_DISPLAY_HEIGHT;
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    StuntVideo video = {0};

    bool ok = SDL_CreateWindowAndRenderer("Stunt Island framebuffer [Alt+Enter fullscreen]",
                                          STUNT_WIDTH * scale, display_height * scale,
                                          snapshot ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE,
                                          &window, &renderer) &&
              stunt_video_init(&video, renderer, display_height, STUNT_WIDTH, 1) &&
              stunt_video_set_palette(&video, palette);
    if (ok) {
        if (snapshot)
            ok = stunt_video_draw(&video, renderer, indices) && save_frame(renderer, argv[2]);
        else
            ok = display_frame(&video, renderer, window, indices);
    }
    if (!ok)
        fprintf(stderr, "stunt-frame-viewer: could not render '%s': %s\n", argv[1], SDL_GetError());

    stunt_video_destroy(&video);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return ok ? 0 : 1;
}
