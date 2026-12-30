/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "scene.h"
#include "signature.h"

/* The offsets in the comments are in the original release, where the main
   code segment is 1000h and the main data segment is 2486h. */

/* 67c3: camera setup. Takes the camera object and its zoom from the scene
   record and normalizes the zoom into a mantissa and a shift. */
static const Signature camera = SIGNATURE(
    0x8b, 0xf0, 0xd1, 0xe6,                   /* mov si,ax; shl si,1 */
    0x8b, 0x40, ANY,                          /* mov ax,[bx+si+zooms] */
    0x8b, 0x70, ANY,                          /* mov si,[bx+si+objects] */
    0x89, 0x36, ANY, ANY,                     /* mov [camera object],si */
    0xf7, 0x26, ANY, ANY,                     /* mul [global zoom] */
    0xb9, 0x03, 0x00,
    0xf7, 0xc2, 0x00, 0x40, 0x75, 0x0a,
    0xd1, 0xe0, 0xd1, 0xd2, 0xf7, 0xc2, 0x00, 0x40, 0xe1, 0xf6,
    0x8b, 0xc2,
    0xa3, ANY, ANY,                           /* mov [zoom mantissa],ax */
    0x89, 0x0e, ANY, ANY);                    /* mov [zoom shift],cx */
enum { CAMERA_ZOOMS = 6, CAMERA_OBJECTS = 9, CAMERA_GLOBAL_ZOOM = 16 };

/* 6511: renders one 3D view. */
static const Signature view = SIGNATURE(
    0x50, 0x53,                               /* push ax; push bx */
    0x8b, 0x87, ANY, ANY,                     /* mov ax,[bx+sun angle] */
    0xe8, ANY, ANY,                           /* call light direction */
    0x5b, 0x58,                               /* pop bx; pop ax */
    0x53, 0xe8, ANY, ANY,                     /* 651c: push bx; call camera */
    0xbe, ANY, ANY,                           /* mov si,matrix */
    0x80, 0x3e, ANY, ANY, 0x00,               /* cmp byte [flat sky],0 */
    0x74, 0x0d,
    0xb8, ANY, ANY, 0xb9, ANY, ANY,
    0x9a, ANY, ANY, ANY, ANY,                 /* call far flat sky */
    0xeb, 0x05,
    0x9a, ANY, ANY, ANY, ANY,                 /* call far sky */
    0x5b, 0x53, 0xe8, ANY, ANY,               /* 653c: pop bx; push bx; call scene */
    0x5b);                                    /* 6541: pop bx */
enum { VIEW_CAMERA_SETUP = 11, VIEW_SKY_DONE = 43, VIEW_SCENE_DONE = 48 };

/* 6718: sets the viewport from AX, BX (left, top) and CX, DX (width,
   height). */
static const Signature viewport = SIGNATURE(
    0x8b, 0xe9, 0xd1, 0xed, 0x03, 0xe8,       /* bp = ax + cx/2 */
    0x8b, 0xfa, 0xd1, 0xef, 0x03, 0xfb,       /* di = bx + dx/2 */
    0x06, 0x8e, 0x06, ANY, ANY,               /* push es; mov es,[renderer ds] */
    0x26, 0xa3, ANY, ANY,                     /* mov es:[clip left],ax */
    0xa3, ANY, ANY,                           /* mov [left],ax */
    0x26, 0x89, 0x1e, ANY, ANY,               /* mov es:[clip top],bx */
    0x89, 0x1e, ANY, ANY,                     /* mov [top],bx */
    0x03, 0xc1, 0x03, 0xda, 0x48, 0x4b,
    0x26, 0xa3, ANY, ANY,                     /* mov es:[clip right],ax */
    0xa3, ANY, ANY,                           /* mov [right],ax */
    0x26, 0x89, 0x1e, ANY, ANY,               /* mov es:[clip bottom],bx */
    0x89, 0x1e, ANY, ANY,                     /* mov [bottom],bx */
    0x26, 0x89, 0x2e, ANY, ANY,               /* mov es:[center x],bp */
    0x26, 0x89, 0x3e, ANY, ANY,               /* mov es:[center y],di */
    0xa1, ANY, ANY, 0x2b, 0xc5,               /* ax = right - center x */
    0x2b, 0x2e, ANY, ANY,                     /* bp = center x - left */
    0x3b, 0xc5, 0x7f, 0x02, 0x8b, 0xc5, 0xc1, 0xe0, 0x08,
    0xa3, ANY, ANY,                           /* mov [frustum x],ax */
    0xa1, ANY, ANY, 0x2b, 0xc7,
    0x2b, 0x3e, ANY, ANY,
    0x3b, 0xc7, 0x7f, 0x02, 0x8b, 0xc7, 0xc1, 0xe0, 0x08,
    0xa3, ANY, ANY);                          /* mov [frustum y],ax */
