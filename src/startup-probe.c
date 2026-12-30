/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#define _GNU_SOURCE
#include "app_icon.h"
#include "game_data.h"
#include "controls.h"
#include "dos.h"
#include "flight.h"
#include "mz.h"
#include "midi.h"
#include "hires.h"
#include "live.h"
#include "launch.h"
#include "render.h"
#include "report.h"
#include "signature.h"
#include "sound.h"
#include "video.h"
#include "wide.h"

#include <SDL3/SDL.h>
#include "cpu.h"
#include "user_dirs.h"
#include "startup_report.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

extern char **environ;

enum {
    REAL_MODE_SIZE = 1024 * 1024,
    LOAD_SEGMENT = 0x1000,
    CONVENTIONAL_END = 0xa000,
    SNAPSHOT_INSTRUCTION_LIMIT = 150000000
};

typedef enum { QUICK_NONE, QUICK_SAVE, QUICK_LOAD } QuickAction;

/* One line of a STUNT_SCRIPT file: "SECONDS COMMAND [ARGUMENTS]". */
typedef struct {
    uint64_t at;
    char command[8];
    char argument[256];
} ScriptStep;

typedef struct {
    Dos dos;
    QuickAction quick_action;
    bool stopped, mode13, quit, visible_frame, video_failed;
    unsigned blocks, dac_write, last_input;
    uint32_t bios_ticks;
    uint16_t keys[16];
    unsigned key_front, key_count;
    SDL_Gamepad *gamepad;
    uint8_t fallback_device;
    Controls controls;
    FlightPhysics physics;
    Render render;
    Live *live;
    GameMenu *menu;
    SDL_Texture *menu_texture;
    Hires *hires;
    uint8_t *hires_frame;
    Report *report;
    Launch *launch;
    Wide *wide;
    uint8_t *wide_frame;
    /* Alt+G switches between the enhanced view (--hires, widescreen) and the
       original 320x200 frame. */
    bool enhanced, fullscreen;
    bool editor;
    /* The DOS handles the running side pass opened. */
    bool side_pass_files[DOS_FILE_HANDLES];
    /* Columns left of the 320-pixel frame in the presented texture. */
    int display_side;
    unsigned joystick_reads, joystick_axis[4];
    uint64_t joystick_at, throttle_at;
    uint16_t throttle;
    uint8_t joystick_buttons, menu_buttons;
    uint16_t mouse_buttons, mouse_clicks;
    float mouse_dx, mouse_dy, mouse_x, mouse_y;
    bool absolute_mouse, mouse_position_pending, vr_left, vr_trigger, pad_focus;
    uint16_t cursor_x;
    uint16_t mouse_min_x, mouse_max_x, mouse_min_y, mouse_max_y;
    uint16_t mouse_presses[3], mouse_releases[3];
    uint64_t clock_real, clock_guest;
    unsigned speed;
    uint64_t frame_period, next_flip;
    uint64_t pit_period, pit_deadline;
    uint8_t pit_low;
    bool pit_high;
    unsigned pending_irq;
    bool divide_pending;
    StuntSound sound;
    MidiState midi;
    MidiOutput *midi_output;
    uint64_t sound_resume, live_irq_deadline;
    uint64_t last_block;
    bool retrace, palette_changed, redraw, log_interrupts;
    bool flip_parked; /* The frame limit holds the game at the end of a flip. */
    bool live_done; /* The live renderer has a new picture. */
    uint64_t next_present;
    uint8_t palette[STUNT_PALETTE_BYTES], indices[STUNT_FRAME_BYTES];
    SDL_Window *window;
    SDL_Renderer *renderer;
    StuntVideo video;
    const char *snapshot;
    uint64_t snapshot_deadline;
    bool snapshot_failed;
    ScriptStep *script;
    size_t script_count, script_next;
    uint64_t script_clock, script_seen;
    uc_err error;
} Trace;

typedef struct {
    Trace guest;
    uc_context *cpu;
    HudLayer hud;
    bool had_gamepad;
    uint8_t memory[REAL_MODE_SIZE];
} QuickSlot;

static uint64_t guest_time(const Trace *trace, uint64_t now)
{
    return trace->clock_guest + (now - trace->clock_real) * trace->speed;
}

static void set_title(Trace *trace)
{
    char title[128];
    bool enhancements = trace->live || trace->hires || trace->wide;
    const char *capture = SDL_GetWindowRelativeMouseMode(trace->window)
                          ? "Shift+F12 to release mouse | " : "Shift+F12 to capture mouse | ";
    SDL_snprintf(title, sizeof(title), "%s [%s%sF11 fullscreen | Shift+F11 %s%s]",
                 trace->editor ? "Stunt Island Editor" : "Stunt Island",
                 trace->menu ? "F12/Start menu | " : "", trace->editor ? "" : capture,
                 trace->speed == 1 ? "fast-forward" : "4x fast-forward on",
                 !enhancements ? "" : trace->enhanced ? " | Alt+G original view" : " | Alt+G enhanced view");
    SDL_SetWindowTitle(trace->window, title);
}

static void toggle_speed(Trace *trace)
{
    uint64_t now = SDL_GetTicksNS();
    trace->clock_guest = guest_time(trace, now);
    trace->clock_real = now;
    trace->speed = trace->speed == 1 ? 4 : 1;
    trace->sound.muted = trace->speed != 1;
    trace->midi.muted = trace->sound.muted;
    stunt_midi_restore(&trace->midi, trace->midi_output);
    if (trace->sound.stream)
        SDL_ClearAudioStream(trace->sound.stream);
    set_title(trace);
}

static void clear_mouse_input(Trace *trace)
{
    trace->vr_left = false;
    trace->mouse_buttons = trace->mouse_clicks = 0;
    trace->mouse_dx = trace->mouse_dy = 0;
    SDL_zeroa(trace->mouse_presses);
    SDL_zeroa(trace->mouse_releases);
    trace->mouse_position_pending = false;
}

static void set_mouse_capture(Trace *trace, bool capture)
{
    clear_mouse_input(trace);
    if (!SDL_SetWindowRelativeMouseMode(trace->window, capture)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Mouse capture: %s", SDL_GetError());
        return;
    }
    set_title(trace);
}

/* The scale of the presented frame: the --hires scale while the enhanced
   view is on. */
static int frame_scale(const Trace *trace)
{
    return trace->hires && trace->enhanced ? hires_scale(trace->hires) : 1;
}

/* Fills the window's width beside 3D views: the strip width that matches
   the window's aspect ratio at the logical display height. */
static void update_side(Trace *trace)
{
    if (!trace->wide)
        return;
    int width = 0, height = 0;
    int side = 0;
    if (trace->enhanced &&
        SDL_GetWindowSizeInPixels(trace->window, &width, &height) && height > 0)
        side = (width * trace->video.display_height / height - STUNT_WIDTH) / 2;
    wide_set_side(trace->wide, side);
    trace->redraw = true;
}

static bool toggle_view(Trace *trace)
{
    if (!trace->live && !trace->wide && !trace->hires)
        return false;
    trace->enhanced = !trace->enhanced;
    live_reset(trace->live);
    trace->redraw = true;
    update_side(trace);
    set_title(trace);
    return true;
}

/* SDL owns the physical device. Keep the guest selector, calibration
   and measured axes in sync without changing GAME.CFG on disk. */
static uc_err sync_gamepad(Trace *trace, uc_engine *cpu, bool attaching)
{
    const Controls *c = &trace->controls;
    trace->joystick_buttons = trace->menu_buttons = 0;
    trace->throttle_at = SDL_GetTicksNS();
    if (!c->active)
        return UC_ERR_OK;

    uint8_t device = trace->gamepad ? 0 : trace->fallback_device;
    uint8_t samples[8] = {0};
    uc_err error = UC_ERR_OK;
    if (trace->gamepad) {
        if (attaching) {
            uint8_t power[2];
            error = uc_mem_read(cpu, c->power, power, sizeof power);
            if (error != UC_ERR_OK)
                return error;
            trace->throttle = SDL_min(power[0] | power[1] << 8, CONTROLS_THROTTLE_MAX);
        }
        /* Supply a neutral stick and the current power until the next IRQ. */
        uint16_t lever = (uint16_t)~(trace->throttle << 4);
        samples[4] = lever;
        samples[5] = lever >> 8;
        samples[7] = 0x0f;
        uint8_t table[CONTROLS_CALIBRATION_BYTES];
        controls_calibration(table);
        error = uc_mem_write(cpu, c->calibration, table, sizeof table);
    }
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, c->samples, samples, sizeof samples);
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, c->device, &device, 1);
    return error;
}

static bool start_video(Trace *trace, uc_engine *cpu)
{
    trace->mode13 = true;
    if (trace->renderer)
        return true;
    /* The game enters mode 13h immediately after input setup. */
    if (trace->controls.active) {
        uint8_t device;
        trace->error = uc_mem_read(cpu, trace->controls.device, &device, 1);
        if (trace->error != UC_ERR_OK)
            return false;
        trace->fallback_device = device == 1 ? 1 : 2;
        trace->error = sync_gamepad(trace, cpu, false);
        if (trace->error != UC_ERR_OK)
            return false;
    }
    int texture_scale = frame_scale(trace);
    int scale = trace->snapshot ? texture_scale : SDL_max(2, SDL_min(texture_scale, 4));
    int display_height = trace->snapshot && !trace->live ? STUNT_HEIGHT : STUNT_DISPLAY_HEIGHT;
    /* Widescreen starts with the strips of a 16:9 display, 4/3 times as wide
       as the 4:3 frame. Capture mode keeps that width at square pixels. */
    int width = trace->wide ? STUNT_WIDTH * 4 / 3 : STUNT_WIDTH;
    SDL_WindowFlags flags = trace->snapshot ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE;
    if (trace->fullscreen && !trace->snapshot)
        flags |= SDL_WINDOW_FULLSCREEN;
    if (trace->live)
        flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (!SDL_CreateWindowAndRenderer("Stunt Island", trace->live ? 960 : width * scale,
                                     trace->live ? 540 : display_height * scale, flags,
                                     &trace->window, &trace->renderer) ||
        !stunt_video_init(&trace->video, trace->renderer, display_height, STUNT_WIDTH,
                          texture_scale)) {
        trace->video_failed = true;
        return false;
    }
    app_icon_set(trace->window);
    report_video(trace->window);
    report_renderer(trace->renderer);
    update_side(trace);
    set_title(trace);
    if ((trace->editor || trace->absolute_mouse) && !trace->snapshot)
        SDL_HideCursor(); /* The guest draws its own pointer into VGA memory. */
    uint8_t blank[STUNT_FRAME_BYTES] = {0};
    trace->palette_changed = true;
    trace->error = uc_mem_write(cpu, 0xa0000, blank, sizeof(blank));
    return trace->error == UC_ERR_OK;
}

static void open_gamepad(Trace *trace)
{
    int count;
    SDL_JoystickID *devices = SDL_GetGamepads(&count);
    for (int index = 0; devices && index < count && !trace->gamepad; ++index)
        report_gamepad(trace->gamepad = SDL_OpenGamepad(devices[index]));
    SDL_free(devices);
}

static unsigned joystick_pulse(int position)
{
    return CONTROLS_AXIS_MIN +
           (unsigned)(position + 32768) * (CONTROLS_AXIS_MAX - CONTROLS_AXIS_MIN) / 65535;
}

/* The triggers move a throttle lever that stays where it is released. */
static void move_throttle(Trace *trace, uint64_t now)
{
    uint64_t elapsed = SDL_min(now - trace->throttle_at, SDL_NS_PER_MS * 100);
    trace->throttle_at = now;
    if (!trace->gamepad)
        return;
    int push = SDL_GetGamepadAxis(trace->gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) -
               SDL_GetGamepadAxis(trace->gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
    /* A fully pressed trigger covers the power range in 1.5 seconds. */
    int64_t step = (int64_t)push * CONTROLS_THROTTLE_MAX * (int64_t)elapsed /
                   (32767 * (int64_t)SDL_NS_PER_MS * 1500);
    trace->throttle = (uint16_t)SDL_clamp(trace->throttle + step, 0, CONTROLS_THROTTLE_MAX);
}

/* Mirror the game's power keys, which the throttle axis would override. */
static void throttle_key(Trace *trace, uint16_t key)
{
    int ascii = key & 0xff, throttle = trace->throttle;
    if (ascii == '+' || ascii == '=')
        throttle += 0x51;
    else if (ascii == '-')
        throttle -= 0x51;
    else if (ascii == '\b')
        throttle = 0;
    else if (ascii == '0')
        throttle = CONTROLS_THROTTLE_MAX;
    else if (ascii >= '1' && ascii <= '9')
        throttle = (ascii - '0') * 0x199;
    trace->throttle = (uint16_t)SDL_clamp(throttle, 0, CONTROLS_THROTTLE_MAX);
}

static void charge_joystick(Trace *trace)
{
    uint64_t now = SDL_GetTicksNS();
    trace->joystick_reads = 0;
    trace->joystick_at = now;
    SDL_Gamepad *pad = game_menu_open(trace->menu) ? NULL : trace->gamepad;
    const SDL_GamepadAxis axes[] = {
        SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX
    };
    for (size_t axis = 0; axis < SDL_arraysize(axes); ++axis) {
        int position = pad ? SDL_GetGamepadAxis(pad, axes[axis]) : 0;
        trace->joystick_axis[axis] = joystick_pulse(position);
    }
    /* Joystick B Y is the throttle: a short pulse is full power. */
    if (pad)
        move_throttle(trace, now);
    trace->joystick_axis[3] = CONTROLS_AXIS_MAX - (unsigned)trace->throttle *
                              (CONTROLS_AXIS_MAX - CONTROLS_AXIS_MIN) / CONTROLS_THROTTLE_MAX;
    trace->joystick_buttons = 0;
    if (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH))
        trace->joystick_buttons |= 0x10;
    if (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST))
        trace->joystick_buttons |= 0x20;
    if (pad) {
        trace->menu_buttons &= trace->joystick_buttons;
        trace->joystick_buttons &= ~trace->menu_buttons;
    }
}

