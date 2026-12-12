/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */

#include "live.h"
#include "scene.h"
#include "signature.h"
#include "video.h"

#include <EGL/egl.h>
#include <GL/glx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 686c, after camera setup has applied the selected look direction,
   including the special tracking view. */
static const Signature attitude = SIGNATURE(
    0x81, 0xc6, 0x00, 0x80, 0xf7, 0xdd, 0xf7, 0xdb,
    0x53, 0x55, 0x9a, ANY, ANY, ANY, ANY);

enum { PIXELS = STUNT_FRAME_BYTES * LIVE_SCALE * LIVE_SCALE };
struct Live {
    uc_engine *cpu;
    uc_hook hooks[3];
    SceneMap map;
    Render render;
    FilmRenderer *renderer;
    SDL_Thread *thread;
    SDL_Semaphore *submit, *done;
    bool stop, success, drawing;
    EGLDisplay egl_display;
    EGLContext egl_context;
    EGLSurface egl_surface;
    EGLenum api;
    Display *display;
    GLXDrawable drawable;
    GLXContext context;
    LiveView pending, front;
    bool started, oriented, ready, visible;
    uint16_t buffer;
    uint8_t *panel;
    uint8_t scene[STUNT_FRAME_BYTES], reference[STUNT_FRAME_BYTES];
    uint8_t rgba[PIXELS * 4];
    uint32_t frame[PIXELS];
};

/* SDL owns both windows on the main thread. Bind the hidden window's
   detached context to the render thread with the native Linux API.
   Only the emulation thread touches Unicorn and the SDL renderer. */
