/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "open-dirs.h"
#include "user_dirs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

static int open_user_dir(UserDir kind)
{
    const char *path = user_dir(kind);
    if (!path || !user_dir_create(path))
        return -1;
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0)
        fprintf(stderr, "stunt-island: could not open '%s': %s\n", path, strerror(errno));
    return directory;
}

int open_config_dir(void)
{
    return open_user_dir(USER_CONFIG);
}

int open_state_dir(void)
{
    return open_user_dir(USER_STATE);
}