static uint8_t read_joystick(Trace *trace)
{
    if (!trace->gamepad && !trace->dos.gamepad_config)
        return 0xff;

    /* Without the controls patch, joystick B reports no axes. */
    unsigned axes = trace->controls.active ? 4 : 2;
    uint8_t value = (uint8_t)((trace->controls.active ? 0xf0 : 0xfc) & ~trace->joystick_buttons);
    /* The game measures the pulse in port reads. Expire it also for detection. */
    if (SDL_GetTicksNS() - trace->joystick_at < SDL_NS_PER_MS * 10) {
        for (unsigned axis = 0; axis < axes; ++axis) {
            if (trace->joystick_reads < trace->joystick_axis[axis])
                value |= (uint8_t)(1u << axis);
        }
        ++trace->joystick_reads;
    }
    return value;
}

static uint32_t read_port(uc_engine *cpu, uint32_t port, int size, void *user)
{
    (void)size;
    Trace *trace = user;
    /* A widescreen side pass must not touch the emulated hardware. */
    if (wide_in_pass(trace->wide)) {
        trace->error = uc_emu_stop(cpu);
        return 0xff;
    }
    trace->last_input = port;
    if (port == 0x330 || port == 0x331)
        return stunt_midi_read(&trace->midi, port);
    if (port == 0x201)
        return read_joystick(trace);
    if (port == 0x3da || port == 0x3ba) {
        trace->retrace = !trace->retrace;
        return trace->retrace ? 9 : 0;
    }
    return stunt_sound_in(&trace->sound, port);
}

static void write_port(uc_engine *cpu, uint32_t port, int size, uint32_t value,
                       void *user)
{
    (void)size;
    Trace *trace = user;
    if (wide_in_pass(trace->wide)) {
        trace->error = uc_emu_stop(cpu);
        return;
    }
    if (port == 0x330 || port == 0x331) {
        stunt_midi_write(&trace->midi, trace->midi_output, port, (uint8_t)value);
    } else if (port == 0x201) {
        charge_joystick(trace);
    } else if (port == 0x43 && (value & 0xf0) == 0x30) {
        trace->pit_high = false;
    } else if (port == 0x40) {
        if (trace->pit_high) {
            unsigned divisor = trace->pit_low | ((value & 255) << 8);
            trace->pit_period = (divisor ? divisor : 65536) * UINT64_C(1000000000) / 1193182;
            trace->pit_deadline = guest_time(trace, SDL_GetTicksNS()) + trace->pit_period;
        } else {
            trace->pit_low = (uint8_t)value;
        }
        trace->pit_high = !trace->pit_high;
    } else if (port == 0x3c8) {
        trace->dac_write = (value & 255) * 3;
    } else if (port == 0x3c9) {
        trace->palette[trace->dac_write] = value & 63;
        trace->dac_write = (trace->dac_write + 1) % STUNT_PALETTE_BYTES;
        trace->palette_changed = true;
    } else {
        stunt_sound_out(&trace->sound, cpu, port, (uint8_t)value,
                        guest_time(trace, SDL_GetTicksNS()));
    }
}

static uint16_t bios_key(SDL_Keycode key, SDL_Keymod modifiers)
{
    if (key >= SDLK_1 && key <= SDLK_9)
        return (uint16_t)(((key - SDLK_1 + 2) << 8) | key);
    if (key >= SDLK_A && key <= SDLK_Z) {
        static const uint8_t scans[] = {
            0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17,
            0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13,
            0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c
        };
        unsigned letter = key - SDLK_A;
        unsigned ascii = modifiers & SDL_KMOD_SHIFT ? 'A' + letter : 'a' + letter;
        if (modifiers & SDL_KMOD_ALT)
            ascii = 0;
        else if (modifiers & SDL_KMOD_CTRL)
            ascii = letter + 1;
        return (uint16_t)((scans[letter] << 8) | ascii);
    }
    if (key >= SDLK_F1 && key <= SDLK_F10) {
        unsigned first = 0x3b;
        if (modifiers & SDL_KMOD_ALT)
            first = 0x68;
        else if (modifiers & SDL_KMOD_CTRL)
            first = 0x5e;
        else if (modifiers & SDL_KMOD_SHIFT)
            first = 0x54;
        return (uint16_t)((first + key - SDLK_F1) << 8);
    }
    switch (key) {
    case SDLK_TAB: return modifiers & SDL_KMOD_SHIFT ? 0x0f00 : 0x0f09;
    case SDLK_SPACE: return 0x3920;
    case SDLK_SLASH: return 0x352f;
    case SDLK_BACKSLASH: return 0x2b5c;
    case SDLK_PERIOD:
    case SDLK_KP_PERIOD: return 0x342e;
    case SDLK_MINUS: return 0x0c2d;
    case SDLK_EQUALS: return modifiers & SDL_KMOD_SHIFT ? 0x0d2b : 0x0d3d;
    case SDLK_PLUS: return 0x0d2b;
    case SDLK_KP_PLUS: return 0x4e2b;
    case SDLK_KP_MINUS: return 0x4a2d;
    case SDLK_UP: return 0x4800;
    case SDLK_DOWN: return 0x5000;
    case SDLK_LEFT: return 0x4b00;
    case SDLK_RIGHT: return 0x4d00;
    case SDLK_PAGEUP: return 0x4900;
    case SDLK_PAGEDOWN: return 0x5100;
    case SDLK_DELETE: return 0x5300;
    case SDLK_0: return 0x0b30;
    case SDLK_ESCAPE: return 0x011b;
    case SDLK_BACKSPACE: return 0x0e08;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return 0x1c0d;
    default: return 0;
    }
}

static void queue_key(Trace *trace, uint16_t key)
{
    if (key && trace->key_count < SDL_arraysize(trace->keys)) {
        unsigned back = (trace->key_front + trace->key_count) % SDL_arraysize(trace->keys);
        trace->keys[back] = key;
        ++trace->key_count;
    }
}

/* The menu owns keys, pointer and controller navigation until it closes.
   Entering or leaving it must not pass a held mouse button to DOS. */
