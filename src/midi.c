/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "midi.h"
#include "startup_report.h"

#include <fluidsynth.h>
#include <stdlib.h>
#include <string.h>

enum { MIDI_RATE = 44100, MIDI_CHUNK = 256 };

struct MidiOutput {
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    SDL_AudioStream *stream;
    bool paused;
};

/* Runs on SDL's audio thread and renders exactly what the device asks for,
   so stalls on the emulation thread cannot starve the output. FluidSynth's
   API is thread-safe, so the emulation thread sends events concurrently. */
static void SDLCALL render_midi(void *user, SDL_AudioStream *stream, int additional, int total)
{
    (void)total;
    MidiOutput *output = user;
    Sint16 samples[MIDI_CHUNK * 2];
    while (additional > 0) {
        int frames = SDL_min(MIDI_CHUNK, (additional + 3) / 4);
        if (fluid_synth_write_s16(output->synth, frames, samples, 0, 2, samples, 1, 2) != FLUID_OK ||
            !SDL_PutAudioStreamData(stream, samples, frames * 4))
            return;
        additional -= frames * 4;
    }
}

void stunt_midi_restore(const MidiState *state, MidiOutput *output)
{
    if (!output || !output->stream)
        return;

    SDL_ClearAudioStream(output->stream);
    fluid_synth_all_sounds_off(output->synth, -1);
    fluid_synth_system_reset(output->synth);
    for (int channel = 0; channel < 16; ++channel) {
        const MidiChannel *settings = &state->channels[channel];
        fluid_synth_pitch_bend(output->synth, channel, settings->pitch);
        for (int control = 0; control < 120; ++control) {
            if (settings->controls[control] < 128)
                fluid_synth_cc(output->synth, channel, control, settings->controls[control]);
        }
        fluid_synth_program_change(output->synth, channel, settings->program);
        for (int note = 0; note < 128; ++note) {
            if (settings->notes[note])
                fluid_synth_noteon(output->synth, channel, note, settings->notes[note]);
        }
    }
}

void stunt_midi_reset(MidiState *state, MidiOutput *output)
{
    bool muted = state->muted;
    *state = (MidiState){ .muted = muted };
    for (int channel = 0; channel < 16; ++channel) {
        state->channels[channel].pitch = 8192;
        memset(state->channels[channel].controls, 0xff, sizeof(state->channels[channel].controls));
    }
    stunt_midi_restore(state, output);
}

unsigned stunt_midi_read(MidiState *state, unsigned port)
{
    if (port == 0x331)
        return state->ack ? 0x3f : 0xbf;
    if (state->ack) {
        state->ack = false;
        return 0xfe;
    }
    return 0xff;
}

static void midi_message(MidiState *state, MidiOutput *output, Uint8 second)
{
    int channel = state->status & 15;
    int first = state->first;
    MidiChannel *settings = &state->channels[channel];
    fluid_synth_t *synth = output ? output->synth : NULL;

    switch (state->status >> 4) {
    case 9:
        if (second) {
            state->started = true;
            settings->notes[first] = second;
            if (synth)
                fluid_synth_noteon(synth, channel, first, second);
            break;
        }
        /* A note-on with zero velocity is a note-off. */
        /* fall through */
    case 8:
        settings->notes[first] = 0;
        if (synth)
            fluid_synth_noteoff(synth, channel, first);
        break;
    case 10:
        if (synth)
            fluid_synth_key_pressure(synth, channel, first, second);
        break;
    case 11:
        if (first < 120)
            settings->controls[first] = second;
        else if (first == 121)
            memset(settings->controls, 0xff, sizeof(settings->controls));
        else if (first == 120 || first >= 123)
            memset(settings->notes, 0, sizeof(settings->notes));
        if (synth)
            fluid_synth_cc(synth, channel, first, second);
        break;
    case 12:
        settings->program = state->first;
        if (synth)
            fluid_synth_program_change(synth, channel, first);
        break;
    case 13:
        if (synth)
            fluid_synth_channel_pressure(synth, channel, first);
        break;
    case 14:
        settings->pitch = (Uint16)(first | (second << 7));
        if (synth)
            fluid_synth_pitch_bend(synth, channel, settings->pitch);
        break;
    }
}

void stunt_midi_write(MidiState *state, MidiOutput *output, unsigned port, Uint8 value)
{
    if (port == 0x331) {
        if (value == 0xff)
            stunt_midi_reset(state, output);
        else if (value == 0x3f)
            state->uart = true;
        else
            return;
        state->ack = true;
        return;
    }

    if (!state->uart || value >= 0xf8)
        return;
    if (value & 0x80) {
        /* System messages cancel running status. MT-32 SysEx is device-specific. */
        state->status = value < 0xf0 ? value : 0;
        state->data_count = 0;
    } else if (state->status && !state->data_count) {
        state->first = value;
        if ((state->status & 0xe0) == 0xc0)
            midi_message(state, output, 0);
        else
            state->data_count = 1;
    } else if (state->status) {
        midi_message(state, output, value);
        state->data_count = 0;
    }
}

static MidiOutput *open_midi(const char *font)
{
    MidiOutput *output = calloc(1, sizeof(*output));
    if (!output)
        return NULL;
    output->settings = new_fluid_settings();
    if (output->settings) {
        fluid_settings_setnum(output->settings, "synth.sample-rate", MIDI_RATE);
        fluid_settings_setnum(output->settings, "synth.gain", 0.3);
        output->synth = new_fluid_synth(output->settings);
    }
    if (output->synth && fluid_synth_sfload(output->synth, font, 1) >= 0 &&
        (SDL_WasInit(SDL_INIT_AUDIO) || SDL_InitSubSystem(SDL_INIT_AUDIO))) {
        SDL_AudioSpec format = { .format = SDL_AUDIO_S16, .channels = 2, .freq = MIDI_RATE };
        output->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                                   &format, render_midi, output);
        if (output->stream) {
            SDL_ResumeAudioStreamDevice(output->stream);
            report_audio(SDL_GetAudioStreamDevice(output->stream));
        }
    }
    if (!output->stream) {
        SDL_LogWarn(SDL_LOG_CATEGORY_AUDIO, "MIDI output unavailable with '%s'", font);
        if (output->synth) {
            delete_fluid_synth(output->synth);
            output->synth = NULL;
        }
    }
    return output;
}

void stunt_midi_update(MidiState *state, MidiOutput **device)
{
    MidiOutput *current = *device;
    if (state->muted && current && current->stream && !current->paused) {
        current->paused = true;
        SDL_PauseAudioStreamDevice(current->stream);
    }
    if (!state->started || state->muted)
        return;
    if (!*device) {
        const char *font = getenv("STUNT_SOUNDFONT");
        if (!font || !*font)
            return;
        *device = open_midi(font);
        stunt_midi_restore(state, *device);
    }
    MidiOutput *output = *device;
    if (!output || !output->stream)
        return;

    if (output->paused) {
        output->paused = false;
        SDL_ResumeAudioStreamDevice(output->stream);
    }
}

void stunt_midi_close(MidiOutput *output)
{
    if (!output)
        return;
    if (output->stream)
        SDL_DestroyAudioStream(output->stream);
    if (output->synth)
        delete_fluid_synth(output->synth);
    if (output->settings)
        delete_fluid_settings(output->settings);
    free(output);
}