static int SDLCALL draw_frames(void *user)
{
    Live *l = user;
    if (l->egl_context)
        l->success = eglBindAPI(l->api) &&
            eglMakeCurrent(l->egl_display, l->egl_surface, l->egl_surface, l->egl_context);
    else
        l->success = glXMakeCurrent(l->display, l->drawable, l->context);
    SDL_SignalSemaphore(l->done);
    if (!l->success)
        return 1;

    for (;;) {
        SDL_WaitSemaphore(l->submit);
        if (l->stop)
            break;
        l->success = film_renderer_draw(l->renderer, &l->front, l->panel, l->rgba);
        SDL_SignalSemaphore(l->done);
    }
    if (l->egl_context)
        eglMakeCurrent(l->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    else
        glXMakeCurrent(l->display, None, NULL);
    return 0;
}

static bool start_worker(Live *l)
{
    l->egl_context = eglGetCurrentContext();
    if (l->egl_context) {
        l->api = eglQueryAPI();
        l->egl_display = eglGetCurrentDisplay();
        l->egl_surface = eglGetCurrentSurface(EGL_DRAW);
    } else {
        l->context = glXGetCurrentContext();
        l->display = glXGetCurrentDisplay();
        l->drawable = glXGetCurrentDrawable();
        if (!l->context || !l->display)
            return false;
    }
    if (!SDL_GL_MakeCurrent(NULL, NULL))
        return false;
    l->submit = SDL_CreateSemaphore(0);
    l->done = SDL_CreateSemaphore(0);
    if (!l->submit || !l->done)
        return false;
    l->thread = SDL_CreateThread(draw_frames, "stunt-gl", l);
    if (!l->thread)
        return false;
    SDL_WaitSemaphore(l->done);
    return l->success;
}

static uint16_t reg(uc_engine *cpu, int id)
{
    uint32_t value = 0;
    uc_reg_read(cpu, id, &value);
    return value;
}

static uint16_t word(uc_engine *cpu, uint16_t ds, uint16_t offset)
{
    uint8_t bytes[2] = {0};
    uc_mem_read(cpu, ds * 16u + offset, bytes, 2);
    return bytes[0] | bytes[1] << 8;
}

static void begin_view(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Live *l = user;
    l->started = l->oriented = l->ready = false;
    SceneMap *m = &l->map;
    uint16_t ds = reg(cpu, UC_X86_REG_DS), bx = reg(cpu, UC_X86_REG_BX);
    uint16_t graphics = word(cpu, ds, m->renderer);
    LiveView *v = &l->pending;
    v->left = word(cpu, ds, m->left);
    v->right = word(cpu, ds, m->right);
    v->top = word(cpu, ds, m->top);
    v->bottom = word(cpu, ds, m->bottom);
    v->cx = (int16_t)word(cpu, graphics, m->center_x);
    v->cy = (int16_t)word(cpu, graphics, m->center_y);
    v->count = word(cpu, ds, bx + 0x1e);
    v->eye = reg(cpu, UC_X86_REG_AX);
    if (v->count > LIVE_OBJECTS || v->eye >= v->count ||
        v->right >= STUNT_WIDTH || v->bottom >= STUNT_HEIGHT ||
        v->left > v->right || v->top > v->bottom)
        return;
    unsigned zoom = word(cpu, ds, bx + m->zooms + 2 * v->eye);
    v->focal = 256.f * zoom / 8192.f * word(cpu, ds, m->global_zoom) / 32767.f;
    if (v->focal <= 0)
        return;
    v->focal = SDL_min(v->focal, 2048.f);
    v->time = word(cpu, ds, bx + 0x0e);
    v->sun = word(cpu, ds, bx + m->sun);
    v->brightness = word(cpu, ds, bx + m->sun + 2);
    v->saturation = word(cpu, ds, bx + m->sun + 4);
    v->gear = word(cpu, ds, bx + 0x96);
    v->propeller = word(cpu, ds, bx + 0x92);
    for (unsigned i = 0; i < v->count; ++i) {
        uint16_t object = word(cpu, ds, bx + m->objects + 2 * i);
        if (!object || uc_mem_read(cpu, ds * 16u + object, v->objects[i],
                                   sizeof v->objects[i]) != UC_ERR_OK)
            return;
    }
    l->buffer = word(cpu, ds, l->render.draw_buffer);
    l->started = true;
}

static void on_attitude(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Live *l = user;
    l->pending.roll = reg(cpu, UC_X86_REG_BX);
    l->pending.pitch = reg(cpu, UC_X86_REG_BP);
    l->pending.yaw = reg(cpu, UC_X86_REG_SI);
    l->oriented = l->started;
}

static void end_view(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Live *l = user;
    l->ready = l->oriented && l->buffer &&
        uc_mem_read(cpu, l->buffer * 16u, l->scene, sizeof l->scene) == UC_ERR_OK;
    l->started = false;
}

void live_reset(Live *l)
{
    if (live_drawing(l)) {
        SDL_WaitSemaphore(l->done);
        l->drawing = false;
    }
    if (l)
        l->started = l->oriented = l->ready = l->visible = false;
}

static bool world_pixel(const Live *l, int x, int y, const uint8_t *indices)
{
    const LiveView *v = &l->front;
    int i = y * STUNT_WIDTH + x;
    return x >= v->left && x <= v->right && y >= v->top && y <= v->bottom &&
           indices[i] == l->reference[i];
}

static void update_panel(Live *l, const uint8_t *palette)
{
    uint8_t indices[STUNT_FRAME_BYTES];
    if (uc_mem_read(l->cpu, 0xa0000, indices, sizeof indices) != UC_ERR_OK) {
        memset(l->panel, 0, STUNT_FRAME_BYTES * 4);
        return;
    }
    for (int i = 0; i < STUNT_FRAME_BYTES; ++i) {
        const uint8_t *rgb = palette + indices[i] * 3;
        for (int k = 0; k < 3; ++k)
            l->panel[4 * i + k] = (rgb[k] << 2) | (rgb[k] >> 4);
        l->panel[4 * i + 3] = world_pixel(l, i % STUNT_WIDTH, i / STUNT_WIDTH, indices) ? 0 : 255;
    }
}

bool live_drawing(const Live *l)
{
    return l && l->drawing;
}

/* The flip hook runs again after each guest interrupt. Consume the
   pending scene once and keep its inputs stable until the worker signals. */
bool live_submit(Live *l, bool enhanced, const uint8_t *palette)
{
    if (l->drawing)
        return true;
    if (!l->ready || !enhanced) {
        bool previous = l->visible;
        l->ready = l->visible = false;
        return previous;
    }
    l->ready = false;
    l->visible = false;
    l->front = l->pending;
    memcpy(l->reference, l->scene, sizeof l->scene);
    if (l->panel)
        update_panel(l, palette);
    l->drawing = true;
    SDL_SignalSemaphore(l->submit);
    return true;
}

void live_wait(Live *l)
{
    if (!SDL_WaitSemaphoreTimeout(l->done, 1))
        return;
    l->drawing = false;
    l->visible = l->success;
    if (!l->visible)
        fprintf(stderr, "stunt-sdl3: GL frame failed, showing VGA\n");
}

/* Compare against the draw buffer before cockpit art and text. Pixels
   outside the clip rectangle always come from the guest. */
const uint32_t *live_compose(Live *l, const uint8_t *indices, const uint32_t *colors)
{
    const LiveView *v = &l->front;
    int width = (v->right - v->left + 1) * LIVE_SCALE;
    for (int y = 0; y < STUNT_HEIGHT * LIVE_SCALE; ++y) {
        for (int x = 0; x < STUNT_WIDTH * LIVE_SCALE; ++x) {
            int u = x / LIVE_SCALE, t = y / LIVE_SCALE;
            int i = t * STUNT_WIDTH + u;
            uint32_t color = colors[indices[i]];
            if (l->visible && world_pixel(l, u, t, indices)) {
                int row = (v->bottom + 1) * LIVE_SCALE - y - 1;
                const uint8_t *p = l->rgba + 4 * (row * width + x - v->left * LIVE_SCALE);
                color = 0xff000000u | p[0] << 16 | p[1] << 8 | p[2];
            }
            l->frame[y * STUNT_WIDTH * LIVE_SCALE + x] = color;
        }
    }
    return l->frame;
}

Live *live_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t base, uint16_t ss,
                  const Render *render, const char *directory, bool vr)
{
    size_t at;
    SceneMap map;
    if (!render->active || !scene_find(image, size, base, &map) ||
        !scene_find_camera(image, size, &map) ||
        !signature_find_unique(image, size, &attitude, &at))
        return NULL;
    Live *l = calloc(1, sizeof *l);
    if (!l)
        return NULL;
    l->cpu = cpu;
    l->map = map;
    l->render = *render;
    if (vr && !(l->panel = malloc(STUNT_FRAME_BYTES * 4))) {
        free(l);
        return NULL;
    }
    l->renderer = film_renderer_open(directory, vr, image, size, ss);
    uint64_t angles = base + at + 8;
    if (!l->renderer || !start_worker(l) ||
        uc_hook_add(cpu, &l->hooks[0], UC_HOOK_CODE, begin_view, l, map.view, map.view) ||
        uc_hook_add(cpu, &l->hooks[1], UC_HOOK_CODE, on_attitude, l, angles, angles) ||
        uc_hook_add(cpu, &l->hooks[2], UC_HOOK_CODE, end_view, l, map.scene_done, map.scene_done)) {
        live_destroy(l);
        return NULL;
    }
    return l;
}

void live_destroy(Live *l)
{
    if (!l)
        return;
    for (int i = 0; i < 3; ++i)
        if (l->hooks[i])
            uc_hook_del(l->cpu, l->hooks[i]);
    if (l->thread) {
        live_reset(l);
        l->stop = true;
        SDL_SignalSemaphore(l->submit);
        SDL_WaitThread(l->thread, NULL);
    }
    SDL_DestroySemaphore(l->submit);
    SDL_DestroySemaphore(l->done);
    film_renderer_close(l->renderer);
    free(l->panel);
    free(l);
}
