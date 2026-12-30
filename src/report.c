/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "report.h"
#include "scene.h"
#include "signature.h"

#include <SDL3/SDL_stdinc.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

/* The offsets in the comments are in the original release, where the main
   code segment is 1000h and the main data segment is 2486h. */

/* af3e: the main loop. Without a key waiting it calls the idle handler
   [350a]; a key goes to the key handler [350c]. Each mode installs its own
   pair, so the pair names the mode. */
static const Signature dispatch = SIGNATURE(
    0xff, 0x16, ANY, ANY,                     /* afaf: call [key handler] */
    0xeb, ANY,                                /* jmp loop */
    0xff, 0x16, ANY, ANY,                     /* afb5: call [idle handler] */
    0xe8);                                    /* call */
enum { DISPATCH_KEY = 2, DISPATCH_HOOK = 6, DISPATCH_IDLE = 8 };

/* 6833: the look direction, 0 ahead, 1 left, 2 right, 3 behind, and 4 a
   view chosen elsewhere. */
static const Signature look = SIGNATURE(
    0x8b, 0x74, 0x14,                         /* mov si,[si+14h] */
    0xa0, ANY, ANY,                           /* mov al,[look] */
    0x84, 0xc0, 0x74, ANY, 0xfe, 0xc8, 0x74, ANY, 0xfe, 0xc8, 0x74);
enum { LOOK_OFFSET = 4 };

typedef struct {
    uint16_t handler;
    const char *name;
} HandlerName;

/* Handlers of the original release, named after the screens where they
   were seen. Several screens share a handler, so the pair names the
   mode. */
static const HandlerName original_idle[] = {
    { 0x2ef3, "intro reel" },
    { 0x8780, "screen" },               /* flips the draw buffer when it changed */
    { 0x10f8, "animated screen" },      /* island menu animations, then 8780 */
    { 0x4a65, "speaking screen" },      /* plays the voice clip list, then 8780 */
    { 0x40a3, "stunt coordinator" },
    { 0xe46a, "set design" },
    { 0x3c9a, "scouting flight" },
    { 0x464e, "stunt flight" },
    { 0x32cd, "theatre playback" },
    { 0x18ab, "editing room playback" },
};

static const HandlerName original_key[] = {
    { 0x2f26, "intro reel" },
    { 0xbde0, "buttons" },              /* stores the key for the screen's buttons */
    { 0x9c39, "yes/no box" },
    { 0x9c43, "message box" },
    { 0x2fbd, "escape cancels" },
    { 0x0c10, "file box" },
    { 0x36e2, "aircraft list" },
    { 0x41cd, "stunt list" },
    { 0x3cf1, "scouting flight" },
    { 0x4683, "stunt flight" },
    { 0x33aa, "theatre playback" },
    { 0x1841, "editing room playback" },
};
enum { ORIGINAL_DISPATCH = 0xafb5 };

typedef struct {
    uint16_t scene, object, index, look, zoom;
    uint16_t left, top, right, bottom, center_x, center_y;
} ViewState;

struct Report {
    uc_engine *cpu;
    uc_hook dispatch_hook, view_hook;
    int level;
    bool original;
    uint64_t now;
    uint16_t key_handler, idle_handler;
    uint16_t zooms, objects, global_zoom, look;
    SceneMap map;
    uint16_t last_idle, last_key;
    bool mode_known;
    ViewState last_view;
    bool view_known;
    unsigned views;
    uint64_t next_summary;
};

static uint16_t image_word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | image[offset + 1] << 8);
}

static uint16_t guest_word(uc_engine *cpu, uint32_t segment, uint16_t offset)
{
    uint8_t bytes[2] = { 0, 0 };
    uc_mem_read(cpu, segment * 16 + offset, bytes, 2);
    return (uint16_t)(bytes[0] | bytes[1] << 8);
}

static uint32_t guest_dword(uc_engine *cpu, uint32_t segment, uint16_t offset)
{
    return guest_word(cpu, segment, offset) |
           (uint32_t)guest_word(cpu, segment, (uint16_t)(offset + 2)) << 16;
}

static uint16_t reg16(uc_engine *cpu, int reg)
{
    uint32_t value = 0;
    uc_reg_read(cpu, reg, &value);
    return (uint16_t)value;
}

static void stamp(const Report *report)
{
    printf("[%7.2f] ", (double)report->now / 1e9);
}

static const char *handler_name(const Report *report, const HandlerName *names, size_t count,
                                uint16_t handler)
{
    for (size_t index = 0; report->original && index < count; ++index) {
        if (names[index].handler == handler)
            return names[index].name;
    }
    return "?";
}

static void on_dispatch(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Report *report = user;
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    uint16_t idle = guest_word(cpu, ds, report->idle_handler);
    uint16_t key = guest_word(cpu, ds, report->key_handler);
    if (report->mode_known && idle == report->last_idle && key == report->last_key)
        return;
    report->mode_known = true;
    report->last_idle = idle;
    report->last_key = key;
    uint16_t cs = reg16(cpu, UC_X86_REG_CS);
    stamp(report);
    printf("mode: idle %04x:%04x %s, key %04x:%04x %s\n",
           cs, idle, handler_name(report, original_idle, SDL_arraysize(original_idle), idle),
           cs, key, handler_name(report, original_key, SDL_arraysize(original_key), key));
    fflush(stdout);
}

