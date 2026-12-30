/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "controls.h"
#include "signature.h"

#include <string.h>

/* The offsets in the comments are image offsets in the original release
   (segment 1000h). */

/* 070e: INT 8 hook. Loads the data segment and calls the joystick sampler. */
static const Signature timer_hook = SIGNATURE(
    0x1e, 0x60, 0xb8, ANY, ANY, 0x8e, 0xd8, 0xe8, ANY, ANY,
    0x61, 0x9c, 0xff, 0x1e, ANY, ANY, 0x1f, 0xcf);

/* 642e: choose mouse, keyboard or joystick after resetting the mouse. */
static const Signature select_device = SIGNATURE(
    0x80, 0x3e, ANY, ANY, 1, 0x75, 6, 0x85, 0xc0, 0x74, 0x1f, 0xeb, 0x22,
    0x80, 0x3e, ANY, ANY, 2, 0x74, 0x1b, 0xe8, ANY, ANY, 0x72, 0x11,
    0xb0, 0, 0x86, 6, ANY, ANY, 0x3c, 3, 0x74, 0x0c, 0x80, 0x26, ANY, ANY, 3,
    0xeb, 5, 0xc6, 6, ANY, ANY, 2);

/* 06d6: install the joystick timer after the hardware probe. */
static const Signature install_timer = SIGNATURE(
    0xb8, 8, 0x35, 0xcd, 0x21, 0x89, 0x1e, ANY, ANY, 0x8c, 6, ANY, ANY,
    0xba, ANY, ANY, 0x33, 0xc9, 0xe8, ANY, ANY, 0xf8, 0xc3);

/* 06ef: reads port 201h, stores the buttons, converts X, Y, and throttle. */
static const Signature sampler = SIGNATURE(
    0xe8, ANY, ANY, 0xf6, 0xd0, 0xd0, 0xe0, 0xd0, 0xe0, 0xd0, 0xc0, 0xd0, 0xc0,
    0xa2, ANY, ANY, 0xe8, ANY, ANY, 0x89, 0x1e, ANY, ANY, 0xa3, ANY, ANY,
    0x89, 0x0e, ANY, ANY, 0xc3);

/* 0542: scales the raw X (BX), Y (BP), and throttle (DI) pulse lengths with
   the calibration table. Joystick B X (SI) is measured but never used. */
static const Signature converter = SIGNATURE(
    0x8b, 0xd3, 0xbe, ANY, ANY, 0xe8, ANY, ANY, 0x50, 0x8b, 0xd5, 0xbe, ANY, ANY,
    0xe8, ANY, ANY, 0xf6, 0x06, ANY, ANY, 0x08, 0x74, 0x0c, 0x50, 0x8b, 0xd7,
    0xbe, ANY, ANY, 0xe8, ANY, ANY, 0x8b, 0xc8, 0x58, 0x5b, 0xc3);

/* 033e: interactive calibration (Alt+J, or forced when the table is empty). */
static const Signature calibration = SIGNATURE(
    0x80, 0x3e, ANY, ANY, 0x00, 0x75, ANY, 0x80, 0x3e, ANY, ANY, 0x00, 0x75, ANY,
    0xc6, 0x06, ANY, ANY, 0xff, 0x2e, 0xa0, ANY, ANY, 0x50, 0xff, 0x36, ANY, ANY,
    0xc6, 0x06, ANY, ANY, 0x00, 0x8b, 0x36, ANY, ANY, 0xc6, 0x04, 0x00);

/* a6b3: joystick flight input. Holding button 2 with Independent Rudder on
   moves stick X from the ailerons to the rudder; otherwise the rudder is 0. */
static const Signature flight = SIGNATURE(
    0xa1, ANY, ANY, 0xc1, 0xf8, 0x05, 0xf6, 0x06, ANY, ANY, 0x02, 0x74, 0x0f,
    0x80, 0x3e, ANY, ANY, 0x00, 0x74, 0x08, 0xc1, 0xf8, 0x06, 0xa3, ANY, ANY,
    0xeb, 0x09, 0xc7, 0x06, ANY, ANY, 0x00, 0x00, 0xa3, ANY, ANY);

static uint16_t word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | (image[offset + 1] << 8));
}

static void put_word(uint8_t *image, size_t offset, unsigned value)
{
    image[offset] = (uint8_t)value;
    image[offset + 1] = (uint8_t)(value >> 8);
}

/* Target of the near CALL or JMP whose opcode is at offset. */
static size_t near_target(const uint8_t *image, size_t offset)
{
    return (offset + 3 + word(image, offset + 1)) & 0xffff;
}

static void near_call(uint8_t *image, size_t offset, size_t target)
{
    image[offset] = 0xe8;
    put_word(image, offset + 1, (unsigned)(target - (offset + 3)));
}

