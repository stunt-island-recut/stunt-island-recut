/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "cockpit.h"
#include "live.h"
#include "scene.h"
#include "signature.h"
#include "video.h"

#include <EGL/egl.h>
#include <GL/glx.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 686c, after camera setup has applied the selected look direction,
   including the special tracking view. */
static const Signature attitude = SIGNATURE(
    0x81, 0xc6, 0x00, 0x80, 0xf7, 0xdd, 0xf7, 0xdb,
    0x53, 0x55, 0x9a, ANY, ANY, ANY, ANY);

/* The game's clock runs at 50 Hz, see 1000:998c. Times are in nanoseconds. */
#define STEP_TICK 20e6
#define STEP_LOST 150e6
enum { LIVE_STEPS = 6 };

typedef struct {
    LiveView view;
    double at;
} LiveStep;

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
    LiveStep steps[LIVE_STEPS]; /* The last ones, without a cut between them */
    int step_count;
    double delay;
    LivePointer pointer;
    bool started, oriented, ready, visible;
    HudLayer front_hud;
    uint8_t *panel, *rgba;
    uint32_t *frame;
    size_t capacity;
    int *columns, column_capacity; /* The guest column of each pixel column */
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

static void complete(Live *l)
{
    film_renderer_complete(l->renderer);
    l->drawing = false;
    l->visible = l->success;
    if (!l->visible)
        fprintf(stderr, "stunt-island: GL frame failed, showing VGA\n");
}

