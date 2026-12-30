/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "cockpit.h"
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

struct Live {
    uc_engine *cpu;
    uc_hook hooks[3];
    SceneMap map;
    Hud hud;
    FilmRenderer *renderer;
    SDL_Thread *thread;
    SDL_Semaphore *submit, *done;
    bool stop, success, drawing, screen;
    EGLDisplay egl_display;
    EGLContext egl_context;
    EGLSurface egl_surface;
    EGLenum api;
    Display *display;
    GLXDrawable drawable;
    GLXContext context;
    GameMenu *menu;
    LiveView pending, front;
    LivePointer pointer;
    bool started, oriented, ready, visible;
    HudLayer front_hud;
    uint8_t *panel, *rgba;
    uint32_t *frame;
    size_t capacity;
    uint32_t scheme[16];
    uint32_t overlay[STUNT_FRAME_BYTES], next[STUNT_FRAME_BYTES];
};

static void compose_pixels(Live *l);
static bool embedded_view(const LiveView *v);

/* SDL owns both windows on the main thread. Bind the hidden window's
   detached context to the render thread with the native Linux API.
   Only the emulation thread touches the CPU and the SDL renderer. */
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
        if (l->screen) {
            l->success = film_renderer_screen(l->renderer, l->panel, &l->pointer);
        } else {
            const uint8_t *panel = embedded_view(&l->front) ? NULL : l->panel;
            l->success = film_renderer_draw(l->renderer, &l->front, panel, l->rgba,
                                            l->frame, &l->pointer);
            if (l->success && !l->front.mirrored)
                compose_pixels(l);
        }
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
    l->hud.active = false;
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
    (void)cpu;
    Live *l = user;
    l->ready = l->oriented;
    if (l->ready) {
        LiveView *v = &l->pending;
        hud_begin(&l->hud, v->left, v->top, v->right, v->bottom);
    }
    l->started = false;
}

/* Flat frames can run alongside DOS. Join before reusing the worker
   for a scene or letting a menu event recenter the headset. */
static bool finish_screen(Live *l, int timeout)
{
    if (!l->screen)
        return true;
    if (!SDL_WaitSemaphoreTimeout(l->done, timeout))
        return false;
    film_renderer_complete(l->renderer);
    l->screen = false;
    if (!l->success)
        fprintf(stderr, "stunt-island: VR screen draw failed\n");
    return true;
}

void live_reset(Live *l)
{
    if (l)
        finish_screen(l, -1);
    if (live_drawing(l)) {
        SDL_WaitSemaphore(l->done);
        film_renderer_complete(l->renderer);
        l->drawing = false;
    }
    if (l) {
        l->pointer = (LivePointer){0};
        l->hud.active = false;
        l->started = l->oriented = l->ready = l->visible = false;
    }
}

HudLayer *live_hud(Live *l)
{
    return &l->hud.layer;
}

bool live_menu_ready(Live *l)
{
    return !l || (!l->drawing && finish_screen(l, -1));
}

static bool allocate_frame(Live *l)
{
    size_t pixels = (size_t)l->front.width * l->front.height;
    if (pixels <= l->capacity)
        return true;
    uint32_t *frame = malloc(pixels * sizeof *frame);
    uint8_t *rgba = malloc(pixels * 4);
    if (!frame || !rgba) {
        free(frame);
        free(rgba);
        return false;
    }
    free(l->frame);
    free(l->rgba);
    l->frame = frame;
    l->rgba = rgba;
    l->capacity = pixels;
    return true;
}

/* The airliner keeps a VGA border around the flight viewport even
 * when the headset renders the world directly. */
static bool vga_border(const LiveView *v)
{
    return v->left || v->right != STUNT_WIDTH - 1 || v->top;
}

static bool embedded_view(const LiveView *v)
{
    return vga_border(v) && !v->pilot_view;
}

bool live_needs_vga(const Live *l)
{
    return !l || !l->visible || embedded_view(&l->front);
}

/* Keep DOS chrome around embedded views. Full-width flight scenes
   use only native drawing commands, including opaque palette zero. */
