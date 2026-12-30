/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* From gamepkgstd. The projects have copies of this file: change it there first. */

#include "game_data.h"

#include "app_icon.h"

#include <SDL3/SDL.h>
#include <stdio.h>

enum { WIDTH = 480, HEIGHT = 270, LETTER = 8, COLUMNS = WIDTH / LETTER - 4, MOST = 12, PADS = 8 };

typedef struct {
    char *path[MOST]; /* The last one chosen first */
    int count;
} Known;

/* The file of the choices */

static char *list_file(const GameData *wanted)
{
    char *path = NULL;
    if (wanted->settings && *wanted->settings &&
        SDL_asprintf(&path, "%s/%s.path", wanted->settings, wanted->key) < 0)
        path = NULL;
    return path;
}

static void known_add(Known *k, const char *path, bool first)
{
    char *copy = SDL_strdup(path);
    if (!copy)
        return;
    int at = 0;
    while (at < k->count && SDL_strcmp(k->path[at], path))
        at++;
    if (at < k->count && !first) {
        SDL_free(copy);
        return;
    }
    if (at == k->count && k->count < MOST)
        k->count++;
    else if (at == k->count)
        at--; /* The oldest one goes. */
    SDL_free(k->path[at]);
    if (first) {
        for (; at > 0; at--)
            k->path[at] = k->path[at - 1];
    }
    k->path[at] = copy;
}

static void known_load(const GameData *wanted, Known *k)
{
    char *name = list_file(wanted), *text = name ? (char *)SDL_LoadFile(name, NULL) : NULL;
    char *rest = NULL;
    for (char *line = text ? SDL_strtok_r(text, "\r\n", &rest) : NULL; line;
         line = SDL_strtok_r(NULL, "\r\n", &rest))
        known_add(k, line, false);
    SDL_free(text);
    SDL_free(name);
}

static void known_save(const GameData *wanted, const Known *k)
{
    char *name = list_file(wanted), *fresh = NULL;
    if (!name || !SDL_CreateDirectory(wanted->settings) || SDL_asprintf(&fresh, "%s.tmp", name) < 0) {
        SDL_free(name);
        return;
    }
    SDL_IOStream *out = SDL_IOFromFile(fresh, "wb");
    bool ok = out;
    for (int i = 0; ok && i < (wanted->several ? k->count : 1); i++)
        ok = SDL_IOprintf(out, "%s\n", k->path[i]) > 0;
    if (out && !SDL_CloseIO(out))
        ok = false;
    if (!ok || !SDL_RenamePath(fresh, name))
        fprintf(stderr, "Cannot write %s: %s\n", name, SDL_GetError());
    SDL_free(fresh);
    SDL_free(name);
}

static void known_free(Known *k)
{
    for (int i = 0; i < k->count; i++)
        SDL_free(k->path[i]);
    k->count = 0;
}

/* Also takes any file in the directory of the game. */
static char *accept(const GameData *wanted, const char *path)
{
    if (!path || !*path)
        return NULL;
    char *copy = SDL_strdup(path);
    if (copy && wanted->valid(copy, wanted->user))
        return copy;
    SDL_PathInfo info;
    if (copy && SDL_GetPathInfo(copy, &info) && info.type == SDL_PATHTYPE_FILE) {
        char *slash = SDL_strrchr(copy, '/');
#ifdef _WIN32
        char *other = SDL_strrchr(copy, '\\');
        if (other > slash)
            slash = other;
#endif
        if (slash && slash > copy) {
            *slash = 0;
            if (wanted->valid(copy, wanted->user))
                return copy;
        }
    }
    SDL_free(copy);
    return NULL;
}

/* The window */

typedef struct {
    const GameData *wanted;
    Known *known;
    SDL_Window *window;
    SDL_Renderer *renderer;
    int item, top; /* Row of the first item */
    bool dialog;   /* One is open. */
    char message[3 * COLUMNS];
} Asking;

static int items(const Asking *a)
{
    return a->known->count + (a->wanted->no_dialog ? 0 : 1) + 1;
}

static void text(SDL_Renderer *r, int row, Uint32 rgb, const char *line)
{
    SDL_SetRenderDrawColor(r, rgb >> 16, rgb >> 8 & 255, rgb & 255, 255);
    SDL_RenderDebugText(r, 2 * LETTER, row * 10, line);
}

/* Breaks at spaces, and long paths anywhere. Returns the row after it. */
static int wrapped(SDL_Renderer *r, int row, Uint32 rgb, const char *line)
{
    while (line && *line) {
        size_t n = SDL_strlen(line);
        if (n > COLUMNS) {
            for (n = COLUMNS; n && line[n] != ' '; n--)
                ;
            if (!n)
                n = COLUMNS;
        }
        char part[COLUMNS + 1];
        SDL_memcpy(part, line, n);
        part[n] = 0;
        text(r, row++, rgb, part);
        for (line += n; *line == ' '; line++)
            ;
    }
    return row;
}

