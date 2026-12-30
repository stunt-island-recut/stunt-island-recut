/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "film-synth.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define TSF_IMPLEMENTATION
#include <tsf.h>

struct FilmSynth {
    tsf *bank;
};

/* A film with digital music or no music needs no SoundFont download. */
EM_ASYNC_JS(int, load_soundfont, (), {
    if (FS.analyzePath('/music.sf2').exists)
        return 1;
    try {
        const response = await fetch('GeneralUser-GS.sf2');
        if (!response.ok)
            return 0;
        FS.writeFile('/music.sf2', new Uint8Array(await response.arrayBuffer()));
        return 1;
    } catch (error) {
        console.warn(error);
        return 0;
    }
});

FilmSynth *film_synth_open(const char *soundfont, int rate)
{
    (void)soundfont;
    FilmSynth *s = malloc(sizeof *s);
    if (!s)
        return NULL;
    s->bank = load_soundfont() ? tsf_load_filename("/music.sf2") : NULL;
    if (!s->bank) {
        fprintf(stderr, "stunt-film: could not load GeneralUser-GS.sf2\n");
        free(s);
        return NULL;
    }
    tsf_set_output(s->bank, TSF_STEREO_INTERLEAVED, rate, -10.f);
    tsf_set_max_voices(s->bank, 96);
    return s;
}

void film_synth_event(FilmSynth *s, int status, int a, int b)
{
    int ch = status & 15;
    switch (status >> 4) {
    case 8: tsf_channel_note_off(s->bank, ch, a); break;
    case 9: tsf_channel_note_on(s->bank, ch, a, b / 127.f); break;
    case 11: tsf_channel_midi_control(s->bank, ch, a, b); break;
    case 12: tsf_channel_set_presetnumber(s->bank, ch, a, ch == 9); break;
    case 14: tsf_channel_set_pitchwheel(s->bank, ch, a | b << 7); break;
    }
}

void film_synth_reset(FilmSynth *s)
{
    tsf_reset(s->bank);
    for (int ch = 0; ch < 16; ch++)
        tsf_channel_set_presetnumber(s->bank, ch, 0, ch == 9);
}

void film_synth_render(FilmSynth *s, float *stereo, int frames)
{
    tsf_render_float(s->bank, stereo, frames, 0);
}

void film_synth_close(FilmSynth *s)
{
    if (s)
        tsf_close(s->bank);
    free(s);
}

#else
#include <fluidsynth.h>

struct FilmSynth {
    fluid_settings_t *settings;
    fluid_synth_t *bank;
};

FilmSynth *film_synth_open(const char *soundfont, int rate)
{
    if (!soundfont || !*soundfont)
        return NULL;
    FilmSynth *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->settings = new_fluid_settings();
    if (s->settings) {
        fluid_settings_setnum(s->settings, "synth.sample-rate", rate);
        fluid_settings_setnum(s->settings, "synth.gain", 0.3);
        s->bank = new_fluid_synth(s->settings);
        if (s->bank && fluid_synth_sfload(s->bank, soundfont, 1) >= 0)
            return s;
    }
    fprintf(stderr, "stunt-film: could not load soundfont '%s'\n", soundfont);
    film_synth_close(s);
    return NULL;
}

void film_synth_event(FilmSynth *s, int status, int a, int b)
{
    int ch = status & 15;
    switch (status >> 4) {
    case 8: fluid_synth_noteoff(s->bank, ch, a); break;
    case 9: fluid_synth_noteon(s->bank, ch, a, b); break;
    case 10: fluid_synth_key_pressure(s->bank, ch, a, b); break;
    case 11: fluid_synth_cc(s->bank, ch, a, b); break;
    case 12: fluid_synth_program_change(s->bank, ch, a); break;
    case 13: fluid_synth_channel_pressure(s->bank, ch, a); break;
    case 14: fluid_synth_pitch_bend(s->bank, ch, a | b << 7); break;
    }
}

void film_synth_reset(FilmSynth *s)
{
    fluid_synth_all_sounds_off(s->bank, -1);
    fluid_synth_system_reset(s->bank);
}

void film_synth_render(FilmSynth *s, float *stereo, int frames)
{
    fluid_synth_write_float(s->bank, frames, stereo, 0, 2, stereo, 1, 2);
}

void film_synth_close(FilmSynth *s)
{
    if (!s)
        return;
    if (s->bank)
        delete_fluid_synth(s->bank);
    if (s->settings)
        delete_fluid_settings(s->settings);
    free(s);
}
#endif
