/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "cockpit.h"
#include "wide.h"
#include "scene.h"

#include <SDL3/SDL_stdinc.h>

#include <stdlib.h>
#include <string.h>

enum {
    MEMORY_SIZE = 1024 * 1024,
    PAGE_SIZE = 4096,
    WIDTH = 320,
    HEIGHT = 200,
    PASS_FAULT_LIMIT = 16
};

typedef struct {
    bool valid[2];
    int side, top, bottom;
    Cockpit panel;
    /* Left and right strips at the frame scale, WIDE_MAX_SIDE times the
       scale bytes per row. The left strip ends at the view's left edge and
       the right strip starts at its right edge. */
    uint8_t *pixels[2];
} Strips;

struct Wide {
    uc_engine *cpu;
    uc_hook hook, sky_hook, done_hook;
    Hires *hires;
    /* The scale of the strips: the --hires scale, or 1. */
    int scale;
    SceneMap map;
    uint16_t draw_buffer;
    int side, pass_left;
    uc_err pass_error;
    bool pending, passing, pass_started, pass_done, skip;
    bool service, in_live, live_if, live_returned;
    uint64_t pass_resume;
    uc_context *context, *live_context, *pass_context;
    uint8_t *memory, *hold;
    Strips drawn, frame;
};

static uint16_t guest_word(uc_engine *cpu, uint32_t segment, uint16_t offset)
{
    uint8_t bytes[2] = { 0, 0 };
    uc_mem_read(cpu, segment * 16 + offset, bytes, 2);
    return (uint16_t)(bytes[0] | bytes[1] << 8);
}

