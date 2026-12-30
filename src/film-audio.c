/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "film-audio.h"
#include "startup_report.h"

#include "film-pcm.h"
#include "film-synth.h"

#ifndef __EMSCRIPTEN__
#include "mz.h"
#include "signature.h"
#include "cpu.h"
#endif

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Opcode 0x9C stores its flag and id into one of two pending slots and
 * the game plays them after the frame through 9fcb:
 *
 *   bit 4 of the flag   game channel 1 or 2. A cue first stops whatever
 *                       its channel holds, music included.
 *   bit 7               loop a digitized cue
 *   bits 0-3            volume: (flag & 0xF) >> 2 for a digitized cue,
 *                       (flag & 0xF) + 1 sixteenths for music
 *
 * The id's high byte selects the archive and its low byte N selects
 * resource N - 2. The resource's first byte picks the player: 0 raw,
 * 1 the granular codec, 2 the nibble codec, 3 XMIDI music. Starting
 * music also stops the previous music. */

enum { OUT_RATE = 44100, OUT_CHUNK = 256, XMIDI_HZ = 120 };

enum {
    KIND_NONE,
    KIND_VOICE,
    KIND_MUSIC,
};

#ifndef __EMSCRIPTEN__
/* The resident Sound Blaster driver. 06ac starts a voice and 0f77 runs
 * one interrupt's worth of mixing for both voices. */
static const Signature driver_play = SIGNATURE(
    0xfa, 0x55, 0x8b, 0xec, 0x56, 0x57, 0x1e, 0x06, 0x0e, 0x1f,
    0x8a, 0x46, 0x06, 0x8a, 0x56, 0x08, 0x8a, 0x76, 0x0a,
    0x8b, 0x5e, 0x0c, 0x8b, 0x76, 0x0e, 0x8e, 0x5e, 0x10);
static const Signature driver_mix = SIGNATURE(
    0xa8, 0x03, 0x75, 0x01, 0xcb, 0x9c, 0x9a, 0x83, 0x0f, ANY, ANY,
    0xcb, 0x50, 0x51, 0x52, 0x56, 0x1e, 0x0e, 0x1f);
#define DRIVER_PLAY 0x6ac
#define DRIVER_MIX 0xf77
#define DRIVER_STATE 0x0
#define DRIVER_BUFFER 0x2483
#define DRIVER_BLOCK 0x200
#define DRIVER_IDLE 0x154e
#define DRIVER_VOICE1_HANDLER 0x37
#define DRIVER_VOICE2_HANDLER 0xc5

#define LOAD_SEGMENT 0x1000
#define IMAGE_CAP 0x80000
#define RESOURCE_SEGMENT 0x9000
#define STACK_SEGMENT 0xe000
#define RETURN_SEGMENT 0xf000
#define MEMORY_SIZE 0x100000
/* No cue in the 1.0 archives lasts a minute. */
#define VOICE_CAP ((size_t)(FILM_AUDIO_RATE * 60))
#endif

typedef struct {
    uint16_t id;
    int volume;
    int kind;
    uint8_t *pcm;
    size_t length;
    const uint8_t *events;
    size_t event_size;
} Clip;

typedef struct {
    const uint8_t *pcm;
    size_t length;
    double pos;
    bool loop;
} Voice;

typedef struct {
    uint8_t channel, note;
    int left;
} HeldNote;

typedef struct {
    size_t pos;
    int count;
} LoopMark;

#define MAX_HELD 256
#define MAX_LOOPS 4

typedef struct {
    const uint8_t *data;
    size_t size, pos;
    int wait;
    bool on;
    int percent;
    uint8_t volume[16];
    HeldNote held[MAX_HELD];
    int held_count;
    LoopMark loops[MAX_LOOPS];
    int depth;
    double frames_to_tick;
} Sequence;

/* What a game channel holds: the cue that started it and its clip. */
typedef struct {
    int kind;
    int clip;
    int cue;
} ChannelState;

struct FilmAudio {
    uint8_t *archives[6];
    size_t archive_size[6];
#ifndef __EMSCRIPTEN__
    uint8_t *image;
    size_t image_size;
    uint16_t driver_segment;
    uc_engine *cpu;
#endif
    Clip *clips;
    int clip_count;

    FilmCue *cues;
    int cue_count;
    int tick_hz;