static void make_overlay(Live *l, uint32_t *out, const uint8_t *indices,
                         const uint32_t *colors, bool scene)
{
    const LiveView *v = &l->front;
    bool embedded = vga_border(v);
    for (int i = 0; i < STUNT_FRAME_BYTES; ++i) {
        int x = i % STUNT_WIDTH, y = i / STUNT_WIDTH;
        uint16_t ink = l->front_hud.pixels[i];
        if (!scene || (embedded && (x < v->left || x > v->right || y < v->top || y > v->bottom)))
            out[i] = colors[indices[i]];
        else
            out[i] = ink ? colors[ink - 1] : 0;
    }
    game_menu_paint(l->menu, out);
}

static void pack_panel(Live *l, const uint32_t *pixels)
{
    for (int i = 0; i < STUNT_FRAME_BYTES; ++i) {
        uint32_t color = pixels[i];
        l->panel[4 * i] = color >> 16;
        l->panel[4 * i + 1] = color >> 8;
        l->panel[4 * i + 2] = color;
        l->panel[4 * i + 3] = color >> 24;
    }
}

/* Map physical mouse events through SDL's desktop presentation.
 * VR controller samples already carry panel coordinates. */
bool live_mirror_pointer(const Live *l, SDL_Renderer *renderer, const SDL_Event *event,
                         LivePointer *pointer)
{
    if (!l || !l->visible || !l->front.mirrored)
        return false;
    bool motion = event->type == SDL_EVENT_MOUSE_MOTION;
    if (!motion && (event->type != SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    event->button.button != SDL_BUTTON_LEFT))
        return false;
    float wx = motion ? event->motion.x : event->button.x;
    float wy = motion ? event->motion.y : event->button.y;
    float x, y;
    if (!SDL_RenderCoordinatesFromWindow(renderer, wx, wy, &x, &y))
        return false;
    const LiveView *v = &l->front;
    *pointer = film_mirror_hit(l->renderer, x * v->width / (STUNT_WIDTH + 2 * v->side),
                               y * v->height / STUNT_DISPLAY_HEIGHT);
    return true;
}

/* Only read the sample after the GL worker has published it. */
bool live_pointer(Live *l, LivePointer *pointer)
{
    if (!l || !l->panel || l->drawing || !finish_screen(l, 0))
        return false;
    *pointer = l->pointer;
    if (l->visible && !embedded_view(&l->front) && !game_menu_open(l->menu))
        *pointer = (LivePointer){0};
    return true;
}

void live_screen(Live *l, const uint8_t *indices, const uint32_t *colors)
{
    if (!l || !l->panel || (l->visible && !embedded_view(&l->front)) ||
        l->screen)
        return;
    make_overlay(l, l->next, indices, colors, false);
    pack_panel(l, l->next);
    l->screen = true;
    SDL_SignalSemaphore(l->submit);
}

static bool capture_overlay(Live *l, const uint8_t *palette)
{
    uint8_t indices[STUNT_FRAME_BYTES];
    StuntVideo video = {0};
    if ((vga_border(&l->front) && uc_mem_read(l->cpu, 0xa0000, indices, sizeof indices)) ||
        !stunt_video_set_palette(&video, palette))
        return false;
    memcpy(l->scheme, video.colors + 240, sizeof l->scheme);
    make_overlay(l, l->overlay, indices, video.colors, true);
    if (l->panel && !embedded_view(&l->front))
        pack_panel(l, l->overlay);
    return true;
}

bool live_drawing(const Live *l)
{
    return l && l->drawing;
}

/* The flip hook runs again after each guest interrupt. Consume the
   pending scene once and keep its inputs stable until the worker signals. */
