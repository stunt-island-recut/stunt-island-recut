/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "render.h"
#include "signature.h"

/* e6e1 in the original release: graphics driver slot 1. Swaps the draw and
   front buffer segments, copies the runs that differ from the previous frame
   to A000h, then copies the dirty rectangles back into the new draw buffer. */
static const Signature flip = SIGNATURE(
    0x1e,                                     /* push ds */
    0x8b, 0x16, ANY, ANY,                     /* mov dx,[front] */
    0xa1, ANY, ANY,                           /* mov ax,[draw] */
    0x89, 0x16, ANY, ANY,                     /* mov [draw],dx */
    0xa3, ANY, ANY,                           /* mov [front],ax */
    0x8e, 0xd8, 0xb8, 0x00, 0xa0,             /* mov ds,ax; mov ax,A000h */
    0xbe, 0x00, 0x00, 0x8b, 0xfe,             /* mov si,0; mov di,si */
    0xb9, 0x00, 0x7d,                         /* mov cx,7D00h */
    0x8e, 0xc2, 0xf3, 0xa7, 0x74, 0x2a,       /* mov es,dx; repe cmpsw; je done */
    0x8b, 0xee, 0x8b, 0xd9, 0xf2, 0xa7, 0x75, 0x13,
    0x8e, 0xc0, 0x4d, 0x4d, 0x8b, 0xf5, 0x8b, 0xfd, 0x2b, 0xd9, 0x87, 0xd9,
    0xf3, 0xa5, 0x8b, 0xcb, 0x41, 0xeb, 0xdf,
    0x8e, 0xc0, 0x4d, 0x4d, 0x8b, 0xf5, 0x8b, 0xfd, 0x2b, 0xd9, 0x87, 0xd9,
    0x41, 0xf3, 0xa5,
    0x1f,                                     /* done: pop ds */
    0x8e, 0x06, ANY, ANY,                     /* mov es,[draw] */
    0x83, 0x3e, ANY, ANY, 0x00, 0x74, 0x33,   /* dirty rectangle count */
    0xbb, ANY, ANY,                           /* mov bx,rectangles */
    0x8b, 0x47, 0x04, 0x8b, 0x7f, 0x02, 0xd1, 0xe7,
    0x8b, 0xbd, ANY, ANY,                     /* mov di,[di+row_table] */
    0x03, 0x3f, 0x8b, 0x57, 0x06, 0x1e,
    0x8e, 0x1e, ANY, ANY,                     /* mov ds,[front] */
    0xbd, 0x40, 0x01, 0x2b, 0xe8, 0x8b, 0xf7, 0x8b, 0xc8,
    0xf3, 0xa4, 0x03, 0xfd, 0x4a, 0x75, 0xf5, 0x1f,
    0x83, 0xc3, 0x08, 0xff, 0x0e, ANY, ANY, 0x75, 0xd0,
    0xc6, 0x06, ANY, ANY, 0xff,               /* mov byte [flipped],FFh */
    0xc3);                                    /* ret */

static uint16_t word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | image[offset + 1] << 8);
}

bool render_find(const uint8_t *image, size_t size, uint32_t image_address, Render *render)
{
    *render = (Render){0};
    size_t offset;
    if (!signature_find_unique(image, size, &flip, &offset))
        return false;
    uint16_t front = word(image, offset + 3);
    uint16_t draw = word(image, offset + 6);
    /* The swap and the later loads must name the same two words. */
    if (word(image, offset + 10) != draw || word(image, offset + 13) != front ||
        word(image, offset + 79) != draw || word(image, offset + 111) != front)
        return false;
    render->active = true;
    render->flip_entry = image_address + (uint32_t)offset;
    render->flip_return = image_address + (uint32_t)(offset + flip.count - 1);
    render->draw_buffer = draw;
    render->front_buffer = front;
    return true;
}