    SDL_AudioStream *stream;
    FilmSynth *synth;
    const FilmPack *pack;
    Voice voices[2];
    Sequence seq;

    ChannelState channels[2];
    double last_time;
    bool was_playing;
    bool synced;
};

/* Archive files by the id's high byte, C0 to C5. The game opens the
 * .XMM music banks. 0xC2 is not used by any film. */
static const char *const archive_files[6] = {
    "MUSIC1.XMM", "MUSIC2.XMM", NULL, "COMMNSND.SMP", "SNDFX1.SMP", "SNDFX2.SMP",
};

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    uint8_t *data = NULL;
    long length = -1;
    if (fseek(file, 0, SEEK_END) == 0)
        length = ftell(file);
    if (length > 0 && length < 20000000 && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc((size_t)length);
        if (data && fread(data, 1, (size_t)length, file) != (size_t)length) {
            free(data);
            data = NULL;
        }
    }
    fclose(file);
    if (data)
        *size = (size_t)length;
    return data;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

/* Resource index in the game's numbering: 1 is the name table and 2
 * the first resource. */
static bool resource(const FilmAudio *audio, uint16_t id, const uint8_t **data, size_t *size)
{
    if (audio->pack) {
        *data = film_pack_get(audio->pack, id, size);
        return *data != NULL;
    }
    unsigned bank = (unsigned)(id >> 8) - 0xc0;
    unsigned index = id & 0xff;
    if (bank >= 6 || !audio->archives[bank] || index < 2)
        return false;
    const uint8_t *rs = audio->archives[bank];
    size_t rs_size = audio->archive_size[bank];
    if (rs_size < 8 || rs[0] != 'R' || rs[1] != 'S')
        return false;
    uint32_t names = le32(rs + 4);
    if (names < 8 || names > rs_size || (names - 8) % 4)
        return false;
    size_t count = (names - 8) / 4;
    size_t i = index - 2;
    if (i + 1 >= count)
        return false;
    uint32_t a = le32(rs + 8 + i * 4), b = le32(rs + 12 + i * 4);
    if (a >= b || b > rs_size)
        return false;
    *data = rs + a;
    *size = b - a;
    return true;
}

#ifndef __EMSCRIPTEN__
static int load_exe(FilmAudio *audio, const char *res_dir)
{
    const char *names[] = {"%s/../STUNT.EXE", "%s/STUNT.EXE"};
    for (size_t n = 0; n < 2; n++) {
        char path[1200];
        snprintf(path, sizeof path, names[n], res_dir);
        size_t size = 0;
        uint8_t *packed = read_file(path, &size);
        if (!packed)
            continue;
        audio->image = malloc(IMAGE_CAP);
        MzEntry entry;
        const char *err = audio->image ?
            mz_load_lz91(packed, size, LOAD_SEGMENT, audio->image, IMAGE_CAP, &entry) :
            "out of memory";
        free(packed);
        if (err) {
            fprintf(stderr, "stunt-film: %s: %s\n", path, err);
            free(audio->image);
            audio->image = NULL;
            return 0;
        }
        audio->image_size = entry.image_size;
        return 1;
    }
    return 0;
}

static uint32_t ignore_in(uc_engine *cpu, uint32_t port, int size, void *user)
{
    (void)cpu;
    (void)port;
    (void)size;
    (void)user;
    return 0;
}

static void ignore_out(uc_engine *cpu, uint32_t port, int size, uint32_t value, void *user)
{
    (void)cpu;
    (void)port;
    (void)size;
    (void)value;
    (void)user;
}

static bool setup_driver(FilmAudio *audio)
{
    size_t play = 0, mix = 0;
    if (!signature_find_unique(audio->image, audio->image_size, &driver_play, &play) ||
        !signature_find_unique(audio->image, audio->image_size, &driver_mix, &mix) ||
        play < DRIVER_PLAY || (play - DRIVER_PLAY) % 16 ||
        mix - DRIVER_MIX != play - DRIVER_PLAY) {
        fprintf(stderr, "stunt-film: sound driver not found in STUNT.EXE\n");
        return false;
    }
    audio->driver_segment = (uint16_t)(LOAD_SEGMENT + (play - DRIVER_PLAY) / 16);
    uc_hook in_hook, out_hook;
    if (uc_open(UC_ARCH_X86, UC_MODE_16, &audio->cpu) != UC_ERR_OK)
        return false;
    if (uc_mem_map(audio->cpu, 0, MEMORY_SIZE, UC_PROT_ALL) != UC_ERR_OK ||
        uc_hook_add(audio->cpu, &in_hook, UC_HOOK_INSN, ignore_in, NULL, 1, 0,
                    UC_X86_INS_IN) != UC_ERR_OK ||
        uc_hook_add(audio->cpu, &out_hook, UC_HOOK_INSN, ignore_out, NULL, 1, 0,
                    UC_X86_INS_OUT) != UC_ERR_OK) {
        uc_close(audio->cpu);
        audio->cpu = NULL;
        return false;
    }
    /* Far calls into the driver return to a halt. */
    uint8_t halt = 0xf4;
    uc_mem_write(audio->cpu, (uint64_t)RETURN_SEGMENT << 4, &halt, 1);
    return true;
}

