/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef STUNT_OPEN_DIRS_H
#define STUNT_OPEN_DIRS_H

/* The directories of user_dirs.h, created if missing. -1 after a message. */
int open_config_dir(void);
int open_state_dir(void);

#endif