static uc_err put_word(uc_engine *cpu, uint32_t segment, uint16_t offset, int value)
{
    uint8_t bytes[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    return uc_mem_write(cpu, segment * 16 + offset, bytes, 2);
}

static uint16_t reg16(uc_engine *cpu, int reg)
{
    uint32_t value = 0;
    uc_reg_read(cpu, reg, &value);
    return (uint16_t)value;
}

/* Runs at 651c, before the camera setup. Takes the snapshot here, where
   the guest state is exact, and stops emulation for wide_run. */
static void on_camera_setup(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Wide *wide = user;
    /* A pass starts here. A pass that comes back here left the view and
       would go on to draw the next one. */
    if (wide->in_live) {
        wide->live_returned = true;
        uc_emu_stop(cpu);
        return;
    }
    if (wide->passing) {
        if (wide->service)
            return;
        if (wide->pass_started)
            uc_emu_stop(cpu);
        wide->pass_started = true;
        return;
    }
    if (wide->skip) {
        wide->skip = false;
        return;
    }
    if (!wide->side)
        return;
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    int left = guest_word(cpu, ds, wide->map.left);
    int right = guest_word(cpu, ds, wide->map.right);
    wide->drawn.panel = cockpit_view(left, guest_word(cpu, ds, wide->map.top),
                                     right, guest_word(cpu, ds, wide->map.bottom));
    if (left || (right != WIDTH - 1 && wide->drawn.panel != COCKPIT_AIRLINER))
        return;
    if (uc_context_save(cpu, wide->context) != UC_ERR_OK ||
        uc_mem_read(cpu, 0, wide->memory, MEMORY_SIZE) != UC_ERR_OK)
        return;
    wide->pending = true;
    uc_emu_stop(cpu);
}

static uc_err renderer_clip(uc_engine *cpu, const SceneMap *map,
                            uint16_t renderer, int left, int right)
{
    uc_err error = put_word(cpu, renderer, map->clip_left, left);
    if (error == UC_ERR_OK)
        error = put_word(cpu, renderer, map->clip_right, right);
    return error;
}

/* Once the background is in place, restrict the scene to the strip. */
static void on_sky_done(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Wide *wide = user;
    if (wide_in_pass(wide)) {
        uint16_t ds = reg16(cpu, UC_X86_REG_DS);
        uint16_t renderer = guest_word(cpu, ds, wide->map.renderer);
        wide->pass_error = renderer_clip(cpu, &wide->map, renderer, wide->pass_left,
                                         wide->pass_left + wide->drawn.side - 1);
        if (wide->pass_error != UC_ERR_OK)
            uc_emu_stop(cpu);
    }
}

/* Stops at the end of the scene traversal, including on cached blocks. */
static void on_scene_done(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Wide *wide = user;
    if (wide->passing && !wide->in_live) {
        wide->pass_done = true;
        uc_emu_stop(cpu);
    }
}

/* Keep translations for unchanged code pages. When swapping, save the
   displaced image in the same buffer for the return trip. */
static uc_err restore_memory(uc_engine *cpu, uint8_t *image, bool swap)
{
    uint8_t page[PAGE_SIZE];
    for (uint32_t address = 0; address < MEMORY_SIZE; address += PAGE_SIZE) {
        uc_err error = uc_mem_read(cpu, address, page, sizeof(page));
        if (error != UC_ERR_OK)
            return error;
        if (memcmp(page, image + address, sizeof(page)) == 0)
            continue;
        error = uc_mem_write(cpu, address, image + address, sizeof(page));
        if (error != UC_ERR_OK)
            return error;
        if (swap)
            memcpy(image + address, page, sizeof(page));
    }
    return UC_ERR_OK;
}

static uc_err restore_guest(Wide *wide, uc_engine *cpu)
{
    uc_err error = restore_memory(cpu, wide->memory, false);
    if (error == UC_ERR_OK)
        error = uc_context_restore(cpu, wide->context);
    return error;
}

static uc_err remember_if(Wide *wide, uc_engine *cpu)
{
    uint32_t flags;
    uc_err error = uc_reg_read(cpu, UC_X86_REG_EFLAGS, &flags);
    if (error == UC_ERR_OK)
        wide->live_if = (flags & 0x200) != 0;
    return error;
}

/* Services the guest parked at camera setup, then returns to the pass. */
static uc_err with_live(Wide *wide, uc_engine *cpu, WideLive live, void *user)
{
    uc_err error = uc_context_save(cpu, wide->pass_context);
    if (error == UC_ERR_OK)
        error = restore_memory(cpu, wide->hold, true);
    if (error == UC_ERR_OK)
        error = uc_context_restore(cpu, wide->live_context);
    if (error != UC_ERR_OK)
        return error;
    wide->in_live = true;
    wide->live_returned = false;
    error = live(user, cpu, wide->map.camera_setup);
    wide->in_live = false;
    if (error == UC_ERR_OK)
        error = remember_if(wide, cpu);
    if (error == UC_ERR_OK)
        error = uc_context_save(cpu, wide->live_context);
    if (error == UC_ERR_OK)
        error = restore_memory(cpu, wide->hold, true);
    if (error == UC_ERR_OK)
        error = uc_context_restore(cpu, wide->pass_context);
    return error;
}

/* Keep the projection aligned with the main view. The sky's fallback
   color assumes the clip contains the projection center, so include
   the center while drawing the background, then clip to the strip. */
static uc_err run_pass(Wide *wide, uc_engine *cpu, int which, WideFault fault, WideLive live,
                       void *user, bool *drawn)
{
    *drawn = false;
    const SceneMap *map = &wide->map;
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    uint16_t renderer = guest_word(cpu, ds, map->renderer);
    int side = wide->drawn.side;
    int center_x = (int16_t)guest_word(cpu, renderer, map->center_x);
    int left = which == 0 ? 0 : WIDTH - side;
    int right = left + side - 1;
    int center = which == 0 ? center_x + side : center_x - side;
    int reach = SDL_max(right - center, center - left);
    if (reach > 255)
        return UC_ERR_OK;
    if (wide->hires && !hires_pass_begin(wide->hires, left, side))
        return UC_ERR_OK;

    /* The VGA driver clips the resulting spans to the strip throughout. */
    uc_err error = put_word(cpu, ds, map->left, left);
    if (error == UC_ERR_OK)
        error = put_word(cpu, ds, map->right, right);
    if (error == UC_ERR_OK)
        error = renderer_clip(cpu, map, renderer, SDL_min(left, center), SDL_max(right, center));
    if (error == UC_ERR_OK)
        error = put_word(cpu, renderer, map->center_x, center);
    if (error == UC_ERR_OK)
        error = put_word(cpu, ds, map->frustum_x, reach << 8);

    uint64_t start = map->camera_setup;
    wide->pass_left = left;
    wide->pass_error = UC_ERR_OK;
    wide->pass_started = false;
    for (int faults = 0; error == UC_ERR_OK;) {
        wide->pass_done = false;
        error = uc_emu_start(cpu, start, MEMORY_SIZE, 0, 0);
        if (error == UC_ERR_OK)
            error = wide->pass_error;
        if (error != UC_ERR_OK)
            break;
        if (wide->service) {
            wide->service = false;
            error = with_live(wide, cpu, live, user);
            start = wide->pass_resume;
            continue;
        }
        if (wide->pass_done) {
            *drawn = true;
            break;
        }
        if (faults == PASS_FAULT_LIMIT || !fault || !fault(user, cpu, &start))
            break;
        ++faults;
    }
    if (error != UC_ERR_OK || !*drawn)
        return error;

    int top = SDL_max(0, wide->drawn.top);
    int bottom = SDL_min(HEIGHT - 1, wide->drawn.bottom);
    uint8_t *pixels = wide->drawn.pixels[which];
    if (wide->hires) {
        hires_pass_end(wide->hires, top, bottom, pixels,
                       (size_t)WIDE_MAX_SIDE * wide->scale);
        return UC_ERR_OK;
    }
    uint16_t buffer = guest_word(cpu, ds, wide->draw_buffer);
    for (int y = top; y <= bottom && error == UC_ERR_OK; ++y)
        error = uc_mem_read(cpu, (uint32_t)buffer * 16 + (uint32_t)y * WIDTH + left,
                            pixels + y * WIDE_MAX_SIDE, (size_t)side);
    return error;
}

uc_err wide_run(Wide *wide, uc_engine *cpu, WideFault fault, WideLive live, void *user,
              uint64_t *resume)
{
    wide->pending = false;
    uc_err error = restore_guest(wide, cpu);
    if (error != UC_ERR_OK)
        return error;
    memcpy(wide->hold, wide->memory, MEMORY_SIZE);
    error = uc_context_save(cpu, wide->live_context);
    if (error != UC_ERR_OK)
        return error;
    error = remember_if(wide, cpu);
    if (error != UC_ERR_OK)
        return error;
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    /* The airliner center is x=156. Its right frustum reaches four
       pixels farther than the other cockpits at the same width. */
    wide->drawn.side = wide->drawn.panel == COCKPIT_AIRLINER
        ? SDL_min(wide->side, 255 - (WIDTH - 1 - 156)) : wide->side;
    wide->drawn.top = (int16_t)guest_word(cpu, ds, wide->map.top);
    wide->drawn.bottom = (int16_t)guest_word(cpu, ds, wide->map.bottom);

    wide->drawn.valid[0] = wide->drawn.valid[1] = false;
    wide->passing = true;
    for (int which = 0; which < 2 && error == UC_ERR_OK; ++which) {
        bool drawn = false;
        error = run_pass(wide, cpu, which, fault, live, user, &drawn);
        /* Undoes a pass that did not finish. */
        if (wide->hires)
            hires_pass_end(wide->hires, 0, 0, NULL, 0);
        wide->drawn.valid[which] = drawn;
        if (which == 0 && error == UC_ERR_OK)
            error = restore_guest(wide, cpu);
    }
    wide->passing = false;

    if (error == UC_ERR_OK)
        error = restore_memory(cpu, wide->hold, false);
    if (error == UC_ERR_OK)
        error = uc_context_restore(cpu, wide->live_context);

    wide->skip = true;
    *resume = wide->map.camera_setup;
    return error;
}

bool wide_flip_done(Wide *wide)
{
    bool changed = wide->frame.valid[0] || wide->frame.valid[1] ||
                   wide->drawn.valid[0] || wide->drawn.valid[1];
    Strips frame = wide->frame;
    wide->frame = wide->drawn;
    wide->drawn = frame;
    wide->drawn.valid[0] = wide->drawn.valid[1] = false;
    return changed;
}

void wide_compose(const Wide *wide, const uint8_t *center, uint8_t *out)
{
    const Strips *frame = &wide->frame;
    size_t k = (size_t)wide->scale;
    size_t side = (size_t)wide_side(wide) * k, width = WIDTH * k, stride = width + 2 * side;
    Cockpit panel = frame->valid[0] || frame->valid[1] ? frame->panel : COCKPIT_NONE;
    size_t strip_pitch = WIDE_MAX_SIDE * k;
    /* After a resize the strips can be narrower or wider than the frame's
       sides. The left strip stays aligned to the view's left edge. */
    size_t count = (size_t)SDL_min(wide->side, frame->side) * k;
    size_t first = (size_t)SDL_max(frame->top, 0) * k;
    size_t last = (size_t)(SDL_min(frame->bottom, HEIGHT - 1) + 1) * k;
    for (size_t y = 0; y < HEIGHT * k; ++y) {
        uint8_t *row = out + y * stride;
        memset(row, 0, side);
        memcpy(row + side, center + y * width, width);
        memset(row + side + width, 0, side);
        if (y >= first && y < last) {
            const uint8_t *left = frame->pixels[0] + y * strip_pitch;
            const uint8_t *right = frame->pixels[1] + y * strip_pitch;
            if (frame->valid[0])
                memcpy(row + side - count, left + (size_t)frame->side * k - count, count);
            if (frame->valid[1])
                memcpy(row + side + width, right, count);
        }
        if (panel) {
            for (size_t x = 0; x < side; ++x) {
                uint8_t left = cockpit_pixel(panel, false, x / k + 1, y / k);
                uint8_t right = cockpit_pixel(panel, true, x / k + 1, y / k);
                if (left)
                    row[side - x - 1] = left;
                if (right)
                    row[side + width + x] = right;
            }
        }
    }
}

void wide_set_side(Wide *wide, int side)
{
    wide->side = SDL_clamp(side, 0, WIDE_MAX_SIDE);
}

int wide_side(const Wide *wide)
{
    const Strips *frame = &wide->frame;
    if (frame->panel == COCKPIT_AIRLINER && (frame->valid[0] || frame->valid[1]))
        return SDL_min(wide->side, frame->side);
    return wide->side;
}

bool wide_in_pass(const Wide *wide)
{
    return wide && wide->passing && !wide->in_live;
}

bool wide_in_live(const Wide *wide)
{
    return wide && wide->in_live;
}

bool wide_live_if(const Wide *wide)
{
    return wide && wide->live_if;
}

bool wide_live_returned(const Wide *wide)
{
    return wide->live_returned;
}

void wide_request_service(Wide *wide, uint64_t resume)
{
    wide->service = true;
    wide->pass_resume = resume;
}

void wide_cancel_pending(Wide *wide)
{
    if (wide)
        wide->pending = false;
}

bool wide_pending(const Wide *wide)
{
    return wide && wide->pending;
}

void wide_reset(Wide *wide)
{
    wide->pending = wide->skip = false;
    memset(&wide->drawn.valid, 0, sizeof(wide->drawn.valid));
    memset(&wide->frame.valid, 0, sizeof(wide->frame.valid));
}

static void free_wide(Wide *wide)
{
    for (int which = 0; which < 2; ++which) {
        free(wide->drawn.pixels[which]);
        free(wide->frame.pixels[which]);
    }
    if (wide->context)
        uc_context_free(wide->context);
    if (wide->live_context)
        uc_context_free(wide->live_context);
    if (wide->pass_context)
        uc_context_free(wide->pass_context);
    free(wide->memory);
    free(wide->hold);
    free(wide);
}

Wide *wide_create(uc_engine *cpu, const uint8_t *image, size_t size, uint32_t image_address,
                  const Render *render, Hires *hires)
{
    if (!render->active)
        return NULL;
    Wide *wide = calloc(1, sizeof(*wide));
    if (!wide)
        return NULL;
    wide->cpu = cpu;
    wide->hires = hires;
    wide->scale = hires ? hires_scale(hires) : 1;
    wide->draw_buffer = render->draw_buffer;
    wide->memory = malloc(MEMORY_SIZE);
    wide->hold = malloc(MEMORY_SIZE);
    bool ok = wide->memory && wide->hold;
    size_t strip = (size_t)HEIGHT * WIDE_MAX_SIDE * wide->scale * wide->scale;
    for (int which = 0; which < 2 && ok; ++which) {
        wide->drawn.pixels[which] = malloc(strip);
        wide->frame.pixels[which] = malloc(strip);
        ok = wide->drawn.pixels[which] && wide->frame.pixels[which];
    }
    if (!ok || !scene_find(image, size, image_address, &wide->map) ||
        uc_context_alloc(cpu, &wide->context) != UC_ERR_OK ||
        uc_context_alloc(cpu, &wide->live_context) != UC_ERR_OK ||
        uc_context_alloc(cpu, &wide->pass_context) != UC_ERR_OK) {
        free_wide(wide);
        return NULL;
    }
    if (uc_hook_add(cpu, &wide->hook, UC_HOOK_CODE, on_camera_setup, wide,
                    wide->map.camera_setup, wide->map.camera_setup) != UC_ERR_OK) {
        free_wide(wide);
        return NULL;
    }
    if (uc_hook_add(cpu, &wide->sky_hook, UC_HOOK_CODE, on_sky_done, wide,
                    wide->map.sky_done, wide->map.sky_done) != UC_ERR_OK) {
        uc_hook_del(cpu, wide->hook);
        free_wide(wide);
        return NULL;
    }
    if (uc_hook_add(cpu, &wide->done_hook, UC_HOOK_CODE, on_scene_done, wide,
                    wide->map.scene_done, wide->map.scene_done) != UC_ERR_OK) {
        uc_hook_del(cpu, wide->sky_hook);
        uc_hook_del(cpu, wide->hook);
        free_wide(wide);
        return NULL;
    }
    return wide;
}

void wide_destroy(Wide *wide)
{
    if (!wide)
        return;
    uc_hook_del(wide->cpu, wide->hook);
    uc_hook_del(wide->cpu, wide->sky_hook);
    uc_hook_del(wide->cpu, wide->done_hook);
    free_wide(wide);
}