static bool far_call(uc_engine *cpu, uint16_t segment, uint16_t offset,
                     const uint16_t *args, int count, uint16_t ax)
{
    uint16_t stack[16];
    int n = 0;
    stack[n++] = 0;
    stack[n++] = RETURN_SEGMENT;
    for (int i = 0; i < count; i++)
        stack[n++] = args[i];
    uint16_t sp = (uint16_t)(0xfff0 - n * 2);
    uc_mem_write(cpu, ((uint64_t)STACK_SEGMENT << 4) + sp, stack, (size_t)n * 2);
    uint16_t ss = STACK_SEGMENT, cs = segment;
    uc_reg_write(cpu, UC_X86_REG_SS, &ss);
    uc_reg_write(cpu, UC_X86_REG_SP, &sp);
    uc_reg_write(cpu, UC_X86_REG_CS, &cs);
    uc_reg_write(cpu, UC_X86_REG_DS, &cs);
    uc_reg_write(cpu, UC_X86_REG_ES, &cs);
    uc_reg_write(cpu, UC_X86_REG_AX, &ax);
    uint64_t start = ((uint64_t)segment << 4) + offset;
    uint64_t until = (uint64_t)RETURN_SEGMENT << 4;
    return uc_emu_start(cpu, start, until, 0, 50000000) == UC_ERR_OK;
}

/* 9fcb's argument mapping: types 0 and 2 pass the length after the type
 * byte and driver type 0 or 5. Type 1 indexes its own table. */
static bool run_driver(FilmAudio *audio, const uint8_t *data, size_t size, int volume,
                       uint8_t **out, size_t *out_length)
{
    /* The driver takes a 16-bit length. */
    if (size < 2 || size - 1 > 0xffff)
        return false;
    uint16_t type, length;
    switch (data[0]) {
    case 0: type = 0; length = (uint16_t)(size - 1); break;
    case 1: type = 1; length = 0; break;
    case 2: type = 5; length = (uint16_t)(size - 1); break;
    default: return false;
    }
    uc_engine *cpu = audio->cpu;
    uint64_t base = (uint64_t)LOAD_SEGMENT << 4;
    uint64_t driver = (uint64_t)audio->driver_segment << 4;
    uc_mem_write(cpu, base, audio->image, audio->image_size);
    uc_mem_write(cpu, ((uint64_t)RESOURCE_SEGMENT << 4) + 2, data, size);
    /* Bit 7 keeps 06ac from programming the card. Like the driver's
     * init at 028d, both voices start on the silence handler. */
    uint8_t state = 0x80;
    uc_mem_write(cpu, driver + DRIVER_STATE, &state, 1);
    const uint16_t idle = DRIVER_IDLE;
    uc_mem_write(cpu, driver + DRIVER_VOICE1_HANDLER, &idle, 2);
    uc_mem_write(cpu, driver + DRIVER_VOICE2_HANDLER, &idle, 2);
    const uint16_t args[] = {1, (uint16_t)volume, type, length, 3, RESOURCE_SEGMENT};
    if (!far_call(cpu, audio->driver_segment, DRIVER_PLAY, args, 6, 0))
        return false;

    size_t cap = 0, used = 0;
    uint8_t *pcm = NULL;
    for (;;) {
        uc_mem_read(cpu, driver + DRIVER_STATE, &state, 1);
        if (!(state & 1) || used >= VOICE_CAP)
            break;
        if (!far_call(cpu, audio->driver_segment, DRIVER_MIX, NULL, 0, 1))
            break;
        if (used + DRIVER_BLOCK > cap) {
            cap = cap ? cap * 2 : 0x4000;
            uint8_t *grown = realloc(pcm, cap);
            if (!grown) {
                free(pcm);
                return false;
            }
            pcm = grown;
        }
        uc_mem_read(cpu, driver + DRIVER_BUFFER, pcm + used, DRIVER_BLOCK);
        used += DRIVER_BLOCK;
    }
    /* The last block pads with silence after the voice ends. */
    while (used && pcm[used - 1] == 0x80)
        used--;
    *out = pcm;
    *out_length = used;
    return true;
}
#endif