void live_reset(Live *l)
{
    if (l)
        finish_screen(l, -1);
    if (live_drawing(l)) {
        SDL_WaitSemaphore(l->done);
        complete(l);
    }
    if (l) {
        l->step_count = 0;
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
    if (l->front.width > l->column_capacity) {
        int *columns = realloc(l->columns, l->front.width * sizeof *columns);
        if (!columns)
            return false;
        l->columns = columns;
        l->column_capacity = l->front.width;
    }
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

static bool make_front_overlay(Live *l, const uint8_t *palette)
{
    uint8_t indices[STUNT_FRAME_BYTES];
    StuntVideo video = {0};
    if ((vga_border(&l->front) && uc_mem_read(l->cpu, 0xa0000, indices, sizeof indices)) ||
        !stunt_video_set_palette(&video, palette))
        return false;
    memcpy(l->scheme, video.colors + 240, sizeof l->scheme);
    make_overlay(l, l->next, indices, video.colors, true);
    return true;
}

bool live_drawing(const Live *l)
{
    return l && l->drawing;
}

/* The steps of the game */

static int32_t field(const uint8_t *record, int at)
{
    return (int32_t)(record[at] | record[at + 1] << 8 | record[at + 2] << 16 |
                     (uint32_t)record[at + 3] << 24);
}

static uint16_t angle(const uint8_t *record, int at)
{
    return record[at] | record[at + 1] << 8;
}

static void put(uint8_t *record, int at, uint32_t value, int bytes)
{
    for (int i = 0; i < bytes; ++i)
        record[at + i] = value >> 8 * i;
}

/* Positions are 16.16 numbers at 4, 8 and 12. Angles at 16, 18 and 20 are
   parts of a circle. */
enum { JUMP = 16 << 16, TURN = 0x2000 };

static bool near_angle(uint16_t a, uint16_t b)
{
    return abs((int16_t)(b - a)) < TURN;
}

/* Whether an object went from one place to the other, rather than being put there */
static bool moved(const uint8_t *a, const uint8_t *b)
{
    if (memcmp(a, b, 4))
        return false;
    for (int at = 4; at < 16; at += 4)
        if (llabs((int64_t)field(b, at) - field(a, at)) > JUMP)
            return false;
    return near_angle(angle(a, 16), angle(b, 16)) && near_angle(angle(a, 18), angle(b, 18)) &&
           near_angle(angle(a, 20), angle(b, 20));
}

/* The same camera, without a cut or a look to another side */
static bool same_camera(const LiveView *a, const LiveView *b)
{
    return a->count == b->count && a->eye == b->eye && a->left == b->left && a->top == b->top &&
           a->right == b->right && a->bottom == b->bottom && a->cx == b->cx && a->cy == b->cy &&
           moved(a->objects[a->eye], b->objects[b->eye]) && near_angle(a->yaw, b->yaw) &&
           near_angle(a->pitch, b->pitch) && near_angle(a->roll, b->roll);
}

static uint16_t between(uint16_t a, uint16_t b, double part)
{
    return a + (int)lround((int16_t)(b - a) * part);
}

/* What the game counts, such as time, stays that of the first step. */
static LiveView blend(const LiveView *a, const LiveView *b, double part)
{
    LiveView v = *a;
    v.yaw = between(a->yaw, b->yaw, part);
    v.pitch = between(a->pitch, b->pitch, part);
    v.roll = between(a->roll, b->roll, part);
    v.focal = a->focal + (b->focal - a->focal) * (float)part;
    for (unsigned i = 0; i < v.count; ++i) {
        const uint8_t *from = a->objects[i], *to = b->objects[i];
        if (!moved(from, to))
            continue;
        for (int at = 4; at < 16; at += 4) {
            int64_t d = (int64_t)field(to, at) - field(from, at);
            put(v.objects[i], at, (uint32_t)(field(from, at) + llround((double)d * part)), 4);
        }
        for (int at = 16; at < 22; at += 2)
            put(v.objects[i], at, between(angle(from, at), angle(to, at), part), 2);
    }
    return v;
}

/* A step is as long as the game says, in whole ticks of its clock, but arrives
   whenever the game has computed it. So the steps have their own line of time,
   which follows the clock slowly. The view is shown late enough for the next
   step to be there, in general. */
static void add_step(Live *l, uint64_t now)
{
    LiveView *v = &l->pending;
    LiveStep *last = l->step_count ? &l->steps[l->step_count - 1] : NULL;
    unsigned ticks = last ? (uint16_t)(v->time - last->view.time) : 0;
    if (last && !ticks) {
        v->spin = last->view.spin;
        last->view = *v;
        return;
    }
    v->spin = last ? (uint16_t)(v->propeller - last->view.propeller) : 0;
    double at = now;
    if (last) {
        double next = last->at + ticks * STEP_TICK;
        if (fabs((double)now - next) < STEP_LOST) {
            at = next + ((double)now - next) / 16;
            double needed = (double)now - last->at;
            l->delay = needed > l->delay ? needed : l->delay + (needed - l->delay) / 64;
        } else {
            l->delay = STEP_TICK;
        }
        if (at <= last->at || !same_camera(&last->view, v))
            l->step_count = 0;
    } else {
        l->delay = STEP_TICK;
    }
    if (l->step_count == LIVE_STEPS)
        memmove(l->steps, l->steps + 1, --l->step_count * sizeof *l->steps);
    l->steps[l->step_count++] = (LiveStep){*v, at};
}

static LiveView shown_view(const Live *l, uint64_t now)
{
    const LiveStep *s = l->steps;
    int last = l->step_count - 1;
    double at = (double)now - l->delay;
    if (!film_smooth(l->renderer) || at >= s[last].at)
        return s[last].view;
    for (int i = last - 1; i >= 0; --i)
        if (at >= s[i].at)
            return blend(&s[i].view, &s[i + 1].view, (at - s[i].at) / (s[i + 1].at - s[i].at));
    return s[0].view;
}

/* A flip without a view is one of the 2D screens. */
bool live_step(Live *l, bool enhanced, uint64_t now)
{
    l->hud.active = false;
    if (l->ready && enhanced) {
        l->ready = false;
        add_step(l, now);
        l->front_hud = l->hud.layer;
        return false;
    }
    if (l->drawing) {
        SDL_WaitSemaphore(l->done);
        complete(l);
    }
    bool previous = l->visible;
    l->ready = l->visible = false;
    l->step_count = 0;
    return previous;
}

void live_draw(Live *l, SDL_Window *window, const uint8_t *palette, uint64_t now)
{
    if (l->drawing || !l->step_count)
        return;
    LiveView view = shown_view(l, now);
    film_layout(l->renderer, window, &view);
    view.mirrored = l->front.mirrored;
    /* A headset needs each of its frames. */
    bool same = l->visible && !l->panel && !memcmp(&view, &l->front, sizeof view);
    finish_screen(l, -1);
    l->front = view;
    if (!embedded_view(&l->front))
        l->pointer = (LivePointer){0};
    if (!allocate_frame(l)) {
        fprintf(stderr, "stunt-island: cannot allocate %dx%d frame\n", view.width, view.height);
        l->visible = false;
        return;
    }
    if (!make_front_overlay(l, palette)) {
        l->visible = false;
        return;
    }
    if (same && !memcmp(l->next, l->overlay, sizeof l->overlay))
        return;
    memcpy(l->overlay, l->next, sizeof l->overlay);
    if (l->panel && !embedded_view(&l->front))
        pack_panel(l, l->overlay);
    l->drawing = true;
    SDL_SignalSemaphore(l->submit);
}

bool live_finish(Live *l)
{
    if (!live_drawing(l) || !SDL_TryWaitSemaphore(l->done))
        return false;
    complete(l);
    return true;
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
    int left = 0, right = 0; /* The columns of the guest's frame */
    for (int x = 0; x < v->width; ++x) {
        int u = (int)((int64_t)x * logical / v->width) - v->side;
        l->columns[x] = u;
        left += u < 0;
        right += u < STUNT_WIDTH;
    }
    int above = -1;
    bool inked = false;
    for (int y = 0; y < v->height; ++y) {
        int t = y * STUNT_HEIGHT / v->height;
        uint32_t *out = l->frame + (size_t)y * v->width;
        const uint32_t *overlay = l->overlay + t * STUNT_WIDTH;
        if (y >= v->row_start && y < v->row_end) {
            const uint8_t *row = l->rgba + (size_t)(v->row_end - 1 - y) * v->width * 4;
            for (int x = 0; x < v->width; ++x) {
                const uint8_t *p = row + 4 * x;
                out[x] = 0xff000000u | p[0] << 16 | p[1] << 8 | p[2];
            }
        } else {
            for (int x = 0; x < v->width; ++x)
                out[x] = 0xff000000u;
        }
        if (t != above) {
            above = t;
            inked = false;
            for (int u = 0; u < STUNT_WIDTH && !inked; ++u)
                inked = overlay[u];
        }
        for (int x = left; inked && x < right; ++x) {
            uint32_t color = overlay[l->columns[x]];
            if (color)
                out[x] = color | 0xff000000u;
        }
        for (int x = panel ? 0 : v->width; x < v->width; ++x) {
            if (x == left)
                x = right;
            if (x >= v->width)
                break;
            int u = l->columns[x];
            int d = u < 0 ? -u : u - STUNT_WIDTH + 1;
            uint8_t ink = cockpit_pixel(panel, u >= STUNT_WIDTH, d, t);
            if (ink && l->scheme[ink - 240])
                out[x] = l->scheme[ink - 240] | 0xff000000u;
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
    free(l->columns);
    free(l->panel);
    free(l);
}