static const char *look_name(uint16_t look)
{
    static const char *names[] = { "ahead", "left", "right", "behind" };
    return look < 4 ? names[look] : "other";
}

static double degrees(uint16_t angle)
{
    return angle * (360.0 / 65536.0);
}

static void on_view(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Report *report = user;
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    uint16_t scene = reg16(cpu, UC_X86_REG_BX);
    uint16_t index = reg16(cpu, UC_X86_REG_AX);
    uint16_t slot = (uint16_t)(scene + 2 * index);
    ViewState state = {
        .scene = scene,
        .index = index,
        .object = guest_word(cpu, ds, (uint16_t)(slot + report->objects)),
        .zoom = guest_word(cpu, ds, (uint16_t)(slot + report->zooms)),
        .look = guest_word(cpu, ds, report->look) & 0xff,
        .left = guest_word(cpu, ds, report->map.left),
        .top = guest_word(cpu, ds, report->map.top),
        .right = guest_word(cpu, ds, report->map.right),
        .bottom = guest_word(cpu, ds, report->map.bottom),
    };
    uint16_t renderer = guest_word(cpu, ds, report->map.renderer);
    state.center_x = guest_word(cpu, renderer, report->map.center_x);
    state.center_y = guest_word(cpu, renderer, report->map.center_y);
    ++report->views;

    ViewState *last = &report->last_view;
    if (!report->view_known || state.scene != last->scene || state.index != last->index ||
        state.object != last->object || state.zoom != last->zoom || state.look != last->look ||
        state.left != last->left || state.top != last->top || state.right != last->right ||
        state.bottom != last->bottom || state.center_x != last->center_x ||
        state.center_y != last->center_y) {
        stamp(report);
        printf("view: scene %04x camera %u (object %04x) look %s zoom %04x*%04x "
               "viewport %d,%d-%d,%d center %d,%d\n",
               scene, index, state.object, look_name(state.look), state.zoom,
               guest_word(cpu, ds, report->global_zoom),
               (int16_t)state.left, (int16_t)state.top, (int16_t)state.right,
               (int16_t)state.bottom, (int16_t)state.center_x, (int16_t)state.center_y);
        fflush(stdout);
        *last = state;
        report->view_known = true;
    }

    if (report->level < 2 || report->now < report->next_summary)
        return;
    uint64_t elapsed = report->now + UINT64_C(1000000000) - report->next_summary;
    report->next_summary = report->now + UINT64_C(1000000000);
    /* Camera object: 16.16 fixed-point x, y, z at +4, angles at +10h, +12h,
       and +14h. */
    uint16_t object = state.object;
    stamp(report);
    printf("camera: %.1f views/s eye %.2f,%.2f,%.2f angles %.1f,%.1f,%.1f\n",
           report->views * 1e9 / (double)elapsed,
           (int32_t)guest_dword(cpu, ds, (uint16_t)(object + 4)) / 65536.0,
           (int32_t)guest_dword(cpu, ds, (uint16_t)(object + 8)) / 65536.0,
           (int32_t)guest_dword(cpu, ds, (uint16_t)(object + 12)) / 65536.0,
           degrees(guest_word(cpu, ds, (uint16_t)(object + 0x10))),
           degrees(guest_word(cpu, ds, (uint16_t)(object + 0x12))),
           degrees(guest_word(cpu, ds, (uint16_t)(object + 0x14))));
    fflush(stdout);
    report->views = 0;
}

Report *report_create(uc_engine *cpu, const uint8_t *image, size_t size,
                      uint32_t image_address, int level)
{
    size_t dispatch_at, look_at;
    SceneMap map;
    if (!signature_find_unique(image, size, &dispatch, &dispatch_at) ||
        !signature_find_unique(image, size, &look, &look_at) ||
        !scene_find(image, size, image_address, &map) ||
        !scene_find_camera(image, size, &map))
        return NULL;

    Report *report = calloc(1, sizeof(*report));
    if (!report)
        return NULL;
    report->cpu = cpu;
    report->level = level;
    report->original = dispatch_at + DISPATCH_HOOK == ORIGINAL_DISPATCH;
    report->key_handler = image_word(image, dispatch_at + DISPATCH_KEY);
    report->idle_handler = image_word(image, dispatch_at + DISPATCH_IDLE);
    report->zooms = map.zooms;
    report->objects = map.objects;
    report->global_zoom = map.global_zoom;
    report->look = image_word(image, look_at + LOOK_OFFSET);
    report->map = map;

    uint64_t dispatch_address = image_address + dispatch_at + DISPATCH_HOOK;
    uint64_t view_address = map.view;
    if (uc_hook_add(cpu, &report->dispatch_hook, UC_HOOK_CODE, on_dispatch, report,
                    dispatch_address, dispatch_address) != UC_ERR_OK) {
        free(report);
        return NULL;
    }
    if (uc_hook_add(cpu, &report->view_hook, UC_HOOK_CODE, on_view, report,
                    view_address, view_address) != UC_ERR_OK) {
        uc_hook_del(cpu, report->dispatch_hook);
        free(report);
        return NULL;
    }
    return report;
}

void report_destroy(Report *report)
{
    if (!report)
        return;
    uc_hook_del(report->cpu, report->dispatch_hook);
    uc_hook_del(report->cpu, report->view_hook);
    free(report);
}

void report_set_time(Report *report, uint64_t guest_ns)
{
    if (report)
        report->now = guest_ns;
}