static bool handle_menu(Trace *trace, const SDL_Event *event)
{
    if (!trace->menu || !trace->window || trace->snapshot || !live_menu_ready(trace->live))
        return false;
    bool open = game_menu_open(trace->menu);
    SDL_KeyboardEvent key = {0};
    if (!game_menu_event(trace->menu, trace->window, event, &key))
        return false;
    if (open != game_menu_open(trace->menu)) {
        clear_mouse_input(trace);
        trace->menu_buttons = 0x30;
        set_title(trace);
    }
    if (key.key) {
        if (game_menu_open(trace->menu) && trace->gamepad &&
            event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            event->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) {
            /* The keyboard owns the triggers while the menu is up. */
            if (SDL_GetGamepadAxis(trace->gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000)
                key.mod |= SDL_KMOD_SHIFT;
            if (SDL_GetGamepadAxis(trace->gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000)
                key.mod |= SDL_KMOD_ALT;
        }
        uint16_t code = bios_key(key.key, key.mod);
        if (trace->gamepad && trace->controls.active)
            throttle_key(trace, code);
        queue_key(trace, code);
    }
    trace->redraw = true;
    return true;
}

static void gamepad_shortcut(Trace *trace, SDL_GamepadButton button)
{
    switch (button) {
    case SDL_GAMEPAD_BUTTON_WEST: queue_key(trace, bios_key(SDLK_ESCAPE, 0)); break;
    case SDL_GAMEPAD_BUTTON_NORTH: queue_key(trace, bios_key(SDLK_RETURN, 0)); break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: queue_key(trace, bios_key(SDLK_P, SDL_KMOD_ALT)); break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
        /* The controls patch replaces calibration with a fixed table. */
        if (!trace->controls.active)
            queue_key(trace, bios_key(SDLK_J, SDL_KMOD_ALT));
        break;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: queue_key(trace, bios_key(SDLK_TAB, 0)); break;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: queue_key(trace, bios_key(SDLK_P, 0)); break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: queue_key(trace, bios_key(SDLK_B, 0)); break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: queue_key(trace, bios_key(SDLK_G, 0)); break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: queue_key(trace, bios_key(SDLK_F, 0)); break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: queue_key(trace, bios_key(SDLK_W, 0)); break;
    case SDL_GAMEPAD_BUTTON_BACK:
        queue_key(trace, bios_key(SDLK_ESCAPE, 0));
        break;
    default:
        break;
    }
}

static void mouse_event(Trace *trace, SDL_Event *event)
{
    if (!SDL_ConvertEventToRenderCoordinates(trace->renderer, event))
        return;

    bool motion = event->type == SDL_EVENT_MOUSE_MOTION;
    bool relative = SDL_GetWindowRelativeMouseMode(trace->window);
    const float vertical_scale = (float)STUNT_HEIGHT / STUNT_DISPLAY_HEIGHT;
    if (motion || !relative) {
        float x = motion ? event->motion.x : event->button.x;
        float y = motion ? event->motion.y : event->button.y;
        if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
            (x < 0 || x >= STUNT_WIDTH + 2 * trace->display_side ||
             y < 0 || y >= STUNT_DISPLAY_HEIGHT))
            return;
        trace->mouse_x = SDL_clamp(x - trace->display_side, 0, STUNT_WIDTH - 1);
        trace->mouse_y = SDL_clamp(y * vertical_scale, 0, STUNT_HEIGHT - 1);
        if (motion || event->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            trace->mouse_position_pending = trace->absolute_mouse && !relative;
    }
    if (motion) {
        trace->mouse_dx += event->motion.xrel;
        trace->mouse_dy += event->motion.yrel * vertical_scale;
        return;
    }

    unsigned button;
    switch (event->button.button) {
    case SDL_BUTTON_LEFT: button = 0; break;
    case SDL_BUTTON_RIGHT: button = 1; break;
    case SDL_BUTTON_MIDDLE: button = 2; break;
    default: return;
    }
    uint16_t mask = (uint16_t)(1u << button);
    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        trace->mouse_buttons |= mask;
        trace->mouse_clicks |= mask;
        ++trace->mouse_presses[button];
    } else {
        trace->mouse_buttons &= (uint16_t)~mask;
        ++trace->mouse_releases[button];
    }
}

static void menu_pointer(Trace *trace, LivePointer pointer, bool click)
{
    /* The renderer menu takes SDL window coordinates in a 4:3 frame. */
    int w, h;
    if (!SDL_GetWindowSize(trace->window, &w, &h))
        return;
    float unit = SDL_min(w / 4.f, h / 3.f);
    float x = w / 2.f + (pointer.u - 0.5f) * 4 * unit;
    float y = h / 2.f + (pointer.v - 0.5f) * 3 * unit;
    SDL_Event event = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
    if (click)
        event.button = (SDL_MouseButtonEvent){.type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                                              .button = SDL_BUTTON_LEFT, .x = x, .y = y};
    handle_menu(trace, &event);
}

/* Keep the controller button separate so losing tracking or leaving
   the panel releases it without cancelling a physical mouse press. */
static void controller_mouse(Trace *trace, LivePointer pointer)
{
    bool down = pointer.hit && pointer.pressed;
    bool click = down && !trace->vr_trigger;
    trace->vr_trigger = pointer.pressed;
    if (trace->vr_left && !down) {
        trace->vr_left = false;
        ++trace->mouse_releases[0];
    }
    /* A resting VR controller can point at the screen throughout a
     * session. Let the pad keep focus until the next deliberate click. */
    if (click)
        trace->pad_focus = false;
    if (!pointer.hit || trace->pad_focus)
        return;

    if (game_menu_open(trace->menu)) {
        menu_pointer(trace, pointer, click);
        return;
    }
    trace->mouse_x = (int)(pointer.u * STUNT_WIDTH);
    trace->mouse_y = (int)(pointer.v * STUNT_HEIGHT);
    trace->mouse_position_pending = trace->absolute_mouse;
    if (click) {
        trace->vr_left = true;
        trace->mouse_clicks |= 1;
        ++trace->mouse_presses[0];
    }
}

/* The game has already saved the relative mickeys for other controls.
   Substitute cursor movement before its axis locks and redraw checks. */
static void move_game_cursor(uc_engine *cpu, uint64_t address, uint32_t size,
                             void *userdata)
{
    (void)address;
    (void)size;
    Trace *trace = userdata;
    if (!trace->mouse_position_pending || wide_in_pass(trace->wide))
        return;

    uint16_t ds;
    uint8_t cursor[4];
    trace->error = uc_reg_read(cpu, UC_X86_REG_DS, &ds);
    if (trace->error == UC_ERR_OK)
        trace->error = uc_mem_read(cpu, (uint32_t)ds * 16 + trace->cursor_x,
                                   cursor, sizeof(cursor));
    if (trace->error == UC_ERR_OK) {
        uint16_t cx = (int)trace->mouse_x - (cursor[0] | cursor[1] << 8);
        uint16_t dx = (int)trace->mouse_y - (cursor[2] | cursor[3] << 8);
        int registers[] = { UC_X86_REG_CX, UC_X86_REG_DX };
        void *values[] = { &cx, &dx };
        trace->error = uc_reg_write_batch(cpu, registers, values, 2);
    }
    trace->mouse_position_pending = false;
    if (trace->error != UC_ERR_OK)
        uc_emu_stop(cpu);
}

static uc_err install_absolute_mouse(Trace *trace, uc_engine *cpu,
                                     const uint8_t *image, size_t size,
                                     uint64_t base)
{
    const Signature cursor_update = SIGNATURE(
        0xf6, 0x06, ANY, ANY, 0x01, 0x74, 0x02, 0x33, 0xc9,
        0xf6, 0x06, ANY, ANY, 0x02, 0x74, 0x02, 0x33, 0xd2,
        0x8b, 0xc1, 0x0b, 0xc2, 0x74, 0x07, 0xc6, 0x06, ANY, ANY,
        0xff, 0xeb, 0x07, 0x80, 0x3e, ANY, ANY, 0x00, 0x74, 0x2e,
        0x03, 0x16, ANY, ANY, 0x79, 0x02, 0x33, 0xd2, 0x81, 0xfa,
        0xc8, 0x00, 0x7c, 0x03, 0xba, 0xc7, 0x00,
        0x03, 0x0e, ANY, ANY, 0x79, 0x02, 0x33, 0xc9, 0x81, 0xf9,
        0x40, 0x01, 0x7c, 0x03, 0xb9, 0x3f, 0x01);
    size_t offset;
    if (signature_find_unique(image, size, &cursor_update, &offset)) {
        const uint8_t *code = image + offset;
        /* Displacements of the ADD DX,[y] and ADD CX,[x] above. */
        uint16_t y = code[40] | code[41] << 8;
        uint16_t x = code[57] | code[58] << 8;
        if ((unsigned)x + 2 == y) {
            uc_hook hook;
            uc_err error = uc_hook_add(cpu, &hook, UC_HOOK_CODE, move_game_cursor,
                                       trace, base + offset, base + offset);
            trace->cursor_x = x;
            trace->absolute_mouse = error == UC_ERR_OK;
            return error;
        }
    }

    fprintf(stderr, "stunt-island: no matching cursor routine; press Shift+F12 to use the mouse\n");
    return UC_ERR_OK;
}

static bool mouse_interrupt(Trace *trace, DosRegs *r)
{
    /* SD uses pixel coordinates for its software cursor. Stunt Island
       expects the mouse driver's double-width coordinates in mode 13h. */
    unsigned horizontal_scale = trace->editor ? 1 : 2;
    switch (r->ax) {
    case 0:
        trace->mouse_min_x = trace->mouse_min_y = 0;
        trace->mouse_max_x = STUNT_WIDTH * 2 - 2;
        trace->mouse_max_y = STUNT_HEIGHT - 1;
        r->ax = 0xffff;
        r->bx = 3;
        return true;
    case 3:
        r->bx = trace->mouse_buttons | trace->vr_left;
        if (trace->editor) {
            /* Keep a press visible if SDL delivered both events in one poll. */
            r->bx |= trace->mouse_clicks;
            trace->mouse_clicks = 0;
        }
        break;
    case 4: {
        trace->mouse_x = SDL_clamp(r->cx, trace->mouse_min_x, trace->mouse_max_x)
                         / horizontal_scale;
        trace->mouse_y = SDL_clamp(r->dx, trace->mouse_min_y, trace->mouse_max_y);
        float x, y;
        if (trace->window && !trace->snapshot && !trace->script &&
            (trace->editor || SDL_GetWindowRelativeMouseMode(trace->window)) &&
            SDL_RenderCoordinatesToWindow(trace->renderer, trace->mouse_x + trace->display_side,
                                          trace->mouse_y * STUNT_DISPLAY_HEIGHT / STUNT_HEIGHT,
                                          &x, &y))
            SDL_WarpMouseInWindow(trace->window, x, y);
        return true;
    }
    case 5:
    case 6: {
        unsigned button = r->bx;
        unsigned function = r->ax;
        r->ax = trace->mouse_buttons | trace->vr_left | trace->mouse_clicks;
        trace->mouse_clicks = 0;
        uint16_t *counts = function == 5 ? trace->mouse_presses : trace->mouse_releases;
        r->bx = button < 3 ? counts[button] : 0;
        if (button < 3)
            counts[button] = 0;
        break;
    }
    case 0x0b: {
        int x = (int)SDL_clamp(trace->mouse_dx, INT16_MIN, INT16_MAX);
        int y = (int)SDL_clamp(trace->mouse_dy, INT16_MIN, INT16_MAX);
        r->cx = (uint16_t)x;
        r->dx = (uint16_t)y;
        trace->mouse_dx -= (float)x;
        trace->mouse_dy -= (float)y;
        return true;
    }
    case 7:
        trace->mouse_min_x = SDL_min(r->cx, r->dx);
        trace->mouse_max_x = SDL_max(r->cx, r->dx);
        return true;
    case 8:
        trace->mouse_min_y = SDL_min(r->cx, r->dx);
        trace->mouse_max_y = SDL_max(r->cx, r->dx);
        return true;
    default:
        return false;
    }
    r->cx = (uint16_t)trace->mouse_x * horizontal_scale;
    r->cx = SDL_clamp(r->cx, trace->mouse_min_x, trace->mouse_max_x);
    r->dx = SDL_clamp((uint16_t)trace->mouse_y, trace->mouse_min_y, trace->mouse_max_y);
    return true;
}

static bool load_script(Trace *trace, const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "stunt-island: could not open script '%s': %s\n", path, strerror(errno));
        return false;
    }
    char line[320];
    unsigned number = 0;
    bool ok = true;
    while (ok && fgets(line, sizeof(line), file)) {
        ++number;
        double seconds;
        ScriptStep step = {0};
        int fields = sscanf(line, "%lf %7s %255[^\n]", &seconds, step.command, step.argument);
        if (line[strspn(line, " \t\r\n")] == '#' || line[strspn(line, " \t\r\n")] == 0)
            continue;
        if (fields < 2 || seconds < 0) {
            fprintf(stderr, "stunt-island: %s:%u: expected SECONDS COMMAND [ARGUMENTS]\n", path, number);
            ok = false;
            break;
        }
        ScriptStep *steps = realloc(trace->script, (trace->script_count + 1) * sizeof(*steps));
        if (!steps) {
            ok = false;
            break;
        }
        step.at = (uint64_t)(seconds * SDL_NS_PER_SECOND);
        trace->script = steps;
        trace->script[trace->script_count++] = step;
    }
    fclose(file);
    return ok;
}

static uint16_t script_key(const char *name)
{
    SDL_Keymod modifiers = 0;
    for (;;) {
        if (!SDL_strncasecmp(name, "shift+", 6)) {
            modifiers |= SDL_KMOD_LSHIFT;
            name += 6;
        } else if (!SDL_strncasecmp(name, "ctrl+", 5)) {
            modifiers |= SDL_KMOD_LCTRL;
            name += 5;
        } else if (!SDL_strncasecmp(name, "alt+", 4)) {
            modifiers |= SDL_KMOD_LALT;
            name += 4;
        } else {
            break;
        }
    }
    return bios_key(SDL_GetKeyFromName(name), modifiers);
}

/* Saves the indexed VGA frame with the current palette at 320x200. */
/* Builds the presented frame from the VGA frame: the high-resolution view
   and the widescreen strips of the last flip while the enhanced view is on.
   Returns the frame and its width in 320x200 pixels; its scale is
   frame_scale. */
static const uint8_t *compose_frame(Trace *trace, uc_engine *cpu, const uint8_t *vga, int *width)
{
    const uint8_t *frame = vga;
    int side = trace->wide && trace->renderer ? wide_side(trace->wide) : 0;
    if (trace->hires && trace->enhanced) {
        hires_compose(trace->hires, cpu, vga, trace->hires_frame);
        frame = trace->hires_frame;
    }
    if (side) {
        wide_compose(trace->wide, frame, trace->wide_frame);
        frame = trace->wide_frame;
    }
    *width = STUNT_WIDTH + 2 * side;
    return frame;
}

static bool script_shot(Trace *trace, uc_engine *cpu, const char *path)
{
    uint8_t vga[STUNT_FRAME_BYTES];
    bool ok = !live_needs_vga(trace->live) ||
              uc_mem_read(cpu, 0xa0000, vga, sizeof(vga)) == UC_ERR_OK;
    int width = STUNT_WIDTH, scale = frame_scale(trace);
    const uint8_t *frame = ok ? compose_frame(trace, cpu, vga, &width) : vga;
    if (ok && trace->live && (trace->enhanced || game_menu_open(trace->menu))) {
        if (!stunt_video_set_palette(&trace->video, trace->palette))
            return false;
        LiveFrame live = live_compose(trace->live, vga, trace->video.colors);
        SDL_Surface *rgb = SDL_CreateSurfaceFrom(live.width, live.height,
            SDL_PIXELFORMAT_ARGB8888, live.pixels, live.width * 4);
        ok = rgb && SDL_SaveBMP(rgb, path);
        SDL_DestroySurface(rgb);
        return ok;
    }
    SDL_Surface *surface = SDL_CreateSurface(width * scale, STUNT_HEIGHT * scale,
                                             SDL_PIXELFORMAT_INDEX8);
    SDL_Palette *palette = surface ? SDL_CreateSurfacePalette(surface) : NULL;
    ok = ok && palette;
    for (int y = 0; ok && y < STUNT_HEIGHT * scale; ++y)
        memcpy((uint8_t *)surface->pixels + (size_t)y * surface->pitch,
               frame + (size_t)y * width * scale, (size_t)width * scale);
    for (int index = 0; ok && index < 256; ++index) {
        const uint8_t *rgb = trace->palette + index * 3;
        palette->colors[index] = (SDL_Color){ (Uint8)(rgb[0] * 255 / 63), (Uint8)(rgb[1] * 255 / 63),
                                              (Uint8)(rgb[2] * 255 / 63), 255 };
    }
    if (ok && game_menu_open(trace->menu)) {
        uint32_t pixels[STUNT_FRAME_BYTES] = {0};
        game_menu_paint(trace->menu, pixels);
        SDL_Surface *overlay = SDL_CreateSurfaceFrom(STUNT_WIDTH, STUNT_HEIGHT,
            SDL_PIXELFORMAT_ARGB8888, pixels, STUNT_WIDTH * sizeof *pixels);
        SDL_Surface *rgb = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ARGB8888);
        SDL_Rect dst = {(width - STUNT_WIDTH) / 2 * scale, 0,
                        STUNT_WIDTH * scale, STUNT_HEIGHT * scale};
        ok = overlay && rgb && SDL_SetSurfaceBlendMode(overlay, SDL_BLENDMODE_BLEND) &&
             SDL_BlitSurfaceScaled(overlay, NULL, rgb, &dst, SDL_SCALEMODE_NEAREST) &&
             SDL_SaveBMP(rgb, path);
        SDL_DestroySurface(rgb);
        SDL_DestroySurface(overlay);
    } else {
        ok = ok && SDL_SaveBMP(surface, path);
    }
    SDL_DestroySurface(surface);
    return ok;
}

static bool script_dump(uc_engine *cpu, const char *path)
{
    uint8_t *memory = malloc(REAL_MODE_SIZE);
    FILE *file = memory ? fopen(path, "wb") : NULL;
    bool ok = file && uc_mem_read(cpu, 0, memory, REAL_MODE_SIZE) == UC_ERR_OK &&
              fwrite(memory, REAL_MODE_SIZE, 1, file) == 1;
    if (file && fclose(file))
        ok = false;
    free(memory);
    return ok;
}

/* Runs the script steps that are due. The script clock follows guest time
   but advances at most 50 ms per check, so a host stall delays the script
   instead of firing the steps it skipped over all at once. */
