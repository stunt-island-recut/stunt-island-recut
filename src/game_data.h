/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* Finds the original game when none is given, and asks for it in a window if it
   is nowhere (OPT-10, INT-7), from gamepkgstd. The projects have copies of this
   file: change it there first. */

#ifndef GAME_DATA_H
#define GAME_DATA_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *title;    /* Of the window: the name of the game */
    const char *expected; /* "Expected a directory with WRF.DAT, from GOG." */
    const char *hint;     /* One more line, or NULL */
    const char *variable; /* "WRF_DATA", or NULL */
    const char *settings; /* The directory for settings, user_dir(USER_CONFIG), or NULL */
    const char *key;      /* The choice is kept there in <key>.path. */
    /* What a file is called and its endings, "adf;zip". NULL to ask for a directory. */
    const char *filter_name, *filter;
    bool several;   /* There are several games: always show the ones that were chosen before. */
    bool fullscreen;
    bool no_dialog; /* A device where nobody can use a dialog for files */
    /* Whether that is the game. It may say on stderr why not. */
    bool (*valid)(const char *path, void *user);
    void *user;
} GameData;

/* Looks at the variable, the places, which end with NULL, and what was chosen
   before. Then it asks, or prints what is missing if it must not ask. The
   program must have called SDL_SetAppMetadata(). Returns a
   path for SDL_free(), or NULL if there is no game. */
char *game_data_find(const GameData *wanted, const char *const *places, bool ask);

#ifdef __cplusplus
}
#endif

#endif
