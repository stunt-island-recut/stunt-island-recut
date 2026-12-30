/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "user_dirs.h"

#include <SDL3/SDL.h>
#include <string.h>

typedef struct {
    const char *name, *option, *variable, *fallback;
} Kind;

static const Kind kinds[USER_DIR_COUNT] = {
    [USER_CONFIG] = { "config", "--config-dir", "XDG_CONFIG_HOME", ".config" },
    [USER_STATE] = { "state", "--state-dir", "XDG_STATE_HOME", ".local/state" },
    [USER_DATA] = { "data", "--user-data-dir", "XDG_DATA_HOME", ".local/share" },
    [USER_CACHE] = { "cache", "--cache-dir", "XDG_CACHE_HOME", ".cache" },
};

static const char *game_name;
static char *paths[USER_DIR_COUNT];
static const char *origins[USER_DIR_COUNT];

static char *format(const char *base, const char *middle, const char *end)
{
    char *path = NULL;
    size_t length = strlen(base);
    while (length > 1 && base[length - 1] == '/')
        --length;
    if (SDL_asprintf(&path, "%.*s%s%s%s%s", (int)length, base, *middle ? "/" : "", middle, *end ? "/" : "", end) < 0)
        return NULL;
#ifdef _WIN32
    for (char *p = path; *p; ++p)
        if (*p == '\\')
            *p = '/';
#endif
    return path;
}

/* The portable mode: a directory userdata next to the program. */
static char *find_userdata(void)
{
    const char *base = SDL_GetBasePath();
    char *path = base ? format(base, "userdata", "") : NULL;
    SDL_PathInfo info;
    if (path && SDL_GetPathInfo(path, &info) && info.type == SDL_PATHTYPE_DIRECTORY)
        return path;
    SDL_free(path);
    return NULL;
}

void user_dirs_init(const char *game)
{
    game_name = game;
    char *userdata = find_userdata();
    for (int i = 0; i < USER_DIR_COUNT; ++i) {
        const Kind *kind = &kinds[i];
        if (userdata) {
            paths[i] = format(userdata, kind->name, "");
            origins[i] = "userdata";
            continue;
        }
#ifdef _WIN32
        const char *variable = i == USER_CONFIG || i == USER_STATE ? "APPDATA" : "LOCALAPPDATA";
        const char *base = SDL_getenv(variable);
        if (base && *base) {
            paths[i] = format(base, game, kind->name);
            origins[i] = variable;
        }
#else
        const char *base = SDL_getenv(kind->variable), *home = SDL_getenv("HOME");
        if (base && *base == '/') {
            paths[i] = format(base, game, "");
            origins[i] = kind->variable;
        } else if (home && *home == '/') {
            paths[i] = format(home, kind->fallback, game);
            origins[i] = "default";
        }
#endif
    }
    SDL_free(userdata);
}

bool user_dirs_option(const char *option, const char *directory)
{
    for (int i = 0; i < USER_DIR_COUNT; ++i)
        if (!strcmp(option, kinds[i].option)) {
            SDL_free(paths[i]);
            paths[i] = format(directory, "", "");
            origins[i] = kinds[i].option;
            return true;
        }
    return false;
}

const char *user_dir(UserDir kind)
{
    if (!paths[kind])
#ifdef _WIN32
        fprintf(stderr, "%s: no %s directory, %%APPDATA%% is not set\n", game_name, kinds[kind].name);
#else
        fprintf(stderr, "%s: no %s directory, neither %s nor HOME is an absolute path\n", game_name,
                kinds[kind].name, kinds[kind].variable);
#endif
    return paths[kind];
}

void user_dirs_show(FILE *out)
{
    for (int i = 0; i < USER_DIR_COUNT; ++i)
        fprintf(out, "%-7s %s (%s)\n", kinds[i].name, paths[i] ? paths[i] : "none",
               paths[i] ? origins[i] : "no home directory");
}

bool user_dir_create(const char *path)
{
    /* Creates the parents too. */
    if (SDL_CreateDirectory(path))
        return true;
    fprintf(stderr, "%s: cannot create %s: %s\n", game_name, path, SDL_GetError());
    return false;
}