static void run_script(Trace *trace, uc_engine *cpu, uint64_t now)
{
    if (trace->script_seen)
        trace->script_clock += SDL_min(now - trace->script_seen, 50 * SDL_NS_PER_MS);
    trace->script_seen = now;
    while (trace->script_next < trace->script_count &&
           trace->script[trace->script_next].at <= trace->script_clock) {
        const ScriptStep *step = &trace->script[trace->script_next++];
        const char *command = step->command, *argument = step->argument;
        float x, y;
        bool ok = true;
        if (!strcmp(command, "key")) {
            SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDL_GetKeyFromName(argument)}};
            if (event.key.key && handle_menu(trace, &event))
                continue;
            if (!SDL_strcasecmp(argument, "Alt+G") && toggle_view(trace))
                continue;
            uint16_t key = script_key(argument);
            ok = key != 0;
            if (ok && trace->gamepad && trace->controls.active)
                throttle_key(trace, key);
            if (ok)
                queue_key(trace, key);
        } else if (!strcmp(command, "move") && sscanf(argument, "%f %f", &x, &y) == 2) {
            trace->mouse_x = SDL_clamp(x, 0, STUNT_WIDTH - 1);
            trace->mouse_y = SDL_clamp(y, 0, STUNT_HEIGHT - 1);
        } else if (!strcmp(command, "mickey") && sscanf(argument, "%f %f", &x, &y) == 2) {
            trace->mouse_dx += x;
            trace->mouse_dy += y;
        } else if (!strcmp(command, "down") || !strcmp(command, "up")) {
            unsigned button = !strcmp(argument, "right") ? 1 : 0;
            uint16_t mask = (uint16_t)(1u << button);
            if (command[0] == 'd') {
                trace->mouse_buttons |= mask;
                trace->mouse_clicks |= mask;
                ++trace->mouse_presses[button];
            } else {
                trace->mouse_buttons &= (uint16_t)~mask;
                ++trace->mouse_releases[button];
            }
        } else if (!strcmp(command, "shot")) {
            ok = script_shot(trace, cpu, argument);
        } else if (!strcmp(command, "poke")) {
            unsigned segment, offset, value;
            ok = sscanf(argument, "%x:%x %x", &segment, &offset, &value) == 3;
            uint8_t word[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
            ok = ok && uc_mem_write(cpu, (uint64_t)segment * 16 + offset, word, 2) == UC_ERR_OK;
        } else if (!strcmp(command, "dump")) {
            ok = script_dump(cpu, argument);
        } else if (!strcmp(command, "quit")) {
            trace->quit = true;
            uc_emu_stop(cpu);
            return;
        } else {
            ok = false;
        }
        if (!ok)
            fprintf(stderr, "stunt-island: script step '%s %s' failed\n", command, argument);
    }
}

static void show_frame(Trace *trace, uc_engine *cpu);

static unsigned due_irq(const Trace *trace, uint64_t now)
{
    if (trace->sound.deadline && now >= trace->sound.deadline)
        return 0x0f;
    if (trace->pit_period && now >= trace->pit_deadline)
        return 0x08;
    return 0;
}

static void acknowledge_irq(Trace *trace, unsigned irq, uint64_t now, uint64_t resume)
{
    if (irq == 0x0f) {
        trace->sound.deadline = 0;
        if (trace->sound.repeat)
            trace->sound_resume = resume;
    } else {
        /* The guest mixer counts PIT ticks between DMA transfers. Keep
           the timer phase when a present delays delivery, or the mixer
           falls behind a little more on each frame. Limit catch-up to
           one BIOS tick after a long stall or system suspend. */
        trace->pit_deadline += trace->pit_period;
        if (now > trace->pit_deadline + 65536 * UINT64_C(1000000000) / 1193182)
            trace->pit_deadline = now + trace->pit_period;
    }
}

static bool schedule_irq(Trace *trace, uc_engine *cpu, uint64_t now, uint64_t address)
{
    unsigned irq = due_irq(trace, now);
    if (irq) {
        uint32_t flags;
        trace->error = uc_reg_read(cpu, UC_X86_REG_EFLAGS, &flags);
        if (trace->error != UC_ERR_OK || (flags & 0x200)) {
            if (trace->error == UC_ERR_OK) {
                trace->pending_irq = irq;
                acknowledge_irq(trace, irq, now, address);
            }
            uc_emu_stop(cpu);
            return true;
        }
    }

    return false;
}

static bool update_bios_ticks(Trace *trace, uc_engine *cpu, uint64_t now)
{
    uint32_t target = (uint32_t)((now / SDL_NS_PER_MS) * 1193182 /
                                 (65536 * UINT64_C(1000)));
    if (target != trace->bios_ticks) {
        /* The joystick probe waits for exactly three BIOS ticks. After a
           host stall, let the guest observe each tick as it catches up. */
        uint32_t ticks = trace->bios_ticks + 1;
        uint8_t bytes[4] = { (uint8_t)ticks, (uint8_t)(ticks >> 8),
                             (uint8_t)(ticks >> 16), (uint8_t)(ticks >> 24) };
        trace->error = uc_mem_write(cpu, 0x46c, bytes, sizeof(bytes));
        if (trace->error != UC_ERR_OK) {
            uc_emu_stop(cpu);
            return false;
        }
        trace->bios_ticks = ticks;
    }
    return true;
}

/* SDL delivers Ctrl-C as a quit event when the main thread pumps events.
   The guest can spend an arbitrary time outside mode 13h, including after
   restoring text mode on exit. Leave input queued for the normal poll. */
static bool check_quit(Trace *trace, uc_engine *cpu)
{
    SDL_PumpEvents();
    if (!SDL_HasEvent(SDL_EVENT_QUIT) && !SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED))
        return false;
    trace->quit = true;
    uc_emu_stop(cpu);
    return true;
}

/* Whether the live renderer has nothing to draw at the moment. Input and the
   window wait for it, the game does not. */
static bool live_idle(Trace *trace)
{
    if (live_finish(trace->live))
        trace->redraw = trace->live_done = true;
    return !live_drawing(trace->live);
}

static void live_next(Trace *trace)
{
    if (trace->live && trace->mode13)
        live_draw(trace->live, trace->window, trace->palette,
                  guest_time(trace, SDL_GetTicksNS()));
}

/* The script, input and the window. May ask to stop the guest. */
static void host_turn(Trace *trace, uc_engine *cpu, uint64_t now)
{
    if (!live_idle(trace))
        return;

    if (trace->script) {
        run_script(trace, cpu, now);
        if (trace->quit)
            return;
    }
    if (!trace->mode13)
        return;

    stunt_midi_update(&trace->midi, &trace->midi_output);
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            trace->quit = true;
            uc_emu_stop(cpu);
            return;
        }
        if (event.type == SDL_EVENT_KEY_DOWN && !trace->snapshot &&
            stunt_video_fullscreen_key(trace->window, &event.key))
            continue;
        if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
            event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
            SDL_JoystickID which = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN
                ? event.gbutton.which : event.gaxis.which;
            if (!trace->gamepad || which != SDL_GetGamepadID(trace->gamepad))
                continue;
            if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                (event.gaxis.axis <= SDL_GAMEPAD_AXIS_LEFTY && abs(event.gaxis.value) > 12000))
                trace->pad_focus = true;
        }
        LivePointer pointer;
        if (game_menu_open(trace->menu) &&
            live_mirror_pointer(trace->live, trace->renderer, &event, &pointer)) {
            if (pointer.hit)
                menu_pointer(trace, pointer, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            continue;
        }
        if (handle_menu(trace, &event))
            continue;
        if (event.type == SDL_EVENT_KEY_DOWN &&
            (event.key.mod & SDL_KMOD_SHIFT) &&
            (event.key.key == SDLK_F5 || event.key.key == SDLK_F8)) {
            if (!event.key.repeat) {
                trace->quick_action = event.key.key == SDLK_F5 ? QUICK_SAVE : QUICK_LOAD;
                uc_emu_stop(cpu);
                return;
            }
            continue;
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F11 &&
            (event.key.mod & SDL_KMOD_SHIFT)) {
            if (!event.key.repeat)
                toggle_speed(trace);
            continue;
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_G &&
            (event.key.mod & SDL_KMOD_ALT) &&
            (trace->live || trace->hires || trace->wide)) {
            if (!event.key.repeat)
                toggle_view(trace);
            continue;
        }
        if (!trace->editor && event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F12 &&
            (event.key.mod & SDL_KMOD_SHIFT)) {
            if (!trace->snapshot && !event.key.repeat)
                set_mouse_capture(trace, !SDL_GetWindowRelativeMouseMode(trace->window));
            continue;
        }
        if (event.type == SDL_EVENT_KEY_DOWN) {
            uint16_t key = bios_key(event.key.key, event.key.mod);
            if (trace->gamepad && trace->controls.active)
                throttle_key(trace, key);
            queue_key(trace, key);
        }
        bool removed = event.type == SDL_EVENT_GAMEPAD_REMOVED && trace->gamepad &&
                       event.gdevice.which == SDL_GetGamepadID(trace->gamepad);
        bool added = event.type == SDL_EVENT_GAMEPAD_ADDED && !trace->editor && !trace->gamepad;
        if (removed || added) {
            if (removed) {
                trace->pad_focus = false;
                SDL_CloseGamepad(trace->gamepad);
                trace->gamepad = NULL;
            }
            open_gamepad(trace);
            if (removed || trace->gamepad) {
                trace->error = sync_gamepad(trace, cpu, !removed);
                if (trace->error != UC_ERR_OK) {
                    uc_emu_stop(cpu);
                    return;
                }
            }
        } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
            gamepad_shortcut(trace, (SDL_GamepadButton)event.gbutton.button);
        }
        if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST && !trace->snapshot) {
            set_mouse_capture(trace, false);
        } else if ((event.type == SDL_EVENT_MOUSE_MOTION ||
                    event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                   (trace->editor || trace->absolute_mouse ||
                    SDL_GetWindowRelativeMouseMode(trace->window))) {
            mouse_event(trace, &event);
        }
        trace->redraw |= event.type == SDL_EVENT_WINDOW_EXPOSED;
        if (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
            update_side(trace);
    }

    /* Each flip presents its frame. Poll VGA memory for everything else, such
     * as the mouse cursor and screens drawn without a flip, at most at the VGA
     * refresh rate: each present blocks the guest for a time that grows with
     * the window size. */
    if (trace->live_done || SDL_GetTicksNS() >= trace->next_present)
        show_frame(trace, cpu);
    live_next(trace);
}

static void present_frame(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)size;
    Trace *trace = user;
    if (wide_in_pass(trace->wide)) {
        uint64_t now = guest_time(trace, SDL_GetTicksNS());
        if (wide_live_if(trace->wide) && due_irq(trace, now)) {
            wide_request_service(trace->wide, address);
            uc_emu_stop(cpu);
        }
        return;
    }
    trace->last_block = address;
    if (trace->sound_resume && address == trace->sound_resume) {
        trace->sound_resume = 0;
        stunt_sound_repeat(&trace->sound, cpu, guest_time(trace, SDL_GetTicksNS()));
    }
    if (++trace->blocks % 2048)
        return;

    uint64_t real_now = SDL_GetTicksNS();
    uint64_t now = guest_time(trace, real_now);
    bool servicing = wide_in_live(trace->wide);
    if (servicing && real_now >= trace->live_irq_deadline) {
        uc_emu_stop(cpu);
        return;
    }
    if (!servicing && (!trace->mode13 || due_irq(trace, now)) && check_quit(trace, cpu))
        return;
    if (!servicing)
        report_set_time(trace->report, now);
    if (schedule_irq(trace, cpu, now, address) || servicing)
        return;

    if (update_bios_ticks(trace, cpu, now))
        host_turn(trace, cpu, now);
}

/* Park the guest at the flip RET until the frame limit allows the next frame.
   Timer and Sound Blaster interrupts resume here, so the game keeps filling
   DMA blocks. The view goes on between the steps of the game. */
static bool pace_flip(Trace *trace, uc_engine *cpu, uint64_t address)
{
    uint64_t real_now = SDL_GetTicksNS();
    uint64_t now = guest_time(trace, real_now);
    while (now < trace->next_flip) {
        if (trace->snapshot_deadline && real_now >= trace->snapshot_deadline) {
            uc_emu_stop(cpu);
            return false;
        }
        trace->last_block = address;
        if (!update_bios_ticks(trace, cpu, now) || schedule_irq(trace, cpu, now, address))
            return false;
        host_turn(trace, cpu, now);
        if (trace->quit || trace->video_failed || trace->quick_action != QUICK_NONE ||
            trace->error != UC_ERR_OK)
            return false;
        uint64_t delay = (trace->next_flip - now + trace->speed - 1) / trace->speed;
        SDL_DelayNS(SDL_min(delay, 2 * SDL_NS_PER_MS));
        real_now = SDL_GetTicksNS();
        now = guest_time(trace, real_now);
    }
    trace->next_flip = now + trace->frame_period;
    return true;
}

/* Runs on the flip's final ret, when VGA memory holds the finished frame. */
static void flip_done(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)size;
    Trace *trace = user;
    /* After an interrupt, a parked flip comes here again. */
    if (trace->live && !trace->flip_parked &&
        live_step(trace->live, trace->enhanced, guest_time(trace, SDL_GetTicksNS())))
        trace->redraw = true;
    bool limited = trace->frame_period && trace->mode13 &&
                   !wide_in_pass(trace->wide) && !wide_in_live(trace->wide);
    trace->flip_parked = limited && !pace_flip(trace, cpu, address);
    if (trace->flip_parked)
        return;
    if (trace->hires)
        hires_flip_done(trace->hires, cpu);
    if (trace->wide && wide_flip_done(trace->wide))
        trace->redraw = true;
    /* A view of the live renderer is shown when it is drawn. */
    if (trace->mode13 && trace->renderer && !live_drawing(trace->live))
        show_frame(trace, cpu);
}

/* The software, wide and high-resolution paths all share the same
 * centered 320x200 menu. Keep the guest framebuffer untouched. */