enum {
    VIEWPORT_RENDERER = 15, VIEWPORT_CLIP_LEFT = 19, VIEWPORT_LEFT = 22,
    VIEWPORT_CLIP_TOP = 27, VIEWPORT_TOP = 31, VIEWPORT_CLIP_RIGHT = 41,
    VIEWPORT_RIGHT = 44, VIEWPORT_CLIP_BOTTOM = 49, VIEWPORT_BOTTOM = 53,
    VIEWPORT_CENTER_X = 58, VIEWPORT_CENTER_Y = 63,
    VIEWPORT_FRUSTUM_X = 84, VIEWPORT_FRUSTUM_Y = 105
};

static uint16_t word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | image[offset + 1] << 8);
}

bool scene_find(const uint8_t *image, size_t size, uint32_t image_address, SceneMap *map)
{
    *map = (SceneMap){0};
    size_t view_at, viewport_at;
    if (!signature_find_unique(image, size, &view, &view_at) ||
        !signature_find_unique(image, size, &viewport, &viewport_at))
        return false;
    const uint8_t *v = image + viewport_at;
    /* The frustum code rereads the right and left edges it just stored. */
    if (word(v, 66) != word(v, VIEWPORT_RIGHT) || word(v, 72) != word(v, VIEWPORT_LEFT) ||
        word(v, 87) != word(v, VIEWPORT_BOTTOM) || word(v, 93) != word(v, VIEWPORT_TOP))
        return false;
    map->sun = word(image, view_at + 4);
    map->view = image_address + (uint32_t)view_at;
    map->camera_setup = map->view + VIEW_CAMERA_SETUP;
    map->sky_done = map->view + VIEW_SKY_DONE;
    map->scene_done = map->view + VIEW_SCENE_DONE;
    map->renderer = word(v, VIEWPORT_RENDERER);
    map->left = word(v, VIEWPORT_LEFT);
    map->top = word(v, VIEWPORT_TOP);
    map->right = word(v, VIEWPORT_RIGHT);
    map->bottom = word(v, VIEWPORT_BOTTOM);
    map->clip_left = word(v, VIEWPORT_CLIP_LEFT);
    map->clip_top = word(v, VIEWPORT_CLIP_TOP);
    map->clip_right = word(v, VIEWPORT_CLIP_RIGHT);
    map->clip_bottom = word(v, VIEWPORT_CLIP_BOTTOM);
    map->center_x = word(v, VIEWPORT_CENTER_X);
    map->center_y = word(v, VIEWPORT_CENTER_Y);
    map->frustum_x = word(v, VIEWPORT_FRUSTUM_X);
    map->frustum_y = word(v, VIEWPORT_FRUSTUM_Y);
    return true;
}

bool scene_find_camera(const uint8_t *image, size_t size, SceneMap *map)
{
    size_t camera_at;
    if (!signature_find_unique(image, size, &camera, &camera_at))
        return false;
    map->zooms = image[camera_at + CAMERA_ZOOMS];
    map->objects = image[camera_at + CAMERA_OBJECTS];
    map->global_zoom = word(image, camera_at + CAMERA_GLOBAL_ZOOM);
    return true;
}
