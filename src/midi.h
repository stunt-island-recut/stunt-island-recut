/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_MIDI_H
#define STUNT_MIDI_H

#include <SDL3/SDL.h>

typedef struct {
    Uint16 pitch;
    Uint8 program, controls[120], notes[128];
} MidiChannel;

typedef struct {
    MidiChannel channels[16];
    Uint8 status, first, data_count;
    bool ack, uart, muted, started;
} MidiState;

typedef struct MidiOutput MidiOutput;

void stunt_midi_reset(MidiState *state, MidiOutput *output);
unsigned stunt_midi_read(MidiState *state, unsigned port);
void stunt_midi_write(MidiState *state, MidiOutput *output, unsigned port, Uint8 value);
void stunt_midi_update(MidiState *state, MidiOutput **output);
void stunt_midi_restore(const MidiState *state, MidiOutput *output);
void stunt_midi_close(MidiOutput *output);

#endif