bool live_submit(Live *l, SDL_Window *window, bool enhanced, const uint8_t *palette)
{
    if (l->drawing)
        return true;
    l->hud.active = false;
    if (!l->ready || !enhanced) {
        bool previous = l->visible;
        l->ready = l->visible = false;
        return previous;
    }
    l->ready = false;
    l->visible = false;
    finish_screen(l, -1);
    l->front = l->pending;
    film_layout(l->renderer, window, &l->front);
    if (!embedded_view(&l->front))
        l->pointer = (LivePointer){0};
    if (!allocate_frame(l)) {
        fprintf(stderr, "stunt-island: cannot allocate %dx%d frame\n", l->front.width, l->front.height);
        return true;
    }
    l->front_hud = l->hud.layer;
    if (!capture_overlay(l, palette))
        return true;
    l->drawing = true;
    SDL_SignalSemaphore(l->submit);
    return true;
}

void live_wait(Live *l)
{
    if (!SDL_WaitSemaphoreTimeout(l->done, 1))
        return;
    film_renderer_complete(l->renderer);
    l->drawing = false;
    l->visible = l->success;
    if (!l->visible)
        fprintf(stderr, "stunt-island: GL frame failed, showing VGA\n");
}

/* Run the full-resolution pass on the GL worker so the emulation
   thread can continue delivering sound interrupts. */
static void compose_pixels(Live *l)
{
    const LiveView *v = &l->front;
    /* Keep cockpit art and text on the original pixel grid, centered
       between the extra columns. */
    Cockpit panel = cockpit_view(v->left, v->top, v->right, v->bottom);
    int logical = STUNT_WIDTH + 2 * v->side;
    for (int y = 0; y < v->height; ++y) {
        int t = y * STUNT_HEIGHT / v->height;
        uint32_t *out = l->frame + (size_t)y * v->width;
        const uint32_t *overlay = l->overlay + t * STUNT_WIDTH;
        bool scene = y >= v->row_start && y < v->row_end;
        const uint8_t *row = scene ? l->rgba + (size_t)(v->row_end - 1 - y) * v->width * 4 : NULL;
        for (int x = 0; x < v->width; ++x) {
            int u = (int)((int64_t)x * logical / v->width) - v->side;
            uint32_t color = (unsigned)u < STUNT_WIDTH ? overlay[u] : 0;
            if (panel && (unsigned)u >= STUNT_WIDTH) {
                int d = u < 0 ? -u : u - STUNT_WIDTH + 1;
                uint8_t ink = cockpit_pixel(panel, u >= STUNT_WIDTH, d, t);
                if (ink)
                    color = l->scheme[ink - 240];
            }
            if (!color && row) {
                const uint8_t *p = row + 4 * x;
                color = 0xff000000u | p[0] << 16 | p[1] << 8 | p[2];
            }
            out[x] = color | 0xff000000u;
        }
    }
}

LiveFrame live_compose(Live *l, const uint8_t *indices, const uint32_t *colors)
{
    const LiveView *v = &l->front;
    if (l->visible && v->mirrored)
        return (LiveFrame){v->width, v->height, v->side, l->frame};
    make_overlay(l, l->next, indices, colors, l->visible);
    if (!l->visible)
        return (LiveFrame){STUNT_WIDTH, STUNT_HEIGHT, 0, l->next};
    /* Mouse, menu or palette updates can also arrive between flips. */
    if (memcmp(l->next, l->overlay, sizeof l->overlay) ||
        memcmp(l->scheme, colors + 240, sizeof l->scheme)) {
        memcpy(l->scheme, colors + 240, sizeof l->scheme);
        memcpy(l->overlay, l->next, sizeof l->overlay);
        compose_pixels(l);
    }
    return (LiveFrame){v->width, v->height, v->side, l->frame};
}

Live *live_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t base, uint16_t ss,
                  const Render *render, const char *directory, bool vr, GameMenu *menu)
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

    if (vr && !(l->panel = malloc(STUNT_FRAME_BYTES * 4))) {
        free(l);
        return NULL;
    }
    l->menu = menu;
    l->renderer = film_renderer_open(directory, vr, menu, image, size, ss);
    uint64_t angles = base + at + 8;
    if (!l->renderer || !hud_init(&l->hud, cpu, image, size, base, render->flip_entry, &map) ||
        !start_worker(l) ||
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
    hud_destroy(&l->hud, l->cpu);
    film_renderer_close(l->renderer);
    free(l->rgba);
    free(l->frame);
    free(l->panel);
    free(l);
}
