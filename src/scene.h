/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_SCENE_H
#define STUNT_SCENE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The routine that renders one 3D view and the viewport variables it
   reads. See "Camera, field of view, and stereo" in
   docs/REVERSE_ENGINEERING.md. Code addresses are linear guest
   addresses. Data offsets are in the main data segment unless noted. */
typedef struct {
    /* 6511: renders one view. BX is the scene record and AX the camera. */
    uint32_t view;
    uint16_t objects, zooms, sun, global_zoom;
    /* 651c: the camera setup, after the light direction. Running from here
       to scene_done draws the sky and the scene but not the overlay
       text. */
    uint32_t camera_setup;
    /* 653c: the sky has returned and the scene traversal is next. */
    uint32_t sky_done;
    /* 6541: the instruction after the call of the scene traversal. */
    uint32_t scene_done;
    /* Offset of the renderer data segment word. */
    uint16_t renderer;
    /* The clip rectangle in the main data segment and the renderer's. */
    uint16_t left, top, right, bottom;
    uint16_t clip_left, clip_top, clip_right, clip_bottom;
    /* The projection center, in the renderer's data segment. */
    uint16_t center_x, center_y;
    /* The frustum factors: the larger distance from the center to a clip
       edge, shifted left by 8. */
    uint16_t frustum_x, frustum_y;
} SceneMap;

/* Locates the routines in the relocated image, which is loaded at the
   linear guest address image_address. */
bool scene_find(const uint8_t *image, size_t size, uint32_t image_address, SceneMap *map);

/* Additional fields needed by reporting and live rendering. */
bool scene_find_camera(const uint8_t *image, size_t size, SceneMap *map);

#endif