static bool draw_game_menu(Trace *trace)
{
    if (!trace->menu_texture) {
        trace->menu_texture = SDL_CreateTexture(trace->renderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING, STUNT_WIDTH, STUNT_HEIGHT);
        if (!trace->menu_texture ||
            !SDL_SetTextureBlendMode(trace->menu_texture, SDL_BLENDMODE_BLEND) ||
            !SDL_SetTextureScaleMode(trace->menu_texture, SDL_SCALEMODE_NEAREST))
            return false;
    }
    uint32_t pixels[STUNT_FRAME_BYTES] = {0};
    game_menu_paint(trace->menu, pixels);
    SDL_FRect dst = {trace->display_side, 0, STUNT_WIDTH, STUNT_DISPLAY_HEIGHT};
    return SDL_UpdateTexture(trace->menu_texture, NULL, pixels, STUNT_WIDTH * sizeof *pixels) &&
           SDL_RenderTexture(trace->renderer, trace->menu_texture, NULL, &dst);
}

static void show_frame(Trace *trace, uc_engine *cpu)
{
    trace->next_present = SDL_GetTicksNS() + SDL_NS_PER_SECOND / 70;
    uint8_t indices[STUNT_FRAME_BYTES];
    bool vga = live_needs_vga(trace->live);
    if (vga) {
        trace->error = uc_mem_read(cpu, 0xa0000, indices, sizeof(indices));
        if (trace->error != UC_ERR_OK) {
            uc_emu_stop(cpu);
            return;
        }
    }
    /* Static menus still need a fresh headset pose. */
    bool ok = stunt_video_set_palette(&trace->video, trace->palette);
    LivePointer pointer;
    if (live_pointer(trace->live, &pointer))
        controller_mouse(trace, pointer);
    if (ok && vga && trace->enhanced)
        live_screen(trace->live, indices, trace->video.colors);
    if (ok && !trace->palette_changed && !trace->redraw &&
        (!vga || !memcmp(indices, trace->indices, sizeof indices)))
        return;

    if (ok && trace->live && (trace->enhanced || game_menu_open(trace->menu))) {
        LiveFrame live = live_compose(trace->live, indices, trace->video.colors);
        trace->display_side = live.side;
        ok = stunt_video_resize_pixels(&trace->video, trace->renderer,
                                       STUNT_WIDTH + live.side * 2, live.width, live.height) &&
             stunt_video_draw_rgb(&trace->video, trace->renderer, live.pixels);
    } else if (ok) {
        int width = STUNT_WIDTH;
        const uint8_t *frame = compose_frame(trace, cpu, indices, &width);
        trace->display_side = (width - STUNT_WIDTH) / 2;
        ok = stunt_video_resize(&trace->video, trace->renderer, width, frame_scale(trace)) &&
             stunt_video_draw(&trace->video, trace->renderer, frame);
        if (ok && game_menu_open(trace->menu))
            ok = draw_game_menu(trace);
    }
    if (!ok) {
        trace->video_failed = true;
        uc_emu_stop(cpu);
        return;
    }
    bool visible = !vga;
    for (size_t pixel = 0; trace->snapshot && pixel < sizeof(indices) && !visible; ++pixel)
        visible = (trace->video.colors[indices[pixel]] & 0xffffffu) != 0;

    if (trace->snapshot && visible) {
        SDL_Surface *surface = SDL_RenderReadPixels(trace->renderer, NULL);
        if (!surface || !SDL_SaveBMP(surface, trace->snapshot)) {
            trace->snapshot_failed = true;
            trace->video_failed = true;
        }
        SDL_DestroySurface(surface);
    }
    if (trace->video_failed || !SDL_RenderPresent(trace->renderer)) {
        trace->video_failed = true;
        uc_emu_stop(cpu);
        return;
    }

    if (vga)
        memcpy(trace->indices, indices, sizeof indices);
    trace->palette_changed = false;
    trace->redraw = trace->live_done = false;
    trace->visible_frame |= visible;
}

/* Replace GAME.VAR's joystick calibration with the host's pulse lengths. */
static uc_err calibrate_read(const Trace *trace, uc_engine *cpu, const DosRegs *before,
                             const DosRegs *after)
{
    if (!trace->controls.active || !trace->gamepad || (before->ax >> 8) != 0x3f ||
        (after->flags & 1) || before->bx >= DOS_FILE_HANDLES)
        return UC_ERR_OK;
    const char *path = trace->dos.file_paths[before->bx];
    size_t length = strlen(path);
    if (length < 8 || SDL_strcasecmp(path + length - 8, "GAME.VAR") ||
        (length > 8 && !SDL_strchr("\\/:", path[length - 9])))
        return UC_ERR_OK;

    uint8_t table[CONTROLS_CALIBRATION_BYTES];
    controls_calibration(table);
    uint32_t start = (uint32_t)before->ds * 16 + before->dx, end = start + after->ax;
    uint32_t first = SDL_max(start, trace->controls.calibration);
    uint32_t last = SDL_min(end, trace->controls.calibration + (uint32_t)sizeof(table));
    if (first >= last)
        return UC_ERR_OK;
    return uc_mem_write(cpu, first, table + (first - trace->controls.calibration), last - first);
}

/* True for the DOS calls a side pass may make: opening a file for reading
   and reading, seeking, and closing the files it opened. A pass must not
   move the position of a file the game holds open. */
static bool side_pass_call(const Trace *trace, uc_engine *cpu, uint32_t vector)
{
    uint32_t ax = 0, bx = 0;
    if (vector != 0x21 || uc_reg_read(cpu, UC_X86_REG_AX, &ax) != UC_ERR_OK ||
        uc_reg_read(cpu, UC_X86_REG_BX, &bx) != UC_ERR_OK)
        return false;
    unsigned function = (ax >> 8) & 0xff;
    bx &= 0xffff;
    if (function == 0x3d)
        return (ax & 0x07) == 0;
    return (function == 0x3e || function == 0x3f || function == 0x42) &&
           bx < DOS_FILE_HANDLES && trace->side_pass_files[bx];
}

static void track_side_pass_file(Trace *trace, const DosRegs *before, const DosRegs *after)
{
    unsigned function = before->ax >> 8;
    if (function == 0x3d && !(after->flags & 1) && after->ax < DOS_FILE_HANDLES)
        trace->side_pass_files[after->ax] = true;
    else if (function == 0x3e && before->bx < DOS_FILE_HANDLES)
        trace->side_pass_files[before->bx] = false;
}

/* Closes the files an abandoned side pass left open. */
static void close_side_pass_files(Trace *trace)
{
    for (int handle = 0; handle < DOS_FILE_HANDLES; ++handle) {
        if (trace->side_pass_files[handle] && trace->dos.files[handle]) {
            fclose(trace->dos.files[handle]);
            trace->dos.files[handle] = NULL;
        }
        trace->side_pass_files[handle] = false;
    }
}

static void trace_interrupt(uc_engine *cpu, uint32_t vector, void *user)
{
    Trace *trace = user;
    DosRegs r = {0};
    int registers[] = {
        UC_X86_REG_AX, UC_X86_REG_BX, UC_X86_REG_CX, UC_X86_REG_DX,
        UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_CS, UC_X86_REG_IP,
        UC_X86_REG_EFLAGS
    };
    void *values[] = {
        &r.ax, &r.bx, &r.cx, &r.dx, &r.ds, &r.es, &r.cs, &r.ip, &r.flags
    };

    /* A widescreen side pass may only load models: the scene traversal
       reads the models of objects outside the main view from disk. Anything
       else abandons the pass. A divide fault goes to the renderer's
       handler. */
    if (vector != 0 && wide_in_pass(trace->wide) && !side_pass_call(trace, cpu, vector)) {
        trace->error = uc_emu_stop(cpu);
        return;
    }
    trace->error = uc_reg_read_batch(cpu, registers, values, SDL_arraysize(registers));
    bool handled = false;
    if (trace->error == UC_ERR_OK) {
        if (vector == 0) {
            uint8_t handler[4];
            trace->error = uc_mem_read(cpu, 0, handler, sizeof(handler));
            if (trace->error == UC_ERR_OK) {
                uint16_t offset = (uint16_t)(handler[0] | (handler[1] << 8));
                uint16_t segment = (uint16_t)(handler[2] | (handler[3] << 8));
                /* The renderer installs a same-segment handler with a recovery
                   jump. Its other-segment fallback would retry a faulting DIV. */
                if (offset && segment == r.cs) {
                    trace->last_block = (uint32_t)r.cs * 16 + r.ip;
                    trace->divide_pending = true;
                    if (trace->log_interrupts)
                        printf("Divide fault at %04x:%04x routed to %04x:%04x\n",
                               r.cs, r.ip, segment, offset);
                } else {
                    fprintf(stderr, "Unhandled divide fault at %04x:%04x AX=%04x DX=%04x (vector %04x:%04x)\n",
                            r.cs, r.ip, r.ax, r.dx, segment, offset);
                    trace->stopped = true;
                }
                trace->error = uc_emu_stop(cpu);
                return;
            }
        }
        if (trace->log_interrupts && (vector != 0x16 || (r.ax >> 8) != 1))
            printf("INT %02x at %04x:%04x AX=%04x BX=%04x DS:DX=%04x:%04x\n",
                   (unsigned)vector, r.cs, (uint16_t)(r.ip - 2), r.ax, r.bx, r.ds, r.dx);
        switch (vector) {
        case 0x03:
            /* DOS points INT 3 at an IRET. The renderer's divide recovery for
               the projection loop (set at 1f59:1ab1) lands on the CC padding
               before the next routine and relies on falling through it. */
            handled = true;
            break;
        case 0x10:
            if (r.ax == 0x0013) {
                handled = start_video(trace, cpu);
                r.ax = 0x0020;
            } else if (r.ax == 0x0003) {
                trace->mode13 = false;
                handled = true;
            }
            break;
        case 0x15:
            if ((r.ax >> 8) == 0x84 && r.dx == 0xf0) {
                /* Patch #3 probes an optional BIOS extension before using port 201h. */
                r.ax = 0x8600;
                r.flags |= 1;
                handled = true;
            }
            break;
        case 0x16:
            if ((r.ax >> 8) == 1) {
                if (trace->key_count) {
                    r.flags &= ~0x40u;
                    r.ax = trace->keys[trace->key_front];
                } else {
                    r.flags |= 0x40;
                }
                handled = true;
            } else if ((r.ax >> 8) == 0 && trace->key_count) {
                r.ax = trace->keys[trace->key_front];
                trace->key_front = (trace->key_front + 1) % SDL_arraysize(trace->keys);
                --trace->key_count;
                handled = true;
            } else if ((r.ax >> 8) == 2) {
                SDL_Keymod modifiers = SDL_GetModState();
                r.ax = (r.ax & 0xff00) |
                       ((modifiers & SDL_KMOD_RSHIFT) ? 1 : 0) |
                       ((modifiers & SDL_KMOD_LSHIFT) ? 2 : 0) |
                       ((modifiers & SDL_KMOD_CTRL) ? 4 : 0) |
                       ((modifiers & SDL_KMOD_ALT) ? 8 : 0);
                handled = true;
            }
            break;
        case 0x21:
            if (r.ax == 0x4c00) {
                trace->quit = true;
                trace->error = uc_emu_stop(cpu);
                return;
            }
        {
            DosRegs before = r;
            handled = dos_interrupt(&trace->dos, cpu, &r);
            if (handled && wide_in_pass(trace->wide))
                track_side_pass_file(trace, &before, &r);
            if (handled)
                trace->error = calibrate_read(trace, cpu, &before, &r);
            if (trace->error != UC_ERR_OK)
                handled = false;
            break;
        }
        case 0x2f:
            handled = r.ax == 0x4300; /* No XMS driver installed. */
            break;
        case 0x33:
            handled = mouse_interrupt(trace, &r);
            break;
        case 0x67:
            if (r.ax == 0x4300) {
                r.ax = 0x8400;
                handled = true;
            }
            break;
        }
        if (!handled)
            fprintf(stderr, "Unhandled INT %02x AX=%04x at %04x:%04x\n",
                    (unsigned)vector, r.ax, r.cs, (uint16_t)(r.ip - 2));
        if (handled) {
            /* Leave CS and IP to the CPU so it can finish the interrupt hook. */
            registers[6] = UC_X86_REG_EFLAGS;
            values[6] = &r.flags;
            trace->error = uc_reg_write_batch(cpu, registers, values, 7);
            if (trace->error == UC_ERR_OK)
                return;
        }
    }
    trace->stopped = true;
    uc_err stop = uc_emu_stop(cpu);
    if (trace->error == UC_ERR_OK)
        trace->error = stop;
}

static uc_err enter_irq(uc_engine *cpu, unsigned interrupt, uint64_t return_address,
                        uint64_t *start)
{
    uint16_t cs, ss, sp;
    uint32_t flags;
    int registers[] = { UC_X86_REG_CS, UC_X86_REG_SS, UC_X86_REG_SP, UC_X86_REG_EFLAGS };
    void *values[] = { &cs, &ss, &sp, &flags };
    uc_err error = uc_reg_read_batch(cpu, registers, values, SDL_arraysize(registers));
    if (error != UC_ERR_OK)
        return error;

    uint8_t vector[4];
    error = uc_mem_read(cpu, interrupt * 4, vector, sizeof(vector));
    if (error != UC_ERR_OK)
        return error;

    uint16_t ip = (uint16_t)(return_address - (uint32_t)cs * 16);
    uint16_t words[] = { (uint16_t)flags, cs, ip };
    for (size_t word = 0; word < SDL_arraysize(words); ++word) {
        sp -= 2;
        uint8_t bytes[] = { (uint8_t)words[word], (uint8_t)(words[word] >> 8) };
        error = uc_mem_write(cpu, (uint32_t)ss * 16 + sp, bytes, sizeof(bytes));
        if (error != UC_ERR_OK)
            return error;
    }

    cs = (uint16_t)(vector[2] | (vector[3] << 8));
    ip = (uint16_t)(vector[0] | (vector[1] << 8));
    flags &= ~0x300u;
    *start = (uint32_t)cs * 16 + ip;
    return uc_reg_write_batch(cpu, registers, values, SDL_arraysize(registers));
}