static void draw(Asking *a)
{
    SDL_Renderer *r = a->renderer;
    SDL_SetRenderDrawColor(r, 16, 22, 32, 255);
    SDL_RenderClear(r);
    text(r, 2, 0xffd45a, a->wanted->title);
    int row = 4;
    if (!a->known->count)
        row = wrapped(r, row, 0xe8edf4, "Not found on this computer.");
    row = wrapped(r, row, 0xe8edf4, a->wanted->expected);
    row = wrapped(r, row, 0x9fb0c6, a->wanted->hint);
    if (*a->message)
        row = wrapped(r, row + 1, 0xff8a70, a->message);
    a->top = ++row;
    for (int i = 0; i < items(a); i++) {
        char line[COLUMNS + 1];
        if (i < a->known->count) {
            const char *path = a->known->path[i];
            size_t n = SDL_strlen(path);
            if (n > COLUMNS)
                SDL_snprintf(line, sizeof line, "...%s", path + n - COLUMNS + 3);
            else
                SDL_strlcpy(line, path, sizeof line);
        } else if (i == items(a) - 1)
            SDL_strlcpy(line, "Quit", sizeof line);
        else
            SDL_strlcpy(line, a->wanted->filter ? "Choose a file..." : "Choose a directory...",
                        sizeof line);
        if (i == a->item) {
            SDL_SetRenderDrawColor(r, 47, 74, 110, 255);
            SDL_RenderFillRect(r, &(SDL_FRect){LETTER, (row + i) * 10 - 1, WIDTH - 2 * LETTER, 10});
        }
        text(r, row + i, i == a->item ? 0xffffff : 0xc3cedd, line);
    }
    if (!a->wanted->no_dialog)
        text(r, HEIGHT / 10 - 2, 0x7f8fa6, "You can also drop it onto this window.");
    SDL_RenderPresent(r);
}

static Uint32 dialog_event(void)
{
    static Uint32 type;
    if (!type)
        type = SDL_RegisterEvents(1);
    return type;
}

/* On any thread, maybe after the window is gone. data1 is the path, data2 a message. */
static void SDLCALL dialog_done(void *user, const char *const *files, int filter)
{
    (void)user;
    (void)filter;
    SDL_Event e = {.user = {.type = dialog_event()}};
    if (!files)
        e.user.data2 = SDL_strdup(SDL_GetError());
    else if (*files)
        e.user.data1 = SDL_strdup(*files);
    SDL_PushEvent(&e);
}

static void open_dialog(Asking *a)
{
    static SDL_DialogFileFilter filters[2]; /* Has to stay until the end of the dialog. */
    a->dialog = true;
    if (a->wanted->filter) {
        filters[0] = (SDL_DialogFileFilter){a->wanted->filter_name, a->wanted->filter};
        filters[1] = (SDL_DialogFileFilter){"All files", "*"};
        SDL_ShowOpenFileDialog(dialog_done, NULL, a->window, filters, 2, NULL, false);
    } else
        SDL_ShowOpenFolderDialog(dialog_done, NULL, a->window, NULL, false);
}

/* The accepted path or NULL */
static char *try_path(Asking *a, const char *path)
{
    char *game = accept(a->wanted, path);
    if (!game)
        SDL_snprintf(a->message, sizeof a->message, "That is not it: %s", path);
    return game;
}

/* Returns whether to end. */
static bool choose(Asking *a, char **game)
{
    if (a->item == items(a) - 1)
        return true;
    if (a->item < a->known->count)
        *game = try_path(a, a->known->path[a->item]);
    else if (!a->dialog)
        open_dialog(a);
    return *game;
}

