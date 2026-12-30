/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "user-dirs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int make_directories(char *path)
{
    for (char *end = path + 1; *end; ++end) {
        if (*end != '/')
            continue;
        *end = '\0';
        int result = mkdir(path, 0700);
        *end = '/';
        if (result < 0 && errno != EEXIST)
            return -1;
    }
    if (mkdir(path, 0700) < 0 && errno != EEXIST)
        return -1;
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

static int open_user_dir(const char *variable, const char *fallback)
{
    const char *base = getenv(variable);
    if (!base || *base != '/') {
        base = getenv("HOME");
    } else {
        fallback = "";
    }
    if (!base || *base != '/') {
        fprintf(stderr, "stunt-sdl3: %s and HOME do not specify an absolute directory\n",
                variable);
        return -1;
    }

    size_t length = strlen(base) + strlen(fallback) + 1;
    char *path = malloc(length);
    if (!path) {
        fprintf(stderr, "stunt-sdl3: could not allocate the %s path\n", variable);
        return -1;
    }
    snprintf(path, length, "%s%s", base, fallback);
    int parent = make_directories(path);
    int directory = -1;
    if (parent >= 0) {
        if (mkdirat(parent, "stunt-island", 0700) == 0 || errno == EEXIST)
            directory = openat(parent, "stunt-island",
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = errno;
        close(parent);
        errno = error;
    }
    if (directory < 0)
        fprintf(stderr, "stunt-sdl3: could not open storage under '%s': %s\n",
                path, strerror(errno));
    free(path);
    return directory;
}

int open_config_dir(void)
{
    return open_user_dir("XDG_CONFIG_HOME", "/.config");
}

int open_state_dir(void)
{
    return open_user_dir("XDG_STATE_HOME", "/.local/state");
}
