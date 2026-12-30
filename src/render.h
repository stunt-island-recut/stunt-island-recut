/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_RENDER_H
#define STUNT_RENDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Entry points of the game's graphics driver. See "Video pipeline" in
   docs/REVERSE_ENGINEERING.md. */
typedef struct {
    bool active;
    /* Linear guest addresses of the flip's first instruction and of its
       final ret. */
    uint32_t flip_entry;
    /* VGA memory holds the finished frame when the final ret executes. */
    uint32_t flip_return;
    /* Data-segment offsets of the draw and front buffer segment words. */
    uint16_t draw_buffer, front_buffer;
} Render;

/* Locates the flip routine in the relocated image, which is loaded at the
   linear guest address image_address. */
bool render_find(const uint8_t *image, size_t size, uint32_t image_address, Render *render);

#endif