/* The camera hook stops the handler when it returns to the parked view. */
static uc_err service_live_irq(void *user, uc_engine *cpu, uint64_t resume)
{
    Trace *trace = user;
    uint64_t now = guest_time(trace, SDL_GetTicksNS());
    unsigned irq = due_irq(trace, now);
    if (!irq)
        return UC_ERR_OK;

    if (trace->log_interrupts)
        printf("IRQ %02x during widescreen pass\n", irq);
    acknowledge_irq(trace, irq, now, resume);
    trace->live_irq_deadline = SDL_GetTicksNS() + SDL_NS_PER_SECOND;
    uint64_t start;
    uc_err error = enter_irq(cpu, irq, resume, &start);
    /* The timer driver can wait for a nested Sound Blaster interrupt.
       The block hook checks the deadline and schedules nested IRQs. */
    while (error == UC_ERR_OK) {
        error = uc_emu_start(cpu, start, REAL_MODE_SIZE, 0, 0);
        if (error == UC_ERR_OK)
            error = trace->error;
        if (error != UC_ERR_OK || !trace->pending_irq)
            break;
        irq = trace->pending_irq;
        trace->pending_irq = 0;
        if (trace->log_interrupts)
            printf("Nested IRQ %02x during widescreen pass\n", irq);
        error = enter_irq(cpu, irq, trace->last_block, &start);
    }
    if (error == UC_ERR_OK && !wide_live_returned(trace->wide)) {
        fprintf(stderr, "stunt-island: IRQ %02x did not return to the parked view\n", irq);
        error = UC_ERR_EXCEPTION;
    }
    if (error == UC_ERR_OK && trace->sound_resume == resume) {
        trace->sound_resume = 0;
        stunt_sound_repeat(&trace->sound, cpu, guest_time(trace, SDL_GetTicksNS()));
    }
    return error;
}

/* Enters the renderer's divide fault handler during a widescreen side
   pass, as the run loop does for the game itself. */
static bool side_pass_fault(void *user, uc_engine *cpu, uint64_t *resume)
{
    Trace *trace = user;
    if (!trace->divide_pending || trace->error != UC_ERR_OK)
        return false;
    trace->divide_pending = false;
    return enter_irq(cpu, 0, trace->last_block, resume) == UC_ERR_OK;
}

static void quick_free(QuickSlot *slot)
{
    if (!slot)
        return;
    if (slot->cpu)
        uc_context_free(slot->cpu);
    dos_close_files(&slot->guest.dos);
    free(slot);
}

static void quick_save(QuickSlot **slot, uc_engine *cpu, const Trace *trace)
{
    QuickSlot *save = malloc(sizeof(*save));
    if (!save) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Quicksave: out of memory");
        return;
    }

    save->guest = *trace;
    save->had_gamepad = trace->gamepad != NULL;
    save->guest.gamepad = NULL;
    if (trace->live)
        save->hud = *live_hud(trace->live);
    save->cpu = NULL;
    if (!dos_clone_readonly(&trace->dos, &save->guest.dos)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Quicksave: DOS files could not be saved");
        free(save);
        return;
    }

    uc_err error = uc_context_alloc(cpu, &save->cpu);
    if (error == UC_ERR_OK)
        error = uc_context_save(cpu, save->cpu);
    if (error == UC_ERR_OK)
        error = uc_mem_read(cpu, 0, save->memory, sizeof(save->memory));
    if (error != UC_ERR_OK) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Quicksave: %s", uc_strerror(error));
        quick_free(save);
        return;
    }
    save->guest.clock_guest = guest_time(trace, SDL_GetTicksNS());
    save->guest.sound.stream = NULL;
    save->guest.midi_output = NULL;

    quick_free(*slot);
    *slot = save;
    SDL_Log("Quicksave stored");
}

static uc_err quick_load(const QuickSlot *save, uc_engine *cpu, Trace *trace)
{
    Dos restored;
    if (!save || !dos_clone_readonly(&save->guest.dos, &restored)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Quickload: %s",
                    save ? "DOS files could not be restored" : "no quicksave in this session");
        return UC_ERR_OK;
    }

    uc_err error = uc_mem_write(cpu, 0, save->memory, sizeof(save->memory));
    if (error == UC_ERR_OK)
        error = uc_context_restore(cpu, save->cpu);
    if (error != UC_ERR_OK) {
        dos_close_files(&restored);
        return error;
    }

    SDL_Gamepad *gamepad = trace->gamepad;
    bool pad_focus = trace->pad_focus;
    StuntVideo video = trace->video;
    SDL_Texture *menu_texture = trace->menu_texture;
    Live *live = trace->live;
    Hires *hires = trace->hires;
    uint8_t *hires_frame = trace->hires_frame;
    Wide *wide = trace->wide;
    uint8_t *wide_frame = trace->wide_frame;
    Report *report = trace->report;
    Launch *launch = trace->launch;
    bool enhanced = trace->enhanced;
    uint64_t snapshot_deadline = trace->snapshot_deadline;
    MidiOutput *midi_output = trace->midi_output;
    SDL_AudioStream *stream = trace->sound.stream;
    bool audio_attempted = trace->sound.audio_attempted;
    uint64_t audio_lead = trace->sound.lead;
    dos_close_files(&trace->dos);
    *trace = save->guest;
    trace->dos = restored;
    trace->gamepad = gamepad;
    trace->pad_focus = pad_focus;
    trace->video = video;
    trace->menu_texture = menu_texture;
    trace->live = live;
    live_reset(live);
    if (live)
        *live_hud(live) = save->hud;
    trace->hires = hires;
    trace->hires_frame = hires_frame;
    trace->wide = wide;
    trace->wide_frame = wide_frame;
    trace->report = report;
    trace->launch = launch;
    trace->enhanced = enhanced;
    trace->snapshot_deadline = snapshot_deadline;
    if (wide)
        wide_reset(wide);
    /* The high-resolution images are derived from guest memory. */
    if (hires)
        hires_reset(hires);
    trace->midi_output = midi_output;
    stunt_midi_restore(&trace->midi, midi_output);
    trace->sound.stream = stream;
    trace->sound.audio_attempted = audio_attempted;
    trace->sound.lead = audio_lead;
    trace->sound.end = 0;
    if (stream)
        SDL_ClearAudioStream(stream);
    trace->clock_real = SDL_GetTicksNS();
    trace->key_count = 0;
    clear_mouse_input(trace);
    trace->palette_changed = true;
    set_title(trace);
    if (trace->controls.active && (gamepad != NULL) != save->had_gamepad) {
        error = sync_gamepad(trace, cpu, gamepad != NULL);
        if (error != UC_ERR_OK)
            return error;
    }
    SDL_Log("Quicksave restored");
    return UC_ERR_OK;
}

