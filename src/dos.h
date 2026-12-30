/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_DOS_H
#define STUNT_DOS_H

#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unicorn/unicorn.h>

enum { DOS_FILE_HANDLES = 32, DOS_SEARCH_ROOTS = 3 };

typedef struct {
    uint16_t ax, bx, cx, dx, ds, es, cs, ip;
    uint32_t flags;
} DosRegs;

typedef struct {
    int root, config_root, state_root;
    uint16_t psp, end, next_segment, strategy, umb;
    uint8_t drive;
    uint32_t dta;
    DIR *search[DOS_SEARCH_ROOTS];
    char pattern[13];
    uint16_t search_attributes;
    bool search_at_root;
    FILE *files[DOS_FILE_HANDLES];
    char file_paths[DOS_FILE_HANDLES][128];
    bool gamepad_config, config_handles[DOS_FILE_HANDLES];
    /* --set: a host file read in place of SETS\TEMP.$$$ until the game
       writes its own. */
    const char *temp_scene;
} Dos;

bool dos_open_user_dirs(int *config, int *state);
bool dos_interrupt(Dos *dos, uc_engine *cpu, DosRegs *regs);
bool dos_clone_readonly(const Dos *source, Dos *destination);
void dos_close_files(Dos *dos);

#endif