static const uint8_t *find_events(const uint8_t *data, size_t size, size_t *length)
{
    for (size_t i = 0; i + 8 <= size; i++) {
        if (memcmp(data + i, "EVNT", 4) == 0) {
            size_t n = be32(data + i + 4);
            if (n > size - i - 8)
                n = size - i - 8;
            *length = n;
            return data + i + 8;
        }
    }
    return NULL;
}

/* Clip for an id and, for digitized cues, a volume. */
static int clip_for(FilmAudio *audio, uint16_t id, int volume)
{
    for (int i = 0; i < audio->clip_count; i++) {
        Clip *c = &audio->clips[i];
        if (c->id == id && (c->kind != KIND_VOICE || c->volume == volume))
            return i;
    }
    Clip *grown = realloc(audio->clips, (size_t)(audio->clip_count + 1) * sizeof *grown);
    if (!grown)
        return -1;
    audio->clips = grown;
    Clip *clip = &audio->clips[audio->clip_count];
    *clip = (Clip){.id = id, .volume = volume, .kind = KIND_NONE};
    const uint8_t *data;
    size_t size;
    if (resource(audio, id, &data, &size) && size > 1) {
        if (data[0] == 3) {
            clip->events = find_events(data, size, &clip->event_size);
            if (clip->events)
                clip->kind = KIND_MUSIC;
        } else if (data[0] < 3) {
#ifndef __EMSCRIPTEN__
            if (audio->cpu) {
                if (run_driver(audio, data, size, volume, &clip->pcm, &clip->length))
                    clip->kind = KIND_VOICE;
                return audio->clip_count++;
            }
#endif
            clip->pcm = film_pcm(data, size, &clip->length);
            if (clip->pcm) {
                /* Four volume steps around unsigned silence. */
                for (size_t i = 0; i < clip->length; i++)
                    clip->pcm[i] = 128 + (clip->pcm[i] - 128) * (volume + 1) / 4;
                clip->kind = KIND_VOICE;
            }
        }
    }
    return audio->clip_count++;
}

bool film_audio_decode(FilmAudio *audio, uint16_t id, int volume,
                       const uint8_t **pcm, size_t *length)
{
    int i = clip_for(audio, id, volume);
    if (i < 0 || audio->clips[i].kind != KIND_VOICE)
        return false;
    *pcm = audio->clips[i].pcm;
    *length = audio->clips[i].length;
    return true;
}

static int clip_of_cue(FilmAudio *audio, const FilmCue *cue)
{
    return clip_for(audio, cue->id, (cue->flag & 0xf) >> 2);
}

/* XMIDI sequencer. Delays below 0x80 sum, notes carry their duration,
 * and there is no running status. Controllers 110-120 belong to the
 * driver; 116 and 117 are FOR and NEXT. */

static uint32_t vlq(Sequence *s)
{
    uint32_t value = 0;
    while (s->pos < s->size) {
        uint8_t b = s->data[s->pos++];
        value = (value << 7) | (b & 0x7f);
        if (!(b & 0x80))
            break;
    }
    return value;
}

static void note_off(FilmSynth *synth, HeldNote *note)
{
    film_synth_event(synth, 0x80 | note->channel, note->note, 0);
}

static void sequence_stop(FilmAudio *audio)
{
    Sequence *s = &audio->seq;
    if (!audio->synth)
        return;
    for (int i = 0; i < s->held_count; i++)
        note_off(audio->synth, &s->held[i]);
    s->held_count = 0;
    s->on = false;
}

static void send_volume(FilmAudio *audio, int channel)
{
    Sequence *s = &audio->seq;
    film_synth_event(audio->synth, 0xb0 | channel, 7, s->volume[channel] * s->percent / 100);
}