/* Give the DOS layer a seekable copy that it can reopen for each take. */
static int copy_scene_without_failures(uint8_t *data, size_t size)
{
    launch_disable_failures(data);
    int fd = memfd_create("stunt-set", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t written = write(fd, data, size);
    if (written == (ssize_t)size)
        return fd;
    int error = written < 0 ? errno : EIO;
    close(fd);
    errno = error;
    return -1;
}

static bool run_game(uint8_t *image, const MzEntry *entry, int root,
                     int config_root, int state_root, const char *snapshot, int hires,
                     bool wide, const char *scene, bool editor, unsigned fps,
                     bool fix_flight, const char *directory, bool gl, bool gl_needed,
                     bool original, bool vr, bool fullscreen)
{
    const char *script = getenv("STUNT_SCRIPT");
    uc_engine *cpu = NULL;
    uc_err error = uc_open(UC_ARCH_X86, UC_MODE_16, &cpu);
    if (error != UC_ERR_OK) {
        fprintf(stderr, "stunt-island: x86 execution failed: %s\n", uc_strerror(error));
        return false;
    }

    uint64_t image_address = LOAD_SEGMENT * 16;
    uint64_t psp_address = (uint64_t)entry->psp * 16;
    uint64_t start = (uint64_t)entry->cs * 16 + entry->ip;
    const uint8_t firmware_timer_vector[] = { 0, 0, 0, 0xf0 };
    const uint8_t firmware_iret = 0xcf;
    const uint8_t crtc_base[] = { 0xd4, 0x03 };
    uint8_t psp[256] = { 0xcd, 0x20, CONVENTIONAL_END & 0xff, CONVENTIONAL_END >> 8 };
    psp[0x81] = '\r';

    int registers[] = {
        UC_X86_REG_CS, UC_X86_REG_IP, UC_X86_REG_SS, UC_X86_REG_SP,
        UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_EFLAGS
    };
    uint32_t flags = 0x0202;
    void *values[] = {
        (void *)&entry->cs, (void *)&entry->ip, (void *)&entry->ss, (void *)&entry->sp,
        (void *)&entry->psp, (void *)&entry->psp, &flags
    };
    Trace trace = {
        .snapshot = snapshot,
        .sound = { .rate = 11025, .block_samples = 1 },
        .mouse_x = STUNT_WIDTH / 2,
        .mouse_y = STUNT_HEIGHT / 2,
        .mouse_max_x = STUNT_WIDTH * 2 - 2,
        .mouse_max_y = STUNT_HEIGHT - 1,
        .speed = 1,
        .frame_period = fps ? SDL_NS_PER_SECOND / fps : 0,
        .enhanced = !original,
        .fullscreen = fullscreen,
        .editor = editor,
        .log_interrupts = getenv("STUNT_TRACE") != NULL,
        .dos = {
            .root = root, .config_root = config_root, .state_root = state_root,
            .psp = entry->psp, .end = CONVENTIONAL_END,
            .next_segment = CONVENTIONAL_END, .drive = 2,
            .dta = (uint32_t)psp_address + 0x80,
            .temp_scene = scene
        }
    };
    if (script && *script && !load_script(&trace, script)) {
        free(trace.script);
        uc_close(cpu);
        return false;
    }
    if (trace.script)
        snapshot = trace.snapshot = NULL;
    stunt_midi_reset(&trace.midi, NULL);
    if (!editor)
        open_gamepad(&trace);
    if (!editor && !controls_patch(image, entry->image_size, &trace.controls)) {
        /* Unknown releases retain the original startup-only joystick probe. */
        trace.dos.gamepad_config = trace.gamepad != NULL;
        fprintf(stderr, "stunt-island: no matching joystick routines; analog hotplug, "
                "rudder and throttle are unavailable\n");
    }
    if (!editor && !render_find(image, entry->image_size, (uint32_t)image_address, &trace.render))
        fprintf(stderr, "stunt-island: no matching flip routine; frames are polled from VGA memory\n");
    uc_hook interrupt_hook, input_hook, output_hook, block_hook, flip_hook;

    error = uc_mem_map(cpu, 0, REAL_MODE_SIZE, UC_PROT_ALL);
    if (error == UC_ERR_OK && fps && !trace.render.active) {
        fprintf(stderr, "stunt-island: --fps requires a matching guest flip routine\n");
        error = UC_ERR_ARG;
    }
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, 0x20, firmware_timer_vector, sizeof(firmware_timer_vector));
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, 0xf0000, &firmware_iret, 1);
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, 0x463, crtc_base, sizeof(crtc_base));
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, psp_address, psp, sizeof(psp));
    if (error == UC_ERR_OK && fix_flight) {
        error = flight_patch(cpu, image, entry->image_size, (uint32_t)image_address,
                             &trace.physics);
        if (error == UC_ERR_ARG)
            fprintf(stderr, "stunt-island: --fix-flight requires matching flight routines (try --no-fix-flight)\n");
    }
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, image_address, image, entry->image_size);
    if (error == UC_ERR_OK)
        error = uc_reg_write_batch(cpu, registers, values, SDL_arraysize(registers));
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &interrupt_hook, UC_HOOK_INTR, trace_interrupt, &trace, 1, 0);
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &input_hook, UC_HOOK_INSN, read_port, &trace, 1, 0,
                            UC_X86_INS_IN);
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &output_hook, UC_HOOK_INSN, write_port, &trace, 1, 0,
                            UC_X86_INS_OUT);
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &block_hook, UC_HOOK_BLOCK, present_frame, &trace, 1, 0);
    if (error == UC_ERR_OK && trace.render.active)
        error = uc_hook_add(cpu, &flip_hook, UC_HOOK_CODE, flip_done, &trace,
                            trace.render.flip_return, trace.render.flip_return);
    if (error == UC_ERR_OK && !editor && !trace.snapshot)
        error = install_absolute_mouse(&trace, cpu, image, entry->image_size, image_address);
    if (error == UC_ERR_OK && !editor && (gl || !trace.snapshot)) {
        trace.menu = game_menu_create(directory, gl);
        if (!trace.menu)
            error = UC_ERR_NOMEM;
    }
    if (error == UC_ERR_OK && gl) {
        trace.live = live_create(cpu, image, entry->image_size, image_address, entry->ss,
                                 &trace.render, directory, vr, trace.menu);
        if (!trace.live && gl_needed) {
            fprintf(stderr, "stunt-island: cannot initialize the live GL renderer\n");
            error = UC_ERR_ARG;
        } else if (!trace.live) {
            fprintf(stderr, "stunt-island: no live GL renderer (%s); drawing at 320x200\n",
                    SDL_GetError());
            SDL_GL_ResetAttributes();
            free(trace.menu); /* It has entries for that renderer. */
            trace.menu = trace.snapshot ? NULL : game_menu_create(directory, false);
            if (!trace.menu && !trace.snapshot)
                error = UC_ERR_NOMEM;
        }
    }
    if (error == UC_ERR_OK && hires) {
        trace.hires = hires_create(cpu, image, entry->image_size, (uint32_t)image_address,
                                   &trace.render, hires);
        trace.hires_frame = trace.hires ? malloc((size_t)STUNT_FRAME_BYTES * hires * hires) : NULL;
        if (trace.hires_frame) {
            printf("High-resolution 3D at %dx%d\n", STUNT_WIDTH * hires, STUNT_HEIGHT * hires);
        } else {
            hires_destroy(trace.hires);
            trace.hires = NULL;
            fprintf(stderr, "stunt-island: no matching 3D renderer routines; drawing at 320x200\n");
        }
    }
    if (error == UC_ERR_OK && wide) {
        trace.wide = wide_create(cpu, image, entry->image_size, (uint32_t)image_address,
                                 &trace.render, trace.hires);
        size_t scale = trace.hires ? (size_t)hires_scale(trace.hires) : 1;
        trace.wide_frame = trace.wide ? malloc((size_t)(STUNT_WIDTH + 2 * WIDE_MAX_SIDE) *
                                               STUNT_HEIGHT * scale * scale) : NULL;
        if (!trace.wide_frame) {
            wide_destroy(trace.wide);
            trace.wide = NULL;
            fprintf(stderr, "stunt-island: no matching 3D view routines; widescreen is off\n");
        }
    }
    const char *report = getenv("STUNT_REPORT");
    if (error == UC_ERR_OK && !editor && report && *report) {
        trace.report = report_create(cpu, image, entry->image_size, (uint32_t)image_address,
                                     atoi(report) > 1 ? 2 : 1);
        if (!trace.report)
            fprintf(stderr, "stunt-island: no matching main loop and view routines; "
                            "STUNT_REPORT is off\n");
    }
    if (error == UC_ERR_OK && scene) {
        trace.launch = launch_create(cpu, image, entry->image_size, (uint32_t)image_address);
        if (!trace.launch) {
            fprintf(stderr, "stunt-island: --set requires the original menu and take routines\n");
            error = UC_ERR_ARG;
        }
    }
    /* Host setup, including shader compilation, precedes the guest clock. */
    trace.clock_real = SDL_GetTicksNS();
    uint64_t deadline = trace.clock_real + UINT64_C(5000000000);
    trace.snapshot_deadline = snapshot ? deadline : 0;
    QuickSlot *slot = NULL;
    while (error == UC_ERR_OK) {
        uint64_t now = SDL_GetTicksNS();
        if (snapshot && now >= deadline)
            break;
        trace.pending_irq = 0;
        trace.divide_pending = false;
        trace.quick_action = QUICK_NONE;
        error = uc_emu_start(cpu, start, REAL_MODE_SIZE,
                             snapshot ? (deadline - now) / 1000 + 1 : 0,
                             snapshot ? SNAPSHOT_INSTRUCTION_LIMIT : 0);
        if (error == UC_ERR_OK)
            error = trace.error;
        if (error == UC_ERR_OK)
            error = trace.physics.error;
        if (error != UC_ERR_OK || trace.quit || trace.stopped || trace.video_failed)
            break;
        /* An IRQ stops at a block boundary. If the camera hook also ran,
           let it capture a fresh snapshot after the interrupt returns. */
        if (trace.pending_irq) {
            wide_cancel_pending(trace.wide);
            launch_cancel_pending(trace.launch);
            error = enter_irq(cpu, trace.pending_irq, trace.last_block, &start);
        } else if (launch_pending(trace.launch)) {
            error = launch_run(trace.launch, cpu, &start);
        } else if (wide_pending(trace.wide)) {
            error = wide_run(trace.wide, cpu, side_pass_fault, service_live_irq,
                             &trace, &start);
            close_side_pass_files(&trace);
            trace.divide_pending = false;
            if (error == UC_ERR_OK)
                error = trace.error;
        } else if (trace.divide_pending) {
            error = enter_irq(cpu, 0, trace.last_block, &start);
        } else if (trace.quick_action == QUICK_SAVE) {
            quick_save(&slot, cpu, &trace);
            start = trace.last_block;
        } else if (trace.quick_action == QUICK_LOAD) {
            error = quick_load(slot, cpu, &trace);
            start = trace.last_block;
        } else {
            break;
        }
    }
    quick_free(slot);
    free(trace.script);
    dos_close_files(&trace.dos);
    report_destroy(trace.report);
    launch_destroy(trace.launch);
    live_destroy(trace.live);
    free(trace.menu);
    if (trace.menu_texture)
        SDL_DestroyTexture(trace.menu_texture);
    hires_destroy(trace.hires);
    free(trace.hires_frame);
    wide_destroy(trace.wide);
    free(trace.wide_frame);
    uc_close(cpu);

    if (error != UC_ERR_OK)
        fprintf(stderr, "stunt-island: x86 execution failed: %s\n", uc_strerror(error));
    else if (trace.snapshot_failed)
        fprintf(stderr, "stunt-island: could not capture '%s': %s\n", snapshot, SDL_GetError());
    else if (trace.video_failed)
        fprintf(stderr, "stunt-island: SDL3 video failed: %s\n", SDL_GetError());
    else if (!trace.stopped && !trace.quit && !(snapshot && trace.visible_frame))
        fprintf(stderr, "Guest reached the execution limit at linear %05llx, last input port %04x\n",
                (unsigned long long)trace.last_block, trace.last_input);

    if (trace.gamepad)
        SDL_CloseGamepad(trace.gamepad);
    stunt_midi_close(trace.midi_output);
    stunt_sound_destroy(&trace.sound);
    stunt_video_destroy(&trace.video);
    SDL_DestroyRenderer(trace.renderer);
    SDL_DestroyWindow(trace.window);
    return error == UC_ERR_OK && !trace.video_failed && !trace.stopped &&
           (trace.quit || (snapshot && trace.visible_frame));
}

/* Numbered scenes stamp two digits onto VAULT\SCENE00.TKE. SCN00.TKE keeps
   the same two digits and leaves two more characters of the 8.3 stem free.
   docs/FILENAMES.md records why a longer name cannot be loaded back. */
static bool shorten_scene_takes(uint8_t *image, size_t size)
{
    const Signature number = SIGNATURE(
        0xd4, 0x0a,                   /* aam 10 */
        0x05, 0x30, 0x30,             /* add ax, 0x3030 */
        0x86, 0xc4,                   /* xchg ah, al */
        0xa3, ANY, ANY,               /* mov [scene_digits], ax */
        0xbe, ANY, ANY);              /* mov si, scene_template */
    size_t code;
    if (!signature_find_unique(image, size, &number, &code))
        return false;
    unsigned digits = image[code + 8] | ((unsigned)image[code + 9] << 8);
    unsigned templ = image[code + 11] | ((unsigned)image[code + 12] << 8);
    if (digits != templ + 11)
        return false;

    const char old_name[] = "VAULT\\SCENE00.TKE";
    size_t text = 0;
    unsigned found = 0;
    for (size_t offset = 0; offset + sizeof(old_name) <= size; ++offset) {
        if (memcmp(image + offset, old_name, sizeof(old_name)) != 0)
            continue;
        text = offset;
        ++found;
    }
    if (found != 1 || text < templ)
        return false;

    bool linked = false;
    const Signature load_ds = SIGNATURE(0xb8, ANY, ANY, 0x8e, 0xd8);
    for (size_t offset = 0; offset + load_ds.count <= size; ++offset) {
        if (!signature_matches(image, size, offset, &load_ds))
            continue;
        unsigned ds = image[offset + 1] | ((unsigned)image[offset + 2] << 8);
        if (ds < LOAD_SEGMENT)
            continue;
        size_t base = (size_t)(ds - LOAD_SEGMENT) * 16;
        if (base + templ != text || base + digits + 1 >= size)
            continue;
        if (image[base + digits] != '0' || image[base + digits + 1] != '0')
            return false;
        linked = true;
        break;
    }
    if (!linked)
        return false;

    memcpy(image + text, "VAULT\\SCN00.TKE", 15);
    image[text + 15] = 0;
    image[text + 16] = 0;
    unsigned shifted = templ + 9;
    image[code + 8] = (uint8_t)shifted;
    image[code + 9] = (uint8_t)(shifted >> 8);
    return true;
}

static bool enable_lod8(uint8_t *image, size_t size)
{
    const uint8_t prefix[] = {0xf7, 0x26};
    const uint8_t suffix[] = {0x03, 0xd3, 0x3b, 0xca, 0x7f, 0x1b};
    const uint8_t replacement[] = {0x89, 0xc2, 0xc1, 0xe2, 0x03, 0x90};
    uint8_t *match = NULL;
    for (size_t offset = 0; offset + 4 + sizeof(suffix) <= size; ++offset) {
        if (!memcmp(image + offset, prefix, sizeof(prefix)) &&
            !memcmp(image + offset + 4, suffix, sizeof(suffix))) {
            if (match)
                return false;
            match = image + offset;
        }
    }
    if (!match)
        return false;
    memcpy(match, replacement, sizeof(replacement));
    return true;
}

/* GOG.com ships the game as an Inno Setup installer. innoextract unpacks it. */
static bool is_inno_setup(const uint8_t *data, size_t size)
{
    const char mark[] = "Inno Setup";
    const size_t mark_len = sizeof(mark) - 1;
    size_t limit = size < 512 * 1024 ? size : 512 * 1024;
    if (limit < mark_len)
        return false;
    for (size_t index = 0; index <= limit - mark_len; ++index) {
        if (memcmp(data + index, mark, mark_len) == 0)
            return true;
    }
    return false;
}

static int mkdir_parents(char *path)
{
    for (char *slash = path + 1; *slash; ++slash) {
        if (*slash != '/')
            continue;
        *slash = '\0';
        if (mkdir(path, 0755) && errno != EEXIST)
            return -1;
        *slash = '/';
    }
    if (mkdir(path, 0755) && errno != EEXIST)
        return -1;
    return 0;
}

static int run_command(char *const argv[])
{
    pid_t pid;
    int error = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (error) {
        errno = error;
        return -1;
    }
    int status;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return -1;
    return 0;
}

/* Unpack the GOG installer into the XDG cache and return app/STUNT.EXE.
   The caller frees the path. A matching size and mtime reuses the cache. */
static char *extract_gog_installer(const char *installer)
{
    struct stat info;
    if (stat(installer, &info)) {
        fprintf(stderr, "stunt-island: could not stat '%s': %s\n", installer, strerror(errno));
        return NULL;
    }
    const char *cache_home = user_dir(USER_CACHE);
    if (!cache_home)
        return NULL;
    char cache[1024];
    snprintf(cache, sizeof(cache), "%s/gog-%lld-%lld", cache_home, (long long)info.st_size,
             (long long)info.st_mtime);

    char *executable = NULL;
    if (SDL_asprintf(&executable, "%s/app/STUNT.EXE", cache) < 0)
        return NULL;
    if (access(executable, R_OK) == 0)
        return executable;

    char *rm[] = { "rm", "-rf", cache, NULL };
    if (run_command(rm)) {
        fprintf(stderr, "stunt-island: could not clear '%s': %s\n", cache, strerror(errno));
        goto fail;
    }
    if (mkdir_parents(cache)) {
        fprintf(stderr, "stunt-island: could not create '%s': %s\n", cache, strerror(errno));
        goto fail;
    }
    fprintf(stderr, "stunt-island: extracting '%s' with innoextract\n", installer);
    char *extract[] = {
        "innoextract", "-e", "-s", "-m", "-d", cache, "-I", "app", (char *)installer, NULL
    };
    if (run_command(extract) || access(executable, R_OK)) {
        fprintf(stderr, "stunt-island: innoextract failed on '%s'\n", installer);
        goto fail;
    }
    return executable;
fail:
    SDL_free(executable);
    return NULL;
}

