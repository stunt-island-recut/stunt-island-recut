/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_SOUND_H
#define STUNT_SOUND_H

#include <SDL3/SDL.h>
#include <unicorn/unicorn.h>

typedef struct {
    SDL_AudioStream *stream;
    /* Guest times at which the DSP interrupt is due and the queued audio
       ends; lead is the silence that starts each sound, in nanoseconds. */
    uint64_t deadline, end, lead;
    unsigned rate, command, arguments, length, block_samples;
    uint16_t dma_address, dma_count;
    uint8_t dma_page, response[2];
    unsigned responses;
    bool dma_high, audio_attempted, reset, repeat, paused, muted;
} StuntSound;

unsigned stunt_sound_in(StuntSound *sound, unsigned port);
void stunt_sound_out(StuntSound *sound, uc_engine *cpu, unsigned port, uint8_t value, uint64_t now);
void stunt_sound_repeat(StuntSound *sound, uc_engine *cpu, uint64_t now);
void stunt_sound_destroy(StuntSound *sound);

#endif
