/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "startup_report.h"

#include <stdio.h>
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <sys/utsname.h>
#endif

#if defined(__EMSCRIPTEN__)
#define TARGET "wasm32"
#elif defined(__x86_64__)
#define TARGET "x86_64"
#elif defined(__aarch64__)
#define TARGET "aarch64"
#elif defined(__i386__)
#define TARGET "i386"
#else
#define TARGET "other processor"
#endif

#if defined(__clang__)
#define COMPILER "clang " __clang_version__
#elif defined(__GNUC__)
#define COMPILER "gcc " __VERSION__
#else
#define COMPILER "unknown compiler"
#endif

#ifdef NDEBUG
#define ASSERTIONS "without assertions"
#else
#define ASSERTIONS "with assertions"
#endif

void report_program(const char *game, const char *version)
{
    fprintf(stderr, "game: %s %s, %s %s, %s, %s\n", game, version, SDL_GetPlatform(), TARGET, COMPILER, ASSERTIONS);
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    struct utsname os;
    if (uname(&os) == 0)
        fprintf(stderr, "system: %s %s %s, ", os.sysname, os.release, os.machine);
    else
#endif
        fprintf(stderr, "system: ");
    fprintf(stderr, "%d CPUs, %d MiB RAM\n", SDL_GetNumLogicalCPUCores(), SDL_GetSystemRAM());
    const int sdl = SDL_GetVersion();
    fprintf(stderr, "libraries: SDL %d.%d.%d (built against %d.%d.%d)\n", SDL_VERSIONNUM_MAJOR(sdl),
            SDL_VERSIONNUM_MINOR(sdl), SDL_VERSIONNUM_MICRO(sdl), SDL_MAJOR_VERSION, SDL_MINOR_VERSION,
            SDL_MICRO_VERSION);
}

static void report_opengl(void)
{
#ifdef _WIN32
    typedef const unsigned char *(__stdcall *GetString)(unsigned);
#else
    typedef const unsigned char *(*GetString)(unsigned);
#endif
    if (!SDL_GL_GetCurrentContext())
        return;
    GetString get = (GetString)SDL_GL_GetProcAddress("glGetString");
    if (!get)
        return;
    const char *text[4];
    static const unsigned names[4] = { 0x1F02 /* GL_VERSION */, 0x1F01 /* GL_RENDERER */, 0x1F00 /* GL_VENDOR */,
                                       0x8B8C /* GL_SHADING_LANGUAGE_VERSION */ };
    for (int i = 0; i < 4; ++i) {
        text[i] = (const char *)get(names[i]);
        if (!text[i])
            text[i] = "unknown";
    }
    int interval = 0;
    SDL_GL_GetSwapInterval(&interval);
    /* OpenGL ES says so itself. */
    fprintf(stderr, "renderer: %s%s, %s, %s, GLSL %s, vsync %s\n",
            SDL_strncmp(text[0], "OpenGL", 6) ? "OpenGL " : "", text[0], text[1], text[2], text[3],
            interval ? "on" : "off");
}

void report_video(SDL_Window *window)
{
    int width = 0, height = 0, pixel_width = 0, pixel_height = 0;
    SDL_GetWindowSize(window, &width, &height);
    SDL_GetWindowSizeInPixels(window, &pixel_width, &pixel_height);
    const char *driver = SDL_GetCurrentVideoDriver();
    fprintf(stderr, "video: %s, window %dx%d (%dx%d pixels), %s", driver ? driver : "no driver", width, height,
            pixel_width, pixel_height, SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN ? "full screen" : "windowed");
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    if (mode)
        fprintf(stderr, ", display %dx%d at %.4g Hz, scale %.4g", mode->w, mode->h, mode->refresh_rate,
                SDL_GetWindowDisplayScale(window));
    fputc('\n', stderr);
    report_opengl();
}

void report_renderer(SDL_Renderer *renderer)
{
    const char *name = SDL_GetRendererName(renderer);
    const SDL_PropertiesID properties = SDL_GetRendererProperties(renderer);
    int vsync = 0;
    SDL_GetRenderVSync(renderer, &vsync);
    fprintf(stderr, "renderer: SDL %s, textures up to %d, vsync %s\n", name ? name : "unknown",
            (int)SDL_GetNumberProperty(properties, SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0), vsync ? "on" : "off");
}

void report_audio(SDL_AudioDeviceID device)
{
    SDL_AudioSpec spec;
    int frames = 0;
    if (!device) {
        fprintf(stderr, "audio: none\n");
        return;
    }
    if (!SDL_GetAudioDeviceFormat(device, &spec, &frames)) {
        fprintf(stderr, "audio: %s\n", SDL_GetError());
        return;
    }
    const char *name = SDL_GetAudioDeviceName(device), *driver = SDL_GetCurrentAudioDriver();
    fprintf(stderr, "audio: %s, %s, %d Hz, %s, %d channels, %d frames\n", driver ? driver : "no driver",
            name ? name : "default device", spec.freq, SDL_GetAudioFormatName(spec.format), spec.channels, frames);
}

void report_gamepad(SDL_Gamepad *gamepad)
{
    if (!gamepad)
        return;
    char guid[33];
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(SDL_GetGamepadID(gamepad)), guid, sizeof guid);
    const char *name = SDL_GetGamepadName(gamepad);
    char *mapping = SDL_GetGamepadMapping(gamepad);
    fprintf(stderr, "input: %s, %s, %s\n", name ? name : "gamepad", guid, mapping ? "mapping known" : "no mapping");
    SDL_free(mapping);
}
