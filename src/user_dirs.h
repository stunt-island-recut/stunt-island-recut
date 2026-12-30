/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* The directories of the user's files, from gamepkgstd (DIR-4 to DIR-12).
   The projects have copies of this file: change it there first. */

#ifndef USER_DIRS_H
#define USER_DIRS_H

#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { USER_CONFIG, USER_STATE, USER_DATA, USER_CACHE, USER_DIR_COUNT } UserDir;

/* First, with the name of the program in lower case. */
void user_dirs_init(const char *game);

/* Takes --config-dir, --state-dir, --user-data-dir and --cache-dir. */
bool user_dirs_option(const char *option, const char *directory);

/* In UTF-8, without a slash at the end, or NULL after a message if there is
   none. The directory may not exist yet. The path stays valid until the end. */
const char *user_dir(UserDir kind);

/* All directories and where they come from: to stdout for --show-paths, to
   stderr for the startup report. */
void user_dirs_show(FILE *out);

/* Creates a directory with its parents, or prints why it cannot. */
bool user_dir_create(const char *path);

#ifdef __cplusplus
}
#endif

#endif