static void sequence_event(FilmAudio *audio, bool sound)
{
    Sequence *s = &audio->seq;
    FilmSynth *synth = audio->synth;
    uint8_t status = s->data[s->pos++];
    int channel = status & 0x0f;
    if (status == 0xff) {
        uint8_t type = s->pos < s->size ? s->data[s->pos++] : 0x2f;
        uint32_t n = vlq(s);
        s->pos = n > s->size - s->pos ? s->size : s->pos + n;
        if (type == 0x2f)
            s->on = false;
        return;
    }
    if (status == 0xf0 || status == 0xf7) {
        uint32_t n = vlq(s);
        s->pos = n > s->size - s->pos ? s->size : s->pos + n;
        return;
    }
    int need = (status >> 4) == 0xc || (status >> 4) == 0xd ? 1 : 2;
    if (s->pos + need > s->size) {
        s->on = false;
        return;
    }
    uint8_t a = s->data[s->pos], b = need > 1 ? s->data[s->pos + 1] : 0;
    s->pos += need;
    switch (status >> 4) {
    case 0x9: {
        uint32_t duration = vlq(s);
        if (!b || s->held_count >= MAX_HELD)
            break;
        if (sound)
            film_synth_event(synth, status, a, b);
        s->held[s->held_count++] = (HeldNote){(uint8_t)channel, a, (int)duration};
        break;
    }
    case 0xb:
        if (a == 7) {
            s->volume[channel] = b;
            send_volume(audio, channel);
        } else if (a == 116) {
            if (s->depth < MAX_LOOPS)
                s->loops[s->depth++] = (LoopMark){s->pos, b};
        } else if (a == 117) {
            if (s->depth > 0 && b >= 64) {
                int *count = &s->loops[s->depth - 1].count;
                if (*count == 0 || --*count > 0)
                    s->pos = s->loops[s->depth - 1].pos;
                else
                    s->depth--;
            }
        } else if (a < 110 || a > 120) {
            film_synth_event(synth, status, a, b);
        }
        break;
    default: film_synth_event(synth, status, a, b); break;
    }
}

/* One 120 Hz tick. sound false runs the score silently for a seek and
 * keeps the notes that would still be held. */
static void sequence_tick(FilmAudio *audio, bool sound)
{
    Sequence *s = &audio->seq;
    for (int i = 0; i < s->held_count;) {
        if (--s->held[i].left <= 0) {
            if (sound)
                note_off(audio->synth, &s->held[i]);
            s->held[i] = s->held[--s->held_count];
        } else {
            i++;
        }
    }
    if (s->wait > 0)
        s->wait--;
    /* A corrupt FOR/NEXT loop with no delay must not hold the audio
     * callback forever. */
    unsigned events = 0;
    while (s->on && s->wait == 0) {
        if (s->pos >= s->size || ++events > 65536) {
            s->on = false;
            break;
        }
        uint8_t b = s->data[s->pos];
        if (b < 0x80) {
            while (s->pos < s->size && s->data[s->pos] < 0x80)
                s->wait += s->data[s->pos++];
        } else {
            sequence_event(audio, sound);
        }
    }
}

static void sequence_start(FilmAudio *audio, const Clip *clip, int flag, double seconds)
{
    sequence_stop(audio);
    if (!audio->synth)
        return;
    Sequence *s = &audio->seq;
    *s = (Sequence){.data = clip->events, .size = clip->event_size, .on = true,
                    .percent = ((flag & 0xf) + 1) * 100 / 16};
    film_synth_reset(audio->synth);
    for (int ch = 0; ch < 16; ch++) {
        s->volume[ch] = 100;
        send_volume(audio, ch);
    }
    long skip = lround(seconds * XMIDI_HZ);
    sequence_tick(audio, skip == 0);
    for (long i = 1; i <= skip && s->on; i++)
        sequence_tick(audio, i == skip);
    if (skip > 0 && s->on) {
        for (int i = 0; i < s->held_count; i++)
            film_synth_event(audio->synth, 0x90 | s->held[i].channel, s->held[i].note, 100);
    }
    s->frames_to_tick = (double)OUT_RATE / XMIDI_HZ;
}

static float voice_sample(const Voice *v)
{
    if (!v->pcm || !v->length)
        return 128.f;
    size_t i = (size_t)v->pos;
    double frac = v->pos - (double)i;
    float a = v->pcm[i];
    size_t j = i + 1;
    if (j >= v->length)
        j = v->loop ? 0 : i;
    float b = v->pcm[j];
    return a + (b - a) * (float)frac;
}

