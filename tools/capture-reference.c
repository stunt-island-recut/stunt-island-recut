/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <SDL.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

static void capture(SDL_Window *window)
{
    static Uint32 next;
    Uint32 now = SDL_GetTicks();
    if (now < next)
        return;
    next = now + 500;
    SDL_Surface *surface = SDL_GetWindowSurface(window);
    if (!surface)
        return;
    char path[64];
    snprintf(path, sizeof(path), "frame-%06u.bmp", now);
    SDL_SaveBMP(surface, path);
}

int SDL_UpdateWindowSurface(SDL_Window *window)
{
    int (*update)(SDL_Window *) = dlsym(RTLD_NEXT, "SDL_UpdateWindowSurface");
    capture(window);
    return update(window);
}

int SDL_UpdateWindowSurfaceRects(SDL_Window *window, const SDL_Rect *rects, int count)
{
    int (*update)(SDL_Window *, const SDL_Rect *, int) =
        dlsym(RTLD_NEXT, "SDL_UpdateWindowSurfaceRects");
    capture(window);
    return update(window, rects, count);
}

int SDL_PollEvent(SDL_Event *event)
{
    int (*poll)(SDL_Event *) = dlsym(RTLD_NEXT, "SDL_PollEvent");
    static int sent;
    if (!sent && getenv("STUNT_REFERENCE_ESCAPE") && SDL_GetTicks() >= 7000) {
        SDL_Event key = {0};
        sent = 1;
        key.type = SDL_KEYDOWN;
        key.key.state = SDL_PRESSED;
        key.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
        key.key.keysym.sym = SDLK_ESCAPE;
        SDL_PushEvent(&key);
        key.type = SDL_KEYUP;
        key.key.state = SDL_RELEASED;
        SDL_PushEvent(&key);
    }
    return poll(event);
}
