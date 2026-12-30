/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef STUNT_FILM_SYNTH_H
#define STUNT_FILM_SYNTH_H

typedef struct FilmSynth FilmSynth;
FilmSynth *film_synth_open(const char *soundfont, int rate);
void film_synth_reset(FilmSynth *synth);
void film_synth_event(FilmSynth *synth, int status, int a, int b);
void film_synth_render(FilmSynth *synth, float *stereo, int frames);
void film_synth_close(FilmSynth *synth);

#endif