static bool event(Asking *a, SDL_Event *e, char **game)
{
    int step = 0;
    if (e->type == dialog_event()) {
        a->dialog = false;
        if (e->user.data1)
            *game = try_path(a, e->user.data1);
        else if (e->user.data2)
            SDL_snprintf(a->message, sizeof a->message, "There is no dialog for files here (%s).",
                         (const char *)e->user.data2);
        SDL_free(e->user.data1);
        SDL_free(e->user.data2);
        return *game;
    }
    SDL_ConvertEventToRenderCoordinates(a->renderer, e);
    switch (e->type) {
    case SDL_EVENT_QUIT:
        return true;
    case SDL_EVENT_DROP_FILE:
        *game = try_path(a, e->drop.data);
        return *game;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float y = e->type == SDL_EVENT_MOUSE_MOTION ? e->motion.y : e->button.y;
        int item = (int)SDL_floorf((y + 1) / 10) - a->top;
        if (item < 0 || item >= items(a))
            return false;
        a->item = item;
        return e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && e->button.button == SDL_BUTTON_LEFT &&
               choose(a, game);
    }
    case SDL_EVENT_KEY_DOWN:
        if (e->key.key == SDLK_ESCAPE)
            return true;
        if ((e->key.key == SDLK_RETURN || e->key.key == SDLK_KP_ENTER) && !e->key.repeat)
            return choose(a, game);
        step = (e->key.key == SDLK_DOWN) - (e->key.key == SDLK_UP);
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST)
            return true;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
            e->gbutton.button == SDL_GAMEPAD_BUTTON_START)
            return choose(a, game);
        step = (e->gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) -
               (e->gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP);
        break;
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: /* A gamepad has its own events. */
        if (!SDL_IsGamepad(e->jbutton.which))
            return choose(a, game);
        break;
    case SDL_EVENT_JOYSTICK_HAT_MOTION:
        if (!SDL_IsGamepad(e->jhat.which))
            step = (e->jhat.value == SDL_HAT_DOWN) - (e->jhat.value == SDL_HAT_UP);
        break;
    default:
        break;
    }
    a->item = (a->item + step + items(a)) % items(a);
    return false;
}

static char *ask_for(const GameData *wanted, Known *known)
{
    const SDL_InitFlags parts = SDL_INIT_VIDEO | SDL_INIT_GAMEPAD;
    Asking a = {.wanted = wanted, .known = known};
    char *game = NULL;
    if (!SDL_InitSubSystem(parts)) {
        fprintf(stderr, "Cannot ask in a window: %s\n", SDL_GetError());
        return NULL;
    }
    if (SDL_CreateWindowAndRenderer(wanted->title, 2 * WIDTH, 2 * HEIGHT,
                                    SDL_WINDOW_RESIZABLE |
                                        (wanted->fullscreen ? SDL_WINDOW_FULLSCREEN : 0),
                                    &a.window, &a.renderer)) {
        SDL_Gamepad *pads[PADS];
        SDL_Joystick *sticks[PADS];
        int pad_count = 0, stick_count = 0;
        bool done = false;
        app_icon_set(a.window);
        SDL_SetRenderLogicalPresentation(a.renderer, WIDTH, HEIGHT, SDL_LOGICAL_PRESENTATION_LETTERBOX);
        draw(&a);
        SDL_Event e;
        while (!done && SDL_WaitEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED && pad_count < PADS) {
                if ((pads[pad_count] = SDL_OpenGamepad(e.gdevice.which)))
                    pad_count++;
                continue;
            }
            if (e.type == SDL_EVENT_JOYSTICK_ADDED && !SDL_IsGamepad(e.jdevice.which) &&
                stick_count < PADS) {
                if ((sticks[stick_count] = SDL_OpenJoystick(e.jdevice.which)))
                    stick_count++;
                continue;
            }
            done = event(&a, &e, &game);
            draw(&a);
        }
        while (pad_count)
            SDL_CloseGamepad(pads[--pad_count]);
        while (stick_count)
            SDL_CloseJoystick(sticks[--stick_count]);
    } else
        fprintf(stderr, "Cannot ask in a window: %s\n", SDL_GetError());
    SDL_DestroyRenderer(a.renderer);
    SDL_DestroyWindow(a.window);
    /* The key that chose it is not for the game, nor is the end of this window. */
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    SDL_QuitSubSystem(parts);
    if (game) {
        known_add(known, game, true);
        known_save(wanted, known);
    }
    return game;
}

char *game_data_find(const GameData *wanted, const char *const *places, bool ask)
{
    const char *given = wanted->variable ? SDL_getenv(wanted->variable) : NULL;
    char *game = accept(wanted, given);
    if (given && *given && !game)
        fprintf(stderr, "%s: not the game: %s\n", wanted->variable, given);
    for (int i = 0; !game && places && places[i]; i++)
        game = accept(wanted, places[i]);
    Known known = {0};
    if (!game)
        known_load(wanted, &known);
    if (!wanted->several || !ask)
        for (int i = 0; !game && i < known.count; i++)
            game = accept(wanted, known.path[i]);
    if (!game) {
        if (!known.count || !ask)
            fprintf(stderr, "%s: not found. %s\n", wanted->title, wanted->expected);
        if (ask)
            game = ask_for(wanted, &known);
    }
    if (game)
        fprintf(stderr, "%s: %s\n", wanted->title, game);
    known_free(&known);
    return game;
}