static void voice_advance(Voice *v)
{
    if (!v->pcm)
        return;
    v->pos += FILM_AUDIO_RATE / OUT_RATE;
    if (v->pos >= (double)v->length) {
        if (v->loop && v->length)
            v->pos = fmod(v->pos, (double)v->length);
        else
            v->pcm = NULL;
    }
}

/* Runs on SDL's audio thread with the stream locked. */
static void SDLCALL render(void *user, SDL_AudioStream *stream, int additional, int total)
{
    (void)total;
    FilmAudio *audio = user;
    Sint16 out[OUT_CHUNK * 2];
    float music[OUT_CHUNK * 2];
    while (additional > 0) {
        int frames = SDL_min(OUT_CHUNK, (additional + 3) / 4);
        if (audio->seq.on && audio->seq.frames_to_tick < frames)
            frames = SDL_max(1, (int)ceil(audio->seq.frames_to_tick));
        memset(music, 0, sizeof music);
        if (audio->synth)
            film_synth_render(audio->synth, music, frames);
        for (int f = 0; f < frames; f++) {
            /* The driver adds the voices around 0x80 and saturates. */
            float mix = voice_sample(&audio->voices[0]) + voice_sample(&audio->voices[1]) - 128.f;
            mix = SDL_clamp(mix, 0.f, 255.f);
            voice_advance(&audio->voices[0]);
            voice_advance(&audio->voices[1]);
            float pcm = (mix - 128.f) / 128.f;
            for (int c = 0; c < 2; c++) {
                float v = (pcm + music[f * 2 + c]) * 32767.f;
                out[f * 2 + c] = (Sint16)SDL_clamp(v, -32768.f, 32767.f);
            }
        }
        if (audio->seq.on) {
            audio->seq.frames_to_tick -= frames;
            while (audio->seq.frames_to_tick <= 0 && audio->seq.on) {
                sequence_tick(audio, true);
                audio->seq.frames_to_tick += (double)OUT_RATE / XMIDI_HZ;
            }
        }
        if (!SDL_PutAudioStreamData(stream, out, frames * 4))
            return;
        additional -= frames * 4;
    }
}

/* 9fcb: a cue first stops its channel, and music also stops the
 * previous music on either channel. */
static void apply_cue(FilmAudio *audio, ChannelState state[2], int i)
{
    const FilmCue *cue = &audio->cues[i];
    int ch = (cue->flag >> 4) & 1;
    int clip = clip_of_cue(audio, cue);
    int kind = clip >= 0 ? audio->clips[clip].kind : KIND_NONE;
    if (kind == KIND_MUSIC) {
        for (int c = 0; c < 2; c++)
            if (state[c].kind == KIND_MUSIC)
                state[c].kind = KIND_NONE;
    }
    state[ch] = (ChannelState){kind, clip, i};
}

/* Sounds a channel as it stands at film time. Call with the stream
 * locked. */
static void start_channel(FilmAudio *audio, int ch, double time)
{
    const ChannelState *state = &audio->channels[ch];
    if (state->kind == KIND_NONE)
        return;
    const FilmCue *cue = &audio->cues[state->cue];
    const Clip *clip = &audio->clips[state->clip];
    double seconds = (time - cue->time) / audio->tick_hz;
    if (seconds < 0)
        seconds = 0;
    if (state->kind == KIND_VOICE) {
        Voice *v = &audio->voices[ch];
        double pos = seconds * FILM_AUDIO_RATE;
        bool loop = (cue->flag & 0x80) != 0;
        if (loop && clip->length)
            pos = fmod(pos, (double)clip->length);
        *v = (Voice){clip->pcm, clip->length, pos, loop};
        if (pos >= (double)clip->length)
            v->pcm = NULL;
    } else {
        sequence_start(audio, clip, cue->flag, seconds);
    }
}

static void resync(FilmAudio *audio, double time)
{
    ChannelState state[2] = {{0}, {0}};
    for (int i = 0; i < audio->cue_count && audio->cues[i].time <= time; i++)
        apply_cue(audio, state, i);
    SDL_LockAudioStream(audio->stream);
    memcpy(audio->channels, state, sizeof state);
    audio->voices[0].pcm = NULL;
    audio->voices[1].pcm = NULL;
    sequence_stop(audio);
    if (audio->synth)
        film_synth_reset(audio->synth);
    for (int ch = 0; ch < 2; ch++)
        start_channel(audio, ch, time);
    SDL_UnlockAudioStream(audio->stream);
}

