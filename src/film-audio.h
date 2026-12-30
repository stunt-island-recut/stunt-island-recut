/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_FILM_AUDIO_H
#define STUNT_FILM_AUDIO_H

#include "film-pack.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One 0x9C opcode that survived its packet. flag and id are the
 * opcode's operands and time is the packet's film tick. */
typedef struct {
    int time;
    uint8_t flag;
    uint16_t id;
} FilmCue;

typedef struct FilmAudio FilmAudio;

/* A pack supplies the cues directly and must outlive the stream.
 * Otherwise res_dir holds the sound and music banks. A native game
 * tree can also supply the original mixer in STUNT.EXE. */
FilmAudio *film_audio_open(const FilmPack *pack, const char *res_dir, const char *soundfont,
                           const FilmCue *cues, int count, int tick_hz);

/* Call once per displayed frame with the film time in ticks. A jump
 * or a resume restarts every cue that would still be sounding. */
void film_audio_update(FilmAudio *audio, double film_time, bool playing);

void film_audio_close(FilmAudio *audio);

/* Decodes a digitized cue to unsigned 8-bit PCM at FILM_AUDIO_RATE.
 * Exposed for testing. Returns false if the cue is not digital. */
bool film_audio_decode(FilmAudio *audio, uint16_t id, int volume,
                       const uint8_t **pcm, size_t *length);

/* The driver mixes two voices at 1000000/72 Hz and writes each mixed
 * sample twice, so a voice advances at half that rate. */
#define FILM_AUDIO_RATE (1000000.0 / 144.0)

#endif