bool controls_patch(uint8_t *image, size_t size, Controls *controls)
{
    /* The routines run in the load segment, so code offsets equal image offsets. */
    if (size > 0x10000)
        size = 0x10000;

    size_t hook, cave, input, select, install;
    if (!signature_find_unique(image, size, &select_device, &select) ||
        !signature_find_unique(image, size, &install_timer, &install) ||
        !signature_find_unique(image, size, &timer_hook, &hook) ||
        !signature_find_unique(image, size, &calibration, &cave) ||
        !signature_find_unique(image, size, &flight, &input))
        return false;
    size_t sample = near_target(image, hook + 7);
    if (!signature_matches(image, size, sample, &sampler))
        return false;
    size_t read = near_target(image, sample);
    size_t convert = near_target(image, sample + 16);
    if (!signature_matches(image, size, convert, &converter))
        return false;
    uint16_t x_table = word(image, convert + 3);
    size_t scale = near_target(image, convert + 5);
    /* The host fills X, Y, then throttle as one GAME.VAR block. */
    if (word(image, convert + 12) != x_table + 6 || word(image, convert + 28) != x_table + 12)
        return false;
    uint16_t data_segment = word(image, hook + 3);

    uint16_t device = word(image, select + 2);
    uint16_t samples = word(image, sample + 21);
    uint16_t mask = word(image, select + 37);
    const Signature power = SIGNATURE(0xf6, 6, ANY, ANY, 8, 0x74, 0x1a, 0xa1, ANY, ANY,
                                      0xf7, 0xd0, 0xc1, 0xe8, 4, 0xa3, ANY, ANY);
    /* The throttle test follows the elevator calculation. */
    size_t throttle = input + 46;
    if (!signature_matches(image, size, throttle, &power) ||
        word(image, install + 14) != hook || word(image, cave + 2) != device ||
        word(image, throttle + 2) != mask || word(image, throttle + 8) != samples + 4 ||
        word(image, sample + 24) != samples + 2 || word(image, sample + 28) != samples + 4 ||
        word(image, sample + 14) != samples + 6 || mask != samples + 7)
        return false;

    /* Install the timer before the sound driver chains it, even when SDL
       has no pad yet. Leave the configured device for the host to read.
       Reuse the skipped selector for a guard so a disconnected joystick
       never overwrites the keyboard's shared axis and button fields. */
    near_call(image, select, install);
    image[select + 3] = 0xeb;
    image[select + 4] = select_device.count - 5;
    size_t guard = select + 5;
    image[guard] = 0x80; image[guard + 1] = 0x3e;     /* cmp byte [device],0 */
    put_word(image, guard + 2, device);
    image[guard + 4] = 0;
    image[guard + 5] = 0x75; image[guard + 6] = 3;    /* jne return */
    image[guard + 7] = 0xe9;                          /* jmp sampler */
    put_word(image, guard + 8, (unsigned)(cave + 1 - (guard + 10)));
    image[guard + 10] = 0xc3;

    /* The calibration routine returns at once; its body becomes a sampler that
       also converts joystick B X with the X calibration and keeps the result
       in the code segment. Missing axes leave SI at the center reading. */
    size_t rudder = cave + 27;
    uint8_t *code = image + cave;
    code[0] = 0xc3;                                   /* ret */
    code[1] = 0x8b; code[2] = 0x36;                   /* mov si,[x_center] */
    put_word(code, 3, x_table + 2);
    near_call(image, cave + 5, read);                 /* call read_port_201 */
    code[8] = 0x56;                                   /* push si */
    near_call(image, cave + 9, sample + 3);           /* call rest of sampler */
    code[12] = 0x5a;                                  /* pop dx */
    code[13] = 0xbe;                                  /* mov si,x_table */
    put_word(code, 14, x_table);
    near_call(image, cave + 16, scale);               /* call scale_axis */
    code[19] = 0xc1; code[20] = 0xf8; code[21] = 11;  /* sar ax,11 */
    code[22] = 0x2e; code[23] = 0xa3;                 /* mov cs:[rudder],ax */
    put_word(code, 24, (unsigned)rudder);
    code[26] = 0xc3;                                  /* ret */
    put_word(code, 27, 0);
    near_call(image, hook + 7, guard);

    /* Keep the button 2 rudder. Otherwise drive the ailerons from stick X and
       the rudder from joystick B X, with the button 2 rudder's scale. */
    uint16_t aileron = word(image, input + 35);
    uint16_t rudder_input = word(image, input + 24);
    uint8_t *steer = image + input + 6;
    steer[5] = 0x74; steer[6] = 12;                   /* je aileron */
    steer[12] = 0x74; steer[13] = 5;                  /* je aileron */
    /* 14: sar ax,6 stays. */
    steer[17] = 0xeb; steer[18] = 7;                  /* jmp store */
    steer[19] = 0xa3; put_word(steer, 20, aileron);   /* aileron: mov [aileron],ax */
    steer[22] = 0x2e; steer[23] = 0xa1;               /* mov ax,cs:[rudder] */
    put_word(steer, 24, (unsigned)rudder);
    steer[26] = 0xa3; put_word(steer, 27, rudder_input); /* store: mov [rudder],ax */
    steer[29] = 0x90; steer[30] = 0x90;

    controls->active = true;
    controls->device = (uint32_t)data_segment * 16 + device;
    controls->samples = (uint32_t)data_segment * 16 + samples;
    controls->power = (uint32_t)data_segment * 16 + word(image, throttle + 16);
    controls->calibration = (uint32_t)data_segment * 16 + x_table;
    return true;
}

void controls_calibration(uint8_t table[CONTROLS_CALIBRATION_BYTES])
{
    /* X and Y: minimum, center, maximum. Throttle: full power, then idle. */
    const uint16_t words[] = {
        CONTROLS_AXIS_MIN, CONTROLS_AXIS_CENTER, CONTROLS_AXIS_MAX,
        CONTROLS_AXIS_MIN, CONTROLS_AXIS_CENTER, CONTROLS_AXIS_MAX,
        CONTROLS_AXIS_MIN, CONTROLS_AXIS_MAX
    };
    for (size_t index = 0; index < sizeof(words) / sizeof(words[0]); ++index)
        put_word(table, index * 2, words[index]);
}