static void fire(FilmAudio *audio, int i, double time)
{
    int ch = (audio->cues[i].flag >> 4) & 1;
    ChannelState before[2];
    memcpy(before, audio->channels, sizeof before);
    apply_cue(audio, audio->channels, i);
    SDL_LockAudioStream(audio->stream);
    if (before[ch].kind == KIND_VOICE)
        audio->voices[ch].pcm = NULL;
    for (int c = 0; c < 2; c++)
        if (before[c].kind == KIND_MUSIC && audio->channels[c].kind != KIND_MUSIC)
            sequence_stop(audio);
    start_channel(audio, ch, time);
    SDL_UnlockAudioStream(audio->stream);
}

void film_audio_update(FilmAudio *audio, double film_time, bool playing)
{
    if (!audio)
        return;
    if (!playing) {
        if (audio->was_playing)
            SDL_PauseAudioStreamDevice(audio->stream);
        audio->was_playing = false;
        if (film_time != audio->last_time)
            audio->synced = false;
        audio->last_time = film_time;
        return;
    }
    double step = film_time - audio->last_time;
    if (!audio->synced || step < 0 || step > audio->tick_hz) {
        resync(audio, film_time);
    } else {
        for (int i = 0; i < audio->cue_count; i++) {
            if (audio->cues[i].time > audio->last_time && audio->cues[i].time <= film_time)
                fire(audio, i, film_time);
        }
    }
    if (!audio->was_playing)
        SDL_ResumeAudioStreamDevice(audio->stream);
    audio->was_playing = true;
    audio->synced = true;
    audio->last_time = film_time;
}

FilmAudio *film_audio_open(const FilmPack *pack, const char *res_dir, const char *soundfont,
                           const FilmCue *cues, int count, int tick_hz)
{
    if (!res_dir && !pack)
        return NULL;
    FilmAudio *audio = calloc(1, sizeof *audio);
    if (!audio)
        return NULL;
    audio->tick_hz = tick_hz;
    audio->pack = pack;
    for (int i = 0; res_dir && i < 6; i++) {
        if (!archive_files[i])
            continue;
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", res_dir, archive_files[i]);
        audio->archives[i] = read_file(path, &audio->archive_size[i]);
    }
#ifndef __EMSCRIPTEN__
    if (res_dir && load_exe(audio, res_dir))
        setup_driver(audio);
#endif
    if (count > 0) {
        audio->cues = malloc((size_t)count * sizeof *cues);
        if (!audio->cues) {
            film_audio_close(audio);
            return NULL;
        }
        memcpy(audio->cues, cues, (size_t)count * sizeof *cues);
        audio->cue_count = count;
    }
    /* Decode every cue up front so playback never waits on the driver. */
    for (int i = 0; i < count; i++)
        clip_of_cue(audio, &cues[i]);
    for (int i = 0; i < audio->clip_count; i++) {
        if (audio->clips[i].kind == KIND_MUSIC) {
            audio->synth = film_synth_open(soundfont, OUT_RATE);
            break;
        }
    }

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "stunt-film: no audio: %s\n", SDL_GetError());
        film_audio_close(audio);
        return NULL;
    }
    SDL_AudioSpec spec = {.format = SDL_AUDIO_S16, .channels = 2, .freq = OUT_RATE};
    audio->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
                                              render, audio);
    if (!audio->stream) {
        fprintf(stderr, "stunt-film: no audio: %s\n", SDL_GetError());
        film_audio_close(audio);
        return NULL;
    }
    report_audio(SDL_GetAudioStreamDevice(audio->stream));
    return audio;
}

void film_audio_close(FilmAudio *audio)
{
    if (!audio)
        return;
    if (audio->stream)
        SDL_DestroyAudioStream(audio->stream);
    film_synth_close(audio->synth);
#ifndef __EMSCRIPTEN__
    if (audio->cpu)
        uc_close(audio->cpu);
    free(audio->image);
#endif
    for (int i = 0; i < audio->clip_count; i++)
        free(audio->clips[i].pcm);
    free(audio->clips);
    free(audio->cues);
    for (int i = 0; i < 6; i++)
        free(audio->archives[i]);
    free(audio);
}