static void print_help(bool editor)
{
    if (editor) {
        puts("Run the Stunt Island development editor with SDL3.\n"
             "\nUsage: stunt-editor-sdl3 [-o FILE.bmp] [SD.EXE]\n"
             "\n  SD.EXE        Defaults to ../sitools/SD.EXE.\n"
             "  -o, --output  Run for up to five seconds and save the last visible frame.\n"
             "  -h, --help    Show this help and exit.\n"
             "  --            Treat all remaining arguments as paths.");
        return;
    }
    puts("Run the original Stunt Island DOS executable with the Linux SDL3 host.\n"
         "\n"
         "Usage: stunt-island [OPTIONS] [GAME]\n"
         "\n"
         "  GAME          The game directory or its STUNT.EXE, or the GOG\n"
         "                setup_stunt_island_*.exe installer. The installer is\n"
         "                unpacked with innoextract into the XDG cache. Without\n"
         "                GAME, use $STUNT_ISLAND_DATA or ask for it in a window,\n"
         "                and remember the answer.\n"
         "\n"
         "Options:\n"
         "  -h, --help    Show this help and exit.\n"
         "  -v, --version Show the version and exit.\n"
         "  --config-dir DIR, --state-dir DIR, --cache-dir DIR\n"
         "                Use these instead of the XDG directories.\n"
         "  --show-paths  Show the directories and exit.\n"
         "  -o, --output FILE.bmp\n"
         "                Run for up to five seconds and save the last visible\n"
         "                frame.\n"
         "  --lod8        Enable the 8x renderer detail patch in memory.\n"
         "  --original    Start with the original 320x200 graphics (Alt+G switches).\n"
         "  --gl          Require the live 3D views at window resolution, which are the\n"
         "                default, or use them for --output.\n"
         "  --hires[=N]   Instead, let the game's own renderer draw at N times 320x200\n"
         "                (2-8, default 4).\n"
         "  --vr          Show gameplay and DOS screens in OpenXR (implies --gl).\n"
         "  -f, --fullscreen  Start in fullscreen (F11 or Alt+Enter toggles).\n"
         "  --wide        Extend the views of the game's own renderer into the window's\n"
         "                sides.\n"
         "  --fps N       Limit guest frame flips per guest second (1-1000).\n"
         "  --fix-flight  Preserve fractional pitch and roll rate changes (default).\n"
         "  --no-fix-flight  Use the original pitch and roll rate limiters.\n"
         "  --set FILE    Skip the menus and start a take of a .SET scene file.\n"
         "  --no-fail     Disable scripted failure events in the --set scene.\n"
         "  --            Treat all remaining arguments as paths.\n"
         "\n"
         "Press F12 or gamepad Start for views, flight controls and the keyboard.\n"
         "Set STUNT_TRACE=1 to log guest interrupts and CPU startup state.\n"
         "Set STUNT_SOUNDFONT to a SoundFont path or an empty value to mute MIDI.\n"
         "Use SDL_VIDEODRIVER=dummy with --output on headless systems.\n"
         "See README.md for launcher examples and docs/CONTROLS.md for shortcuts.");
}

/* The directory of the game, its program or the installer from GOG */
static bool is_game(const char *path, void *user)
{
    (void)user;
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(path, &info))
        return false;
    if (info.type == SDL_PATHTYPE_FILE) {
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        return !SDL_strcasecmp(name, "STUNT.EXE") ||
               !SDL_strncasecmp(name, "setup_stunt_island", strlen("setup_stunt_island"));
    }
    char *program = NULL;
    bool found = SDL_asprintf(&program, "%s/STUNT.EXE", path) >= 0 && SDL_GetPathInfo(program, NULL);
    SDL_free(program);
    return found;
}

int main(int argc, char **argv)
{
    bool editor = argc > 1 && !strcmp(argv[1], "--editor");
    const char *executable = NULL;
    const char *output = NULL;
    bool lod8 = false;
    int hires = 0;
    bool gl = false, vr = false, fullscreen = false, original = false;
    bool wide = false;
    unsigned fps = 0;
    bool fix_flight = !editor;
    const char *scene = NULL;
    bool no_fail = false;
    bool options = true, show_paths = false;
    user_dirs_init("stunt-island");
    for (int index = editor ? 2 : 1; index < argc; ++index) {
        const char *argument = argv[index];
        if (options && !strcmp(argument, "--")) {
            options = false;
        } else if (options && (!strcmp(argument, "-h") || !strcmp(argument, "--help"))) {
            print_help(editor);
            return 0;
        } else if (options && (!strcmp(argument, "-v") || !strcmp(argument, "--version"))) {
            puts("stunt-island " STUNT_VERSION);
            return 0;
        } else if (options && !strcmp(argument, "--show-paths")) {
            show_paths = true;
        } else if (options && index + 1 < argc && user_dirs_option(argument, argv[index + 1])) {
            ++index;
        } else if (options && !editor && !strcmp(argument, "--lod8")) {
            lod8 = true;
        } else if (options && !editor && !strcmp(argument, "--wide")) {
            wide = true;
        } else if (options && !editor && !strcmp(argument, "--gl")) {
            gl = true;
        } else if (options && !editor && !strcmp(argument, "--original")) {
            original = true;
        } else if (options && !editor && (!strcmp(argument, "-f") || !strcmp(argument, "--fullscreen"))) {
            fullscreen = true;
        } else if (options && !editor && !strcmp(argument, "--vr")) {
            gl = vr = true;
        } else if (options && !editor && !strcmp(argument, "--fix-flight")) {
            fix_flight = true;
        } else if (options && !editor && !strcmp(argument, "--no-fix-flight")) {
            fix_flight = false;
        } else if (options && !editor && !strcmp(argument, "--no-fail")) {
            no_fail = true;
        } else if (options && !editor &&
                   (!strcmp(argument, "--fps") || !strncmp(argument, "--fps=", 6))) {
            const char *value = argument[5] == '=' ? argument + 6 :
                                index + 1 < argc ? argv[++index] : "";
            char *end;
            long rate = strtol(value, &end, 10);
            if (*end || rate < 1 || rate > 1000) {
                fprintf(stderr, "stunt-island: --fps expects an integer from 1 to 1000\n");
                return 2;
            }
            fps = (unsigned)rate;
        } else if (options && !editor && !strcmp(argument, "--set")) {
            if (++index == argc) {
                fprintf(stderr, "stunt-island: --set expects a .SET file\n");
                return 2;
            }
            scene = argv[index];
        } else if (options && !editor && !strncmp(argument, "--set=", 6)) {
            scene = argument + 6;
        } else if (options && (!strcmp(argument, "-o") || !strcmp(argument, "--output"))) {
            if (++index == argc) {
                fprintf(stderr, "stunt-island: %s expects a .bmp file\n", argument);
                return 2;
            }
            output = argv[index];
        } else if (options && !strncmp(argument, "--output=", 9)) {
            output = argument + 9;
        } else if (options && !editor && !strcmp(argument, "--hires")) {
            hires = 4;
        } else if (options && !editor && !strncmp(argument, "--hires=", 8)) {
            char *end;
            long scale = strtol(argument + 8, &end, 10);
            if (*end || end == argument + 8 || scale < 2 || scale > HIRES_MAX_SCALE) {
                fprintf(stderr, "stunt-island: --hires expects a scale from 2 to %d\n", HIRES_MAX_SCALE);
                return 2;
            }
            hires = (int)scale;
        } else if (options && argument[0] == '-') {
            fprintf(stderr, "stunt-island: unknown option '%s'. See --help.\n", argument);
            return 2;
        } else if (!executable) {
            executable = argument;
        } else {
            fprintf(stderr, "stunt-island: unexpected argument '%s'. See --help.\n", argument);
            return 2;
        }
    }
    if (show_paths) {
        user_dirs_show(stdout);
        return 0;
    }
    if (output && !*output) {
        fprintf(stderr, "stunt-island: --output expects a .bmp file\n");
        return 2;
    }
    if (gl && (wide || hires)) {
        fprintf(stderr, "stunt-island: --gl and --vr cannot be combined with --wide or --hires\n");
        return 2;
    }
    /* The live renderer is the default. A capture is of the original frame. */
    bool gl_needed = gl;
    if (!editor && !output && !wide && !hires)
        gl = true;
    if (!executable && editor)
        executable = "../sitools/SD.EXE";
    if (no_fail && !scene) {
        fprintf(stderr, "stunt-island: --no-fail requires --set FILE\n");
        return 2;
    }

    report_program("stunt-island", STUNT_VERSION);
    user_dirs_show(stderr);
    if (!executable) {
        const char *script = getenv("STUNT_SCRIPT");
        const GameData wanted = {
            .title = "Stunt Island",
            .expected = "Choose STUNT.EXE in the directory of the game, or the installer from GOG, "
                        "setup_stunt_island_*.exe.",
            .variable = "STUNT_ISLAND_DATA",
            .settings = user_dir(USER_CONFIG),
            .key = "game",
            .filter_name = "Programs",
            .filter = "exe;EXE",
            .fullscreen = fullscreen,
            .valid = is_game,
        };
        SDL_SetAppMetadata("Stunt Island", STUNT_VERSION, "stunt-island");
        executable = game_data_find(&wanted, NULL, !output && !(script && *script));
        if (!executable)
            return 1;
    }
    char in_directory[1024];
    struct stat info;
    if (!stat(executable, &info) && S_ISDIR(info.st_mode)) {
        snprintf(in_directory, sizeof(in_directory), "%s/%s", executable, editor ? "SD.EXE" : "STUNT.EXE");
        executable = in_directory;
    }

    char *extracted = NULL;
    size_t file_size;
    uint8_t *file = SDL_LoadFile(executable, &file_size);
    if (!file) {
        fprintf(stderr, "stunt-island: could not read '%s': %s\n", executable, SDL_GetError());
        return 1;
    }
    if (!editor && is_inno_setup(file, file_size)) {
        SDL_free(file);
        file = NULL;
        extracted = extract_gog_installer(executable);
        if (!extracted)
            return 1;
        executable = extracted;
        file = SDL_LoadFile(executable, &file_size);
        if (!file) {
            fprintf(stderr, "stunt-island: could not read '%s': %s\n", executable, SDL_GetError());
            SDL_free(extracted);
            return 1;
        }
    }

    size_t capacity = CONVENTIONAL_END * 16 - LOAD_SEGMENT * 16;
    uint8_t *image = malloc(capacity);
    if (!image) {
        SDL_free(file);
        SDL_free(extracted);
        fprintf(stderr, "stunt-island: could not allocate the guest load image\n");
        return 1;
    }
    MzEntry entry;
    const char *error = editor
                        ? mz_load(file, file_size, LOAD_SEGMENT, image, capacity, &entry)
                        : mz_load_lz91(file, file_size, LOAD_SEGMENT, image, capacity, &entry);
    SDL_free(file);

    int scene_fd = -1;
    char scene_fd_path[64];
    bool ok = false;
    if (error) {
        fprintf(stderr, "stunt-island: could not load '%s': %s\n", executable, error);
    } else if (!editor && !shorten_scene_takes(image, entry.image_size)) {
        fprintf(stderr, "stunt-island: could not retarget scene takes to SCN00.TKE in '%s'\n",
                executable);
    } else if (lod8 && !enable_lod8(image, entry.image_size)) {
        fprintf(stderr, "stunt-island: --lod8 requires one matching renderer routine in '%s'\n",
                executable);
    } else {
        if (scene) {
            size_t scene_size;
            uint8_t *data = SDL_LoadFile(scene, &scene_size);
            bool valid = data && launch_valid_set(data, scene_size);
            if (!data) {
                fprintf(stderr, "stunt-island: could not read '%s': %s\n", scene, SDL_GetError());
            } else if (!valid) {
                fprintf(stderr, "stunt-island: '%s' is not a .SET scene file\n", scene);
            } else if (no_fail) {
                scene_fd = copy_scene_without_failures(data, scene_size);
                if (scene_fd < 0)
                    fprintf(stderr, "stunt-island: could not prepare '%s': %s\n", scene, strerror(errno));
            }
            SDL_free(data);
            if (!valid || (no_fail && scene_fd < 0)) {
                free(image);
                SDL_free(extracted);
                return 1;
            }
            if (no_fail) {
                snprintf(scene_fd_path, sizeof(scene_fd_path), "/proc/self/fd/%d", scene_fd);
                scene = scene_fd_path;
            }
        }
        printf("Loaded '%s'%s%s\n", executable, lod8 ? " with 8x renderer detail" : "",
               editor ? "" : "; scene takes use SCN00.TKE");
        if (getenv("STUNT_TRACE"))
            printf("Guest image: %zu bytes, %zu relocations, entry %04x:%04x, stack %04x:%04x, PSP %04x\n",
                   entry.image_size, entry.relocations, entry.cs, entry.ip,
                   entry.ss, entry.sp, entry.psp);

        char *path = SDL_strdup(executable);
        if (!path) {
            fprintf(stderr, "stunt-island: could not allocate the game directory path\n");
        } else {
            const char *directory = dirname(path);
            int root = open(directory, O_RDONLY | O_DIRECTORY);
            if (root < 0) {
                fprintf(stderr, "stunt-island: could not open game directory '%s': %s\n",
                        directory, strerror(errno));
            } else {
                int config_root = root, state_root = root;
                if (editor || dos_open_user_dirs(&config_root, &state_root)) {
                    if (vr)
                        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
                    SDL_SetAppMetadata("Stunt Island", STUNT_VERSION, "stunt-island");
                    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
                        ok = run_game(image, &entry, root, config_root, state_root, output, hires, wide,
                                      scene, editor, fps, fix_flight, directory, gl, gl_needed,
                                      original, vr, fullscreen);
                        SDL_Quit();
                    } else {
                        fprintf(stderr, "stunt-island: could not initialize SDL3: %s\n",
                                SDL_GetError());
                    }
                    if (!editor) {
                        close(state_root);
                        close(config_root);
                    }
                }
                close(root);
            }
            SDL_free(path);
        }
    }

    if (scene_fd >= 0)
        close(scene_fd);
    free(image);
    SDL_free(extracted);
    if (ok && output)
        printf("Saved frame to '%s'\n", output);
    return ok ? 0 : 1;
}
