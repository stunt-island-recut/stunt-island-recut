/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _XOPEN_SOURCE 700

/* Play a Stunt Island .FLM or .TKE. The file is a list of timed poses,
 * documented in docs/formats/film.txt. This draws each shape's mesh
 * with OpenGL ES 2, or a wedge when the shape does not decode, plus
 * the sky bands and the island from STUNT.EXE, and the title card
 * from opcodes 0x99 and 0x98. It does not run the flight model.
 * --frame writes one picture and exits; with no display it uses SDL's
 * offscreen driver and Mesa llvmpipe, then Xvfb if that driver cannot
 * create a context. */

#include "film-audio.h"
#include "film-pack.h"
#include "island.h"
#include "mesh.h"
#include "video.h"
#include "vr.h"
#include "open-dirs.h"
#include "startup_report.h"
#include "user_dirs.h"
#include <fcntl.h>

#include <SDL3/SDL.h>
#include "film-render.h"
#include "cockpit.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

/* Desktop GL pixel type missing from the GLES2 headers. */
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include "webxr.h"
#else
#include <spawn.h>
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum {
    FILM_KEYFRAME_BASE = 0x40,
    FILM_SNAPSHOT_CHANNEL_BASE = 0x80,
    FILM_CAMERA_BASE = 0x90,
    FILM_CLEAR_CARD = 0x98,
    FILM_SET_CARD = 0x99,
    FILM_OBJECT_COUNT = 0x9b,
    FILM_PLAY_SOUND = 0x9c,
    FILM_IMMEDIATE_CHANNEL_BASE = 0xa0,
    FILM_PACKET_END = 0xff,
};

enum {
    FILM_HAS_DEFINITION = 1 << 0,
    FILM_HAS_SHAPE = 1 << 1,
    FILM_SHADOW = 1 << 2,
    FILM_POSITION = 1 << 3,
    FILM_ANGLES = 1 << 4,
    FILM_MODEL_PARAMETER = 1 << 5,
    FILM_END_TIME_BIT = 1 << 7,
    FILM_TAKE_FLAG = 1 << 15,
    FILM_FLAGS_OFFSET = 4,
    FILM_HEADER_SIZE = 6,
    FILM_CHANNEL_COUNT = 16,
    FILM_CAMERA_COUNT = 8,
    FILM_PROPELLER_CHANNEL = 10,
    FILM_GEAR_CHANNEL = 12,
    FILM_SUN_CHANNEL = 13,
    FILM_BRIGHTNESS_CHANNEL = 14,
    FILM_SATURATION_CHANNEL = 15,
};

enum { MAX_SLOTS = FILM_KEYFRAME_BASE };

enum {
    CAMERA_PROP_SHAPE = 0x3a26,
    GAME_RES_BANK = 0x01,
    TRACER_SHAPE = 0x0101,
    PLANES_RES_BANK = 0x7f,
    SET_EVENT_COUNT_OFFSET = 0x53,
    SET_HEADER_SIZE = 0x54,
    SET_EVENT_SIZE = 67,
    SET_PROP_SIZE = 64,
    SET_PROP_SHAPE_OFFSET = 4,
};

enum {
    VGA_WIDTH = 320,
    VGA_HEIGHT = 200,
    FLIGHT_DEFAULT_ZOOM = 0x2000,
    FLIGHT_DEFAULT_FOCAL_PIXELS = 256,
    MIN_FOCAL_PIXELS = 16,
    TITLE_CENTERING_HEIGHT = 28,
    TITLE_LINE_STEP = 20,
    PALETTE_GRADE_UNITY = 64,
    OCEAN_COLOR = 0xd0,
    SKY_ZENITH_COLOR = 0xe0,
    SKY_HORIZON_COLOR = 0xee,
    SKY_BAND_COUNT = SKY_HORIZON_COLOR - SKY_ZENITH_COLOR + 1,
    SKY_BAND_HEIGHT_STEP = 128,
    SKY_INITIAL_HEIGHT = -2048,
    SKY_MIN_DEPTH = 0x100,
};

static const float radians_per_turn = 6.2831853f;
#define MAX_CAPTURES 16
/* One film unit is one IRQ0 at PIT divisor 0x5D38 (50 Hz). The intro
 * rate word 0x0100 adds exactly one unit per interrupt. A .SET event
 * time uses the same tick. */
#define TICK_HZ 50

typedef struct {
    int time;
    int has_pos;
    int has_ang;
    float x, y, z;
    float roll, pitch, yaw;
    uint16_t model_parameter;
} Sample;

typedef struct {
    int time;
    uint16_t value;
} WordKey;

typedef struct {
    int count;
    int capacity;
    WordKey *keys;
} WordTrack;

typedef struct {
    int used;
    int camera;
    unsigned flags;
    unsigned shape;
    WordTrack shapes;
    WordTrack definitions;
    WordTrack model_parameters;
    int count;
    int capacity;
    Sample *samples;
} Slot;

/* One entry per packet. camera is the slot from the latest 0x90–0x97
 * opcode and holds until the next one. 0 is the subject's own eye.
 * zooms holds the channel snapshots 0-7 (camera N reads channel N),
 * and shot_zoom blends them between packets. 0x2000 is the flight
 * default.
 * Brightness and saturation hold the channel snapshots 6599 reads.
 * 0x8000 is full, and brightness 0 leaves the picture black. Sun is
 * the channel 13 snapshot, the time of day as an angle from noon.
 * A 0xA0 write only sets the older value for reverse playback. */
typedef struct {
    int time;
    int camera;
    uint16_t zooms[FILM_CAMERA_COUNT];
    int brightness;
    int saturation;
    int sun;
    int propeller;
    int gear;
} Shot;

/* Opcode 0x99 replaces this card. Opcode 0x98 clears it. The game
 * copies both strings to the film record at +0xFE and 6511 draws
 * them after the scene. A clear stores 0xFF, which that drawer skips. */
#define CARD_TEXT 80

typedef struct {
    int time;
    int on;
    char line[2][CARD_TEXT];
} Card;

typedef struct {
    char title[64];
    char path[PATH_MAX];
    int frames;
    int packets;
    int shot_count;
    Shot *shots;
    int card_count;
    Card *cards;
    int cue_count;
    FilmCue *cues;
    Slot slots[MAX_SLOTS];
} Film;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static float horiz_feet(uint32_t raw)
{
    return (int32_t)raw / 6553.6f + 100000.f;
}

static float alt_feet(uint32_t raw)
{
    return -((int32_t)raw) / 6553.6f;
}

static float turns(uint16_t raw)
{
    return (int16_t)raw / 65536.f;
}

static int need(size_t pos, size_t n, size_t size)
{
    return pos + n <= size;
}

static bool add_word_key(WordTrack *track, int time, uint16_t value)
{
    if (track->count == track->capacity) {
        int next = track->capacity ? track->capacity * 2 : 4;
        WordKey *grown = realloc(track->keys, (size_t)next * sizeof *grown);
        if (!grown)
            return false;
        track->keys = grown;
        track->capacity = next;
    }
    track->keys[track->count++] = (WordKey){time, value};
    return true;
}

/* A definition can replace the shape from that packet onward. */
static bool add_shape(Slot *slot, int time, uint16_t shape)
{
    if (!add_word_key(&slot->shapes, time, shape))
        return false;
    slot->shape = shape;
    return true;
}

static uint16_t word_at_time(const WordTrack *track, double time)
{
    uint16_t value = 0;
    for (int i = 0; i < track->count; i++) {
        if (track->keys[i].time > time)
            break;
        value = track->keys[i].value;
    }
    return value;
}

static unsigned shape_at(const Slot *slot, double time)
{
    return word_at_time(&slot->shapes, time);
}

static bool add_card(Film *film, int time, int on, const char *top, const char *bottom)
{
    Card *grown = realloc(film->cards, (size_t)(film->card_count + 1) * sizeof *grown);
    if (!grown)
        return false;
    film->cards = grown;
    Card *card = &film->cards[film->card_count++];
    memset(card, 0, sizeof *card);
    card->time = time;
    card->on = on;
    if (top)
        snprintf(card->line[0], sizeof card->line[0], "%s", top);
    if (bottom)
        snprintf(card->line[1], sizeof card->line[1], "%s", bottom);
    return true;
}

/* 0x9C fills one of two pending slots, picked by bit 4 of its flag.
 * The last write in a packet wins and 64c4 plays both after the frame. */
static bool add_cues(Film *film, const FilmCue pending[2])
{
    for (int i = 0; i < 2; i++) {
        if (!pending[i].id)
            continue;
        FilmCue *grown = realloc(film->cues, (size_t)(film->cue_count + 1) * sizeof *grown);
        if (!grown)
            return false;
        film->cues = grown;
        film->cues[film->cue_count++] = pending[i];
    }
    return true;
}

static bool add_sample(Slot *slot, Sample sample)
{
    if (slot->count == slot->capacity) {
        int next = slot->capacity ? slot->capacity * 2 : 8;
        Sample *grown = realloc(slot->samples, (size_t)next * sizeof *grown);
        if (!grown)
            return false;
        slot->samples = grown;
        slot->capacity = next;
    }
    slot->samples[slot->count++] = sample;
    slot->used = 1;
    return true;
}

static bool read_pose(const uint8_t *data, size_t size, size_t *pos,
                      unsigned flags, Sample *sample)
{
    if (flags & FILM_POSITION) {
        if (!need(*pos, 12, size))
            return false;
        sample->x = horiz_feet(rd32(data + *pos));
        sample->y = alt_feet(rd32(data + *pos + 4));
        sample->z = horiz_feet(rd32(data + *pos + 8));
        sample->has_pos = 1;
        *pos += 12;
    }
    if (flags & FILM_ANGLES) {
        if (!need(*pos, 6, size))
            return false;
        sample->roll = turns(rd16(data + *pos));
        sample->pitch = turns(rd16(data + *pos + 2));
        sample->yaw = -turns(rd16(data + *pos + 4));
        sample->has_ang = 1;
        *pos += 6;
    }
    if (flags & FILM_MODEL_PARAMETER) {
        if (!need(*pos, 2, size))
            return false;
        sample->model_parameter = rd16(data + *pos);
        *pos += 2;
    }
    return true;
}

static void hold_omitted_pose(Film *film);

static bool load_film(const uint8_t *data, size_t size, Film *film)
{
    memset(film, 0, sizeof *film);
    if (size < FILM_HEADER_SIZE + 2 || memcmp(data, "FILM", 4) != 0)
        return false;

    size_t pos = FILM_HEADER_SIZE;
    int clock = 0;
    uint16_t zooms[FILM_CAMERA_COUNT];
    for (int i = 0; i < FILM_CAMERA_COUNT; i++)
        zooms[i] = FLIGHT_DEFAULT_ZOOM;
    /* 6936 copies the channel snapshots into the live table, which
     * starts at 0. Channel 13 is the sun, and channels 14 and 15 are
     * brightness and saturation. */
    int sun = 0;
    int brightness = 0;
    int saturation = 0;
    int propeller = 0;
    int gear = 0;
    int camera = 0;
    while (pos < size) {
        size_t start = pos;
        unsigned dt = data[pos++];
        if (dt & FILM_END_TIME_BIT) {
            film->frames = clock;
            hold_omitted_pose(film);
            return true;
        }
        clock += (int)dt;
        Sample pending[MAX_SLOTS];
        memset(pending, 0, sizeof pending);
        FilmCue cues[2] = {{0}, {0}};

        while (pos < size) {
            unsigned op = data[pos++];
            if (op == FILM_PACKET_END)
                break;
            if (op < FILM_KEYFRAME_BASE) {
                if (pos >= size)
                    return false;
                unsigned flags = data[pos++];
                if (!add_word_key(&film->slots[op].definitions, clock, flags))
                    return false;
                film->slots[op].flags = flags;
                film->slots[op].used = 1;
                Sample sample = {0};
                if (flags & FILM_HAS_DEFINITION) {
                    if (flags & FILM_HAS_SHAPE) {
                        if (!need(pos, 2, size))
                            return false;
                        if (!add_shape(&film->slots[op], clock, rd16(data + pos)))
                            return false;
                        pos += 2;
                    }
                    /* The definition payload uses the opposite sense of
                     * bits 3 and 4 from a later keyframe. */
                    unsigned as_key = 0;
                    if (!(flags & FILM_POSITION))
                        as_key |= FILM_POSITION;
                    if (!(flags & FILM_ANGLES))
                        as_key |= FILM_ANGLES;
                    if (!read_pose(data, size, &pos, as_key, &sample))
                        return false;
                }
                sample.time = clock;
                pending[op] = sample;
            } else if (op < FILM_SNAPSHOT_CHANNEL_BASE) {
                unsigned slot = op - FILM_KEYFRAME_BASE;
                Slot *object = &film->slots[slot];
                unsigned flags = object->flags;
                Sample sample = pending[slot];
                if (!read_pose(data, size, &pos, flags, &sample))
                    return false;
                if ((flags & FILM_MODEL_PARAMETER) &&
                    !add_word_key(&object->model_parameters, clock, sample.model_parameter))
                    return false;
                sample.time = clock;
                pending[slot] = sample;
            } else if (op < FILM_CAMERA_BASE ||
                       (op >= FILM_IMMEDIATE_CHANNEL_BASE &&
                        op < FILM_IMMEDIATE_CHANNEL_BASE + FILM_CHANNEL_COUNT)) {
                if (!need(pos, 2, size))
                    return false;
                int n = (int)(op & (FILM_CHANNEL_COUNT - 1));
                int value = (int)rd16(data + pos);
                /* 6936 blends the snapshots at +0xBE and +0xDE. The 0xA0
                 * values at +0x9E are read only in reverse playback. */
                if (op < FILM_CAMERA_BASE) {
                    if (n < FILM_CAMERA_COUNT)
                        zooms[n] = (uint16_t)value;
                    switch (n) {
                    case FILM_PROPELLER_CHANNEL: propeller = value; break;
                    case FILM_GEAR_CHANNEL: gear = value; break;
                    case FILM_SUN_CHANNEL: sun = value; break;
                    case FILM_BRIGHTNESS_CHANNEL: brightness = value; break;
                    case FILM_SATURATION_CHANNEL: saturation = value; break;
                    }
                }
                pos += 2;
            } else if (op < FILM_CLEAR_CARD) {
                /* 0x90–0x97 select camera slot 0–7. */
                camera = (int)op - FILM_CAMERA_BASE;
            } else if (op == FILM_CLEAR_CARD) {
                if (!add_card(film, clock, 0, NULL, NULL))
                    return false;
            } else if (op == FILM_SET_CARD) {
                char line[2][CARD_TEXT];
                line[0][0] = 0;
                line[1][0] = 0;
                int which = 0;
                size_t at = 0;
                while (which < 2) {
                    if (pos >= size)
                        return false;
                    unsigned char byte = data[pos++];
                    if (byte == 0) {
                        which++;
                        at = 0;
                        continue;
                    }
                    if (at + 1 < sizeof line[0]) {
                        line[which][at++] = (char)byte;
                        line[which][at] = 0;
                    }
                }
                if (film->title[0] == 0)
                    snprintf(film->title, sizeof film->title, "%s", line[0]);
                if (!add_card(film, clock, 1, line[0], line[1]))
                    return false;
            } else if (op == FILM_OBJECT_COUNT) {
                if (pos >= size)
                    return false;
                pos++;
            } else if (op == FILM_PLAY_SOUND) {
                if (!need(pos, 3, size))
                    return false;
                uint8_t flag = data[pos];
                cues[(flag >> 4) & 1] = (FilmCue){clock, flag, rd16(data + pos + 1)};
                pos += 3;
            } else {
                return false;
            }
        }
        if (!need(pos, 2, size))
            return false;
        unsigned span = rd16(data + pos);
        pos += 2;
        if (start + span != pos)
            return false;
        if (!add_cues(film, cues))
            return false;
        film->packets++;
        Shot *grown = realloc(film->shots, (size_t)film->packets * sizeof *grown);
        if (!grown)
            return false;
        film->shots = grown;
        Shot *shot = &film->shots[film->shot_count++];
        shot->time = clock;
        shot->camera = camera;
        memcpy(shot->zooms, zooms, sizeof zooms);
        shot->brightness = brightness;
        shot->saturation = saturation;
        shot->sun = sun;
        shot->propeller = propeller;
        shot->gear = gear;
        for (int i = 0; i < MAX_SLOTS; i++) {
            if (!pending[i].has_pos && !pending[i].has_ang && !film->slots[i].used)
                continue;
            if (!pending[i].has_pos && !pending[i].has_ang)
                continue;
            if (!add_sample(&film->slots[i], pending[i]))
                return false;
        }
    }
    film->frames = clock;
    hold_omitted_pose(film);
    return true;
}

static void free_film(Film *film)
{
    free(film->shots);
    free(film->cards);
    free(film->cues);
    for (int i = 0; i < MAX_SLOTS; i++) {
        free(film->slots[i].samples);
        free(film->slots[i].shapes.keys);
        free(film->slots[i].definitions.keys);
        free(film->slots[i].model_parameters.keys);
    }
}

/* Camera#2 props are shape 0x3A26. A film often omits that word; the
 * matching SETS\<name>.SET still has it at prop byte 4. */
static void mark_camera(Film *film, int slot, unsigned shape)
{
    if (slot < 0 || slot >= MAX_SLOTS)
        return;
    if (shape == CAMERA_PROP_SHAPE)
        film->slots[slot].camera = 1;
}

static void load_set_cameras(Film *film, const char *film_path)
{
    const char *base = strrchr(film_path, '/');
    base = base ? base + 1 : film_path;
    char stem[16];
    size_t stem_len = 0;
    while (base[stem_len] && base[stem_len] != '.' && stem_len + 1 < sizeof stem) {
        char c = base[stem_len];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        stem[stem_len++] = c;
    }
    stem[stem_len] = 0;

    char path[1024];
    const char *slash = strrchr(film_path, '/');
    FILE *file = NULL;
    if (slash) {
        int dir = (int)(slash - film_path);
        snprintf(path, sizeof path, "%.*s/../SETS/%s.SET", dir, film_path, stem);
        file = fopen(path, "rb");
    }
    if (!file) {
        snprintf(path, sizeof path, "SETS/%s.SET", stem);
        file = fopen(path, "rb");
    }
    if (!file)
        return;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return;
    }
    long length = ftell(file);
    rewind(file);
    uint8_t *data = length > 0 ? malloc((size_t)length) : NULL;
    if (!data || fread(data, 1, (size_t)length, file) != (size_t)length) {
        free(data);
        fclose(file);
        return;
    }
    fclose(file);
    if (length < SET_HEADER_SIZE)
        goto done;
    int events = data[SET_EVENT_COUNT_OFFSET];
    size_t props = SET_HEADER_SIZE + SET_EVENT_SIZE * (size_t)events;
    for (size_t at = props; at + SET_PROP_SIZE <= (size_t)length; at += SET_PROP_SIZE) {
        int slot = rd16(data + at);
        unsigned shape = rd16(data + at + SET_PROP_SHAPE_OFFSET);
        mark_camera(film, slot, shape);
        if (slot >= 0 && slot < MAX_SLOTS && film->slots[slot].shapes.count == 0 &&
            shape != 0)
            add_shape(&film->slots[slot], 0, shape);
    }
done:
    free(data);
}

static void mark_film_cameras(Film *film)
{
    for (int i = 0; i < MAX_SLOTS; i++) {
        const WordTrack *shapes = &film->slots[i].shapes;
        for (int k = 0; k < shapes->count; k++)
            mark_camera(film, i, shapes->keys[k].value);
    }
}

static int shot_index(const Film *film, double time)
{
    int lo = 0;
    int hi = film->shot_count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (film->shots[mid].time <= time)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

static Shot shot_at(const Film *film, double time)
{
    Shot none = {.camera = -1};
    if (!film->shot_count)
        return none;
    if (time <= film->shots[0].time)
        return film->shots[0];
    return film->shots[shot_index(film, time)];
}

static float snapshot_zoom(const Shot *shot, int camera)
{
    return shot->zooms[camera] ? shot->zooms[camera] : FLIGHT_DEFAULT_ZOOM;
}

/* The zoom of the camera on view. 6936 walks each channel from one
 * packet's snapshot to the next, like the poses. The fraction stays,
 * so a slow zoom also moves on frames between two film ticks. */
static float shot_zoom(const Film *film, double time)
{
    if (!film->shot_count)
        return FLIGHT_DEFAULT_ZOOM;
    int i = shot_index(film, time);
    const Shot *a = &film->shots[i];
    float zoom = snapshot_zoom(a, a->camera);
    if (time <= a->time || i + 1 == film->shot_count)
        return zoom;
    /* shot_index returns the last packet of a tick, so b is later. */
    const Shot *b = a + 1;
    float t = (float)((time - a->time) / (b->time - a->time));
    return zoom + (snapshot_zoom(b, a->camera) - zoom) * t;
}

/* 6599 rounds the high byte with shr/adc, then 668b uses that over 64.
 * Between packets the live value walks from the previous snapshot to
 * the next, which is the fraction in 922e. */
static int round_high(int value)
{
    int hi = (value >> 8) & 0xff;
    return (hi >> 1) + (hi & 1);
}

/* The live channels 6599 reads: saturation and brightness as the
 * rounded high byte, where 64 leaves a color unchanged, and the sun
 * as the whole word. */
static void grade_at(const Film *film, double time, int *sat, int *bri, int *sun_out)
{
    int brightness = 0;
    int saturation = 0;
    int sun = 0;
    if (film->shot_count > 0) {
        int i = time <= film->shots[0].time ? 0 : shot_index(film, time);
        brightness = film->shots[i].brightness;
        saturation = film->shots[i].saturation;
        sun = film->shots[i].sun;
        int next = i + 1;
        while (next < film->shot_count && film->shots[next].time <= film->shots[i].time)
            next++;
        if (next < film->shot_count) {
            double span = (double)film->shots[next].time - film->shots[i].time;
            double u = span > 0 ? (time - film->shots[i].time) / span : 0;
            if (u < 0)
                u = 0;
            if (u > 1)
                u = 1;
            brightness = (int)lround(brightness + (film->shots[next].brightness - brightness) * u);
            saturation = (int)lround(saturation + (film->shots[next].saturation - saturation) * u);
            sun = (int)lround(sun + (film->shots[next].sun - sun) * u);
        }
    }
    *sat = round_high(saturation);
    *bri = round_high(brightness);
    *sun_out = sun;
}

static int runtime_channel_at(const Film *film, int tick, bool gear)
{
    if (!film->shot_count || tick < film->shots[0].time)
        return 0;
    int i = shot_index(film, tick);
    const Shot *a = &film->shots[i];
    int value = gear ? a->gear : a->propeller;
    if (i + 1 == film->shot_count)
        return value;
    const Shot *b = &film->shots[i + 1];
    int next = gear ? b->gear : b->propeller;
    double fraction = (double)(tick - a->time) / (b->time - a->time);
    return (int)floor(value + (next - value) * fraction);
}

static MeshRuntime mesh_runtime_at(const Film *film, int tick)
{
    int propeller = runtime_channel_at(film, tick, false);
    /* 735d samples the previous rendered value. Use the previous film tick
     * so seeking and repeatedly drawing one tick produce the same mesh. */
    int previous = runtime_channel_at(film, tick - 1, false);
    unsigned delta = (uint16_t)(propeller - previous);
    if (delta > UINT8_MAX)
        delta = UINT8_MAX;
    return (MeshRuntime){
        /* 735d copies the scene time b6a6 to the word at selector
         * 0x10, which steps the smoke of shape 0x3A80. */
        .scene_time = (uint16_t)((unsigned)tick << 12),
        .propeller_speed = (uint16_t)(delta << 8),
        .propeller_angle = (uint16_t)(previous << 8),
        .gear_angle = (uint16_t)runtime_channel_at(film, tick, true),
    };
}

static uint16_t model_parameter_at(const Slot *slot, int tick)
{
    const WordTrack *track = &slot->model_parameters;
    if (!track->count || tick < track->keys[0].time)
        return 0;
    int lo = 0;
    int hi = track->count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (track->keys[mid].time <= tick)
            lo = mid;
        else
            hi = mid - 1;
    }
    const WordKey *a = &track->keys[lo];
    if (lo + 1 == track->count)
        return a->value;
    const WordKey *b = a + 1;
    double fraction = (double)(tick - a->time) / (b->time - a->time);
    return (uint16_t)floor(a->value + ((int)b->value - a->value) * fraction);
}

static void grade_rgb(float rgb[3], float sat, float bri)
{
    float r = rgb[0];
    float g = rgb[1];
    float b = rgb[2];
    float grey = (3.f * r + 4.f * g + b) / 8.f;
    rgb[0] = (grey + (r - grey) * sat) * bri;
    rgb[1] = (grey + (g - grey) * sat) * bri;
    rgb[2] = (grey + (b - grey) * sat) * bri;
    for (int i = 0; i < 3; i++) {
        if (rgb[i] < 0)
            rgb[i] = 0;
        if (rgb[i] > 1)
            rgb[i] = 1;
    }
}

/* Signed turns are [-0.5, 0.5). Past half a turn the value wraps, so
 * the step that continues the motion is the short arc. */
static float turn_delta(float from, float to)
{
    float d = to - from;
    if (d > 0.5f)
        d -= 1.f;
    if (d < -0.5f)
        d += 1.f;
    return d;
}

/* A keyframe writes only the parts its flags select. The game keeps
 * the rest from the previous packet. A tracking camera and a spinning
 * radar key angles every packet and position only when the object is
 * defined, so the held position has to stay on the later samples. */
static void hold_omitted_pose(Film *film)
{
    for (int s = 0; s < MAX_SLOTS; s++) {
        Slot *slot = &film->slots[s];
        Sample held = {0};
        for (int i = 0; i < slot->count; i++) {
            Sample *sample = &slot->samples[i];
            if (sample->has_pos) {
                held.x = sample->x;
                held.y = sample->y;
                held.z = sample->z;
                held.has_pos = 1;
            } else if (held.has_pos) {
                sample->x = held.x;
                sample->y = held.y;
                sample->z = held.z;
                sample->has_pos = 1;
            }
            if (sample->has_ang) {
                held.roll = sample->roll;
                held.pitch = sample->pitch;
                held.yaw = sample->yaw;
                held.has_ang = 1;
            } else if (held.has_ang) {
                sample->roll = held.roll;
                sample->pitch = held.pitch;
                sample->yaw = held.yaw;
                sample->has_ang = 1;
            }
        }
    }
}

static Sample pose_at(const Slot *slot, double time)
{
    Sample pose = {0};
    if (!slot->count)
        return pose;
    const Sample *samples = slot->samples;
    if (time <= samples[0].time)
        return samples[0];
    int last = slot->count - 1;
    if (time >= samples[last].time)
        return samples[last];
    /* Several packets can share a time (a cut with dt 0). The later
     * one is the pose at that tick, and the blend runs from there to
     * the next later tick. */
    int hi = 0;
    while (hi < last && samples[hi + 1].time <= time)
        hi++;
    const Sample *a = &samples[hi];
    const Sample *b = &samples[hi + 1];
    float span = (float)(b->time - a->time);
    float t = span > 0 ? (float)((time - a->time) / span) : 0;
    pose = *a;
    if (a->has_pos && b->has_pos) {
        pose.x = a->x + (b->x - a->x) * t;
        pose.y = a->y + (b->y - a->y) * t;
        pose.z = a->z + (b->z - a->z) * t;
        pose.has_pos = 1;
    }
    if (a->has_ang && b->has_ang) {
        pose.roll = a->roll + turn_delta(a->roll, b->roll) * t;
        pose.pitch = a->pitch + turn_delta(a->pitch, b->pitch) * t;
        pose.yaw = a->yaw + turn_delta(a->yaw, b->yaw) * t;
        pose.has_ang = 1;
    }
    return pose;
}

static int dump_film(const Film *film, unsigned flags)
{
    int objects = 0;
    for (int i = 0; i < MAX_SLOTS; i++)
        if (film->slots[i].used)
            objects++;
    printf("%s  %d packets  %d frames  %d objects\n",
           flags & FILM_TAKE_FLAG ? "take" : "film",
           film->packets, film->frames, objects);
    if (film->title[0])
        printf("title: %s\n", film->title);
    for (int i = 0; i < MAX_SLOTS; i++) {
        const Slot *slot = &film->slots[i];
        if (!slot->used)
            continue;
        int varies = 0;
        const WordTrack *shapes = &slot->shapes;
        unsigned first = shapes->count ? shapes->keys[0].value : slot->shape;
        for (int k = 1; k < shapes->count; k++) {
            if (shapes->keys[k].value != shapes->keys[k - 1].value)
                varies = 1;
        }
        printf("  slot %2d  flags %02x  shape %04x  samples %d%s%s\n",
               i, slot->flags, first, slot->count,
               varies ? "  shape varies" : "",
               slot->camera ? "  camera" : "");
    }
    int shown = -2;
    for (int s = 0; s < film->shot_count; s++) {
        if (s + 1 < film->shot_count &&
            film->shots[s + 1].time == film->shots[s].time)
            continue;
        int camera = film->shots[s].camera;
        if (camera == shown)
            continue;
        shown = camera;
        if (camera == 0)
            printf("  frame %d  cockpit  zoom %d\n",
                   film->shots[s].time, film->shots[s].zooms[0]);
        else
            printf("  frame %d  camera %d  zoom %d\n",
                   film->shots[s].time, camera, film->shots[s].zooms[camera]);
    }
    int shown_on = -1;
    const char *shown_top = "";
    const char *shown_bottom = "";
    for (int i = 0; i < film->card_count; i++) {
        if (i + 1 < film->card_count &&
            film->cards[i + 1].time == film->cards[i].time)
            continue;
        const Card *card = &film->cards[i];
        if (!card->on && shown_on <= 0)
            continue;
        if (card->on && shown_on == 1 &&
            strcmp(shown_top, card->line[0]) == 0 &&
            strcmp(shown_bottom, card->line[1]) == 0)
            continue;
        shown_on = card->on;
        shown_top = card->line[0];
        shown_bottom = card->line[1];
        if (!card->on)
            printf("  frame %d  title off\n", card->time);
        else if (card->line[1][0])
            printf("  frame %d  title \"%s\" / \"%s\"\n",
                   card->time, card->line[0], card->line[1]);
        else
            printf("  frame %d  title \"%s\"\n", card->time, card->line[0]);
    }
    return 0;
}

/* Island vertices stay in absolute feet. mediump would lose the
 * fraction at that magnitude, so the position math is highp. Objects
 * and the sky pass a zero eye and are already in camera space. The
 * version line lets a desktop OpenGL context, which VR needs, take
 * the same GLSL ES source. */
static const char *vertex_src =
    "#version 100\n"
    "precision highp float;\n"
    "attribute vec3 a_pos;\n"
    "attribute vec3 a_color;\n"
    /* Scenery in the pool, see SceneryVertex. Zero for all else. */
    "attribute vec3 a_origin;\n"
    "attribute vec3 a_out;\n"
    "attribute vec3 a_side;\n"
    "attribute vec2 a_size;\n"
    "uniform float u_pixel;\n"
    "uniform mat4 u_mvp;\n"
    "uniform vec3 u_eye;\n"
    "uniform highp float u_depth_bias;\n"
    "uniform vec4 u_time_colors[31];\n"
    "uniform mediump float u_haze_mode;\n"
    "uniform float u_haze_unit;\n"
    "uniform mat3 u_sky_ray;\n"
    "uniform mediump float u_speckle;\n"
    "varying mediump vec3 v_color;\n"
    "varying mediump float v_glow;\n"
    "varying mediump vec3 v_rel;\n"
    "varying highp float v_depth;\n"
    "varying highp vec3 v_spk;\n"
    "void main() {\n"
    "  vec3 rel = (a_origin - u_eye) + a_pos;\n"
    /* A stroke, as in append_strokes. */
    "  if (a_size.x > 0.0) {\n"
    "    vec3 mid = rel - a_out * a_size.y;\n"
    "    float dist = max(length(mid), 1e-6);\n"
    "    float across = dot(a_side, mid) / dist;\n"
    "    float shown = sqrt(max(0.0, 1.0 - across * across));\n"
    "    rel += (a_out + a_side) * max(a_size.x, 0.5 * u_pixel * dist / max(shown, 0.25));\n"
    "  }\n"
    "  gl_Position = u_mvp * vec4(rel, 1.0);\n"
    "  gl_PointSize = 1.0;\n"
    "  v_depth = gl_Position.w;\n"
    "  gl_Position.z -= u_depth_bias * gl_Position.w;\n"
    "  v_color = a_color;\n"
    "  v_rel = u_haze_mode > 1.5 ? u_sky_ray * vec3(a_pos.xy, 1.0)\n"
    "                            : rel * u_haze_unit;\n"
    "  v_spk = u_speckle > 1.5 && u_speckle < 2.5 ? u_sky_ray * vec3(a_pos.xy, 1.0)\n"
    "                                             : rel;\n"
    "  v_glow = 0.0;\n"
    "  if (a_color.r > 1.5) {\n"
    "    vec4 c = u_time_colors[int(a_color.g + 0.5)];\n"
    "    v_color = c.rgb;\n"
    "    v_glow = c.a;\n"
    "  }\n"
    "}\n";

/* 668b. Brightness and saturation are the rounded high bytes of
 * channels 14 and 15, divided by 64. Both 0x40 reproduce the color.
 * Brightness 0 is black. The title is index 255 and skips this.
 * u_bri is dimmed at night, and the colors the night leaves out use
 * u_glow_bri.
 *
 * The haze is not the game's. It thins out with height: v_rel is the
 * way from the eye to the point in units of the haze's scale height,
 * and u_haze_eye the eye's height in those units. The optical depth
 * along that way is u_haze_density * |rel| * exp(-h0) times the mean
 * of exp(-y) over the climb y = rel.y. Mode 1 hazes geometry. Mode 2
 * is the sea below the sky's bands: v_rel is then the ray through the
 * pixel, which meets sea level at u_haze_eye below the eye. The haze
 * color is a sky color, dimmed at night like the ground it covers.
 *
 * The speckles are not the game's either. They show movement on the
 * flat ground and sea near the eye, like the dots of some flight
 * games of the time. v_spk is the way from the eye to the point in
 * feet, and in mode 2, the sea, the ray through the pixel, which meets
 * sea level u_spk_eye.y below the eye. Mode 1 is the terrain and the
 * fields on it, and mode 3 the other scenery, which only the faces
 * that look up take, so it needs the derivatives to find them. A
 * layer puts a dot at a random place in some of its square cells,
 * lighter or darker than the ground, and measures the way to it on
 * the screen: along the view the ground is foreshortened by the sine
 * of the angle it is seen at. A dot shrinks with distance to one
 * pixel of the window, and then fades out. The cells grow with the
 * eye's height in steps of two, and two layers blend across a step.
 * A layer reaches SPK_REACH cells, and no farther than u_spk_reach.
 * u_spk_eye.xz is the eye modulo a period of 1024 of the largest
 * cells, so the cell numbers stay small. */
static const char *fragment_src =
    "#version 100\n"
    "#ifdef GL_OES_standard_derivatives\n"
    "#extension GL_OES_standard_derivatives : enable\n"
    "#define SPK_NORMAL 1\n"
    "#endif\n"
    "precision mediump float;\n"
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "#define SPK highp\n"
    "#else\n"
    "#define SPK mediump\n"
    "#endif\n"
    "#define SPK_REACH 40.0\n"
    "varying mediump vec3 v_color;\n"
    "varying mediump float v_glow;\n"
    "varying mediump vec3 v_rel;\n"
    "varying SPK float v_depth;\n"
    "uniform mediump vec4 u_cut;\n"
    "varying SPK vec3 v_spk;\n"
    "uniform mediump float u_speckle;\n"
    "uniform SPK vec3 u_spk_eye;\n"
    "uniform SPK float u_spk_px;\n"
    "uniform SPK float u_spk_dot;\n"
    /* Store linear eye depth independently of painter offsets. The
     * three base-255 digits cover 16k feet at millifeet precision.
     * White is empty. Reconstruct positions at texel centers so even
     * an oblique, flat polygon cannot occlude itself. */
    "#if defined(SPK_NORMAL) && defined(GL_FRAGMENT_PRECISION_HIGH)\n"
    "#define HAVE_AO\n"
    "uniform int u_ao;\n"
    "uniform highp sampler2D u_depth;\n"
    "uniform highp vec4 u_rect;\n"
    "uniform highp vec4 u_rays;\n"
    "highp vec3 position(highp vec2 uv, highp float z) {\n"
    "  return vec3(u_rays.xy + uv * u_rays.zw, -1.0) * z;\n"
    "}\n"
    "uniform highp sampler2D u_samples;\n"
    "highp float depthAt(highp vec2 uv) {\n"
    "  highp vec3 digits = texture2D(u_depth, uv).rgb;\n"
    "  return dot(digits, vec3(1.0, 1.0/255.0, 1.0/65025.0)) * 16384.0;\n"
    "}\n"
    "highp float occlusion(highp vec2 uv, highp vec3 p, highp vec3 n) {\n"
    "  highp vec2 scale = u_rect.zw / (v_depth * u_rays.zw);\n"
    /* Up to twelve feet, capped at 1/12 of the view height in close-ups.
     * Rotate the spiral with interleaved gradient noise. Each pixel
     * keeps its angle across frames, while neighbors fill in gaps. */
    "  highp float radius = min(12.0, u_rect.w / (12.0 * scale.y));\n"
    "  if (scale.y * radius < 1.0 || v_depth > 16000.0) return 0.0;\n"
    "  highp float angle = 6.2831853 * fract(52.9829189 *\n"
    "      fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
    "  highp vec2 dir = vec2(cos(angle), sin(angle));\n"
    "  const int count = 64;\n"
    "  highp float sum = 0.0;\n"
    "  for (int i = 0; i < count; ++i) {\n"
    "    highp float t = (float(i) + 0.5) / float(count);\n"
    "    highp vec2 q = uv + floor(dir * scale * radius * t + 0.5) / u_rect.zw;\n"
    "    dir = mat2(-0.737369, 0.675490, -0.675490, -0.737369) * dir;\n"
    "    if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, vec2(1.0)))) continue;\n"
    "    highp float z = depthAt(q);\n"
    "    highp vec3 delta = position(q, z) - p;\n"
    "    highp float d = length(delta);\n"
    "    highp float cosine = (dot(n, delta) - 0.006) / max(d, 0.001);\n"
    "    sum += max(cosine - 0.05, 0.0) * (1.0 - smoothstep(0.2 * radius, radius, d));\n"
    "  }\n"
    "  return min(0.32, sum * (1.5 / float(count))) * smoothstep(1.0, 5.0, scale.y * radius);\n"
    "}\n"
    /* Bilateral weights use distance to the tangent plane, so a
     * receding runway still filters along its length. Reject other
     * faces by normal even where they meet at the same depth. */
    "highp float filteredAO(highp vec2 uv, highp vec3 p, highp vec3 n) {\n"
    "  if (v_depth > 16000.0) return 0.0;\n"
    "  highp float tolerance = 0.004 + 0.5 * v_depth * u_rays.w / u_rect.w;\n"
    "  highp float sum = 0.0;\n"
    "  highp float weights = 0.0;\n"
    "  for (int y = -2; y <= 2; ++y) {\n"
    "    for (int x = -2; x <= 2; ++x) {\n"
    "      highp vec2 offset = vec2(float(x), float(y));\n"
    "      highp vec2 q = uv + offset / u_rect.zw;\n"
    "      if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, vec2(1.0)))) continue;\n"
    "      highp vec4 tap = texture2D(u_samples, q);\n"
    "      highp vec3 delta = position(q, depthAt(q)) - p;\n"
    "      highp float plane = abs(dot(n, delta)) / tolerance;\n"
    "      highp float alignment = dot(n, tap.rgb * 2.0 - 1.0);\n"
    "      highp float weight = exp(-0.32 * dot(offset, offset))\n"
    "          * smoothstep(0.90, 0.99, alignment) * (1.0 - smoothstep(0.25, 1.0, plane));\n"
    "      weights += weight;\n"
    "      sum += weight * tap.a;\n"
    "    }\n"
    "  }\n"
    "  return sum / max(weights, 0.001);\n"
    "}\n"
    "#endif\n"
    "uniform bool u_dither;\n"
    "float bayer2(vec2 p) {\n"
    "  vec2 b = mod(p, 2.0);\n"
    "  return 2.0 * abs(b.x - b.y) + b.y;\n"
    "}\n"
    "uniform SPK float u_spk_reach;\n"
    "SPK float spk_hash(SPK vec2 c) {\n"
    "  SPK vec3 p = fract(vec3(c.xyx) * 0.1031);\n"
    "  p += dot(p, p.yzx + 33.33);\n"
    "  return fract((p.x + p.y) * p.z);\n"
    "}\n"
    /* The island has palette inks, not material IDs. Classify before
     * saturation, dusk and haze. The highway's warm grey (#776b6b)
     * belongs with the neutral ramps, olive greens with grass. */
    "const int GRASS = 0, SOIL = 1, PAVING = 2, WATER = 3;\n"
    "int surface(vec3 ink) {\n"
    "  if ((u_speckle > 1.5 && u_speckle < 2.5) || ink.b > max(ink.r, ink.g) + 0.12)\n"
    "    return WATER;\n"
    "  float chroma = max(ink.r, max(ink.g, ink.b)) - min(ink.r, min(ink.g, ink.b));\n"
    "  if (chroma < 0.12) return PAVING;\n"
    "  return ink.g >= ink.r ? GRASS : SOIL;\n"
    "}\n"
    "SPK float spk_layer(SPK vec3 rel, SPK float dist, SPK float size, int kind) {\n"
    "  if (kind == PAVING) size *= 0.5;\n"
    "  SPK float reach = min(SPK_REACH * size, u_spk_reach);\n"
    "  if (dist > reach) return 0.0;\n"
    "  SPK vec2 w = (rel.xz + u_spk_eye.xz) / size;\n"
    "  SPK vec2 cell = mod(floor(w), 1024.0);\n"
    "  SPK float pick = spk_hash(cell);\n"
    "  if (pick > 0.6) return 0.0;\n"
    "  SPK vec2 at = vec2(spk_hash(cell + 17.0), spk_hash(cell + 41.0));\n"
    "  SPK vec2 d = (fract(w) - 0.2 - 0.6 * at) * size;\n"
    "  SPK float horiz = length(rel.xz);\n"
    "  SPK vec2 dir = horiz > 1e-3 ? rel.xz / horiz : vec2(1.0, 0.0);\n"
    "  SPK float sine = max(abs(rel.y) / dist, 1e-3);\n"
    "  SPK vec2 s = vec2(dot(d, dir) * sine, dir.x * d.y - dir.y * d.x) / dist;\n"
    "  SPK float range = dist / reach;\n"
    "  SPK float scale = kind == PAVING ? 0.38 : kind == SOIL ? 0.76 : 1.0;\n"
    "  SPK float radius = mix(max(u_spk_dot * scale, 0.5 * u_spk_px),\n"
    "                         0.5 * u_spk_px, smoothstep(0.1, 0.6, range));\n"
    "  if (kind == WATER) s *= vec2(1.7, 0.64);\n"
    "  SPK float cover = clamp((radius - length(s)) / u_spk_px + 0.5, 0.0, 1.0);\n"
    "  SPK float margin = 0.2 * size * sine / (radius * dist);\n"
    "  SPK float start = kind == PAVING ? 0.15 : kind == SOIL ? 0.4 : 0.6;\n"
    "  SPK float fade = (1.0 - smoothstep(start, 1.0, range)) * clamp(margin - 1.0, 0.0, 1.0);\n"
    "  return cover * fade * (pick < 0.3 ? 1.0 : -1.0);\n"
    "}\n"
    "mediump float speckle(int kind) {\n"
    "  SPK vec3 rel = v_spk;\n"
    "  if (u_speckle < 1.5 || u_speckle > 2.5) {\n"
    "#ifdef SPK_NORMAL\n"
    "    SPK vec3 n = cross(dFdx(rel), dFdy(rel));\n"
    "    if (abs(n.y) < 0.8 * length(n)) return 0.0;\n"
    "#else\n"
    "    if (u_speckle > 2.5) return 0.0;\n"
    "#endif\n"
    "  } else {\n"
    "    if (rel.y > -1e-4) return 0.0;\n"
    "    rel *= u_spk_eye.y / -rel.y;\n"
    "  }\n"
    "  SPK float dist = max(length(rel), 1.0);\n"
    "  SPK float level = log2(clamp(u_spk_eye.y * 0.3, 4.0, 128.0));\n"
    "  SPK float size = exp2(floor(level));\n"
    "  SPK float t = level - floor(level);\n"
    "  return spk_layer(rel, dist, size, kind) * min(1.0, 2.0 - 2.0 * t) +\n"
    "         spk_layer(rel, dist, 2.0 * size, kind) * min(1.0, 2.0 * t);\n"
    "}\n"
    "uniform mediump float u_haze_mode;\n"
    "uniform mediump float u_haze_density;\n"
    "uniform mediump float u_haze_eye;\n"
    "uniform mediump vec3 u_haze_color;\n"
    "uniform mediump float u_sat;\n"
    "uniform mediump float u_bri;\n"
    "uniform mediump float u_glow_bri;\n"
    "uniform sampler2D u_bitmap;\n"
    "uniform int u_textured;\n"
    "void main() {\n"
    /* Clear the canopy and the space between the seat back and the
     * instrument panel separately, preserving wings above the rim. */
    "  if (u_cut.x > 0.0) {\n"
    "    if (all(lessThan(abs(v_spk), u_cut.xyz))) discard;\n"
    "    if (abs(v_spk.x) < u_cut.w && v_spk.y < 0.0 && v_spk.y > -3.9\n"
    "        && v_spk.z > -2.0 && v_spk.z < 2.85) discard;\n"
    "  }\n"
    "  mediump vec3 color = v_color;\n"
    "  if (u_textured != 0) {\n"
    "    SPK vec2 uv = v_color.rg;\n"
    /* Sharp bilinear. Keep texel centers flat and limit the blend across
     * each boundary to a screen pixel. At minification leave the UVs
     * untouched so the sampler can use the original mip footprint. */
    "#ifdef GL_OES_standard_derivatives\n"
    "    if (u_textured == 3) {\n"
    "      const vec2 size = vec2(320.0, 200.0);\n"
    "      SPK vec2 p = uv * size;\n"
    "      SPK vec2 span = clamp(fwidth(p), 0.0001, 1.0);\n"
    "      SPK vec2 edge = floor(p + 0.5);\n"
    "      uv = (edge + clamp((p - edge) / span, -0.5, 0.5)) / size;\n"
    "    }\n"
    "#endif\n"
    "    mediump vec4 pixel = texture2D(u_bitmap, uv);\n"
    "    if (u_textured >= 2) { gl_FragColor = pixel; return; }\n"
    "    if (pixel.a == 0.0) discard;\n"
    "    color = pixel.rgb;\n"
    "  }\n"
    "#ifdef HAVE_AO\n"
    "  highp float shade = 0.0;\n"
    "  if (u_ao >= 2 && u_textured == 0) {\n"
    "    highp vec2 uv = (gl_FragCoord.xy - u_rect.xy) / u_rect.zw;\n"
    "    highp vec3 p = position(uv, v_depth);\n"
    "    highp vec3 n = normalize(cross(dFdx(p), dFdy(p)));\n"
    "    if (u_ao == 2) {\n"
    "      gl_FragColor = vec4(n * 0.5 + 0.5, occlusion(uv, p, n));\n"
    "      return;\n"
    "    }\n"
    "    shade = filteredAO(uv, p, n);\n"
    "  }\n"
    "  if ((u_ao == 1 || u_ao == 2) && u_textured != 0) discard;\n"
    "  if (u_ao == 1) {\n"
    "    highp float depth = min(v_depth / 16384.0, 0.99999);\n"
    "    highp vec3 enc = fract(depth * vec3(1.0, 255.0, 65025.0));\n"
    "    enc.xy -= enc.yz / 255.0;\n"
    "    gl_FragColor = vec4(enc, 1.0);\n"
    "    return;\n"
    "  }\n"
    "#endif\n"
    "  mediump float r = color.r;\n"
    "  mediump float g = color.g;\n"
    "  mediump float b = color.b;\n"
    "  mediump float grey = (3.0 * r + 4.0 * g + b) / 8.0;\n"
    "  mediump float bri = mix(u_bri, u_glow_bri, v_glow);\n"
    "  r = (grey + (r - grey) * u_sat) * bri;\n"
    "  g = (grey + (g - grey) * u_sat) * bri;\n"
    "  b = (grey + (b - grey) * u_sat) * bri;\n"
    "  mediump vec3 rgb = vec3(r, g, b);\n"
    "  if (u_speckle > 0.5) {\n"
    "    int kind = surface(color);\n"
    "    float k = clamp(speckle(kind), -1.0, 1.0);\n"
    "    if (kind == PAVING) {\n"
    "      float midtone = 1.0 - smoothstep(0.65, 0.9, grey);\n"
    "      rgb *= 1.0 + 0.105 * k * midtone;\n"
    "    } else if (kind == WATER) {\n"
    "      rgb = k > 0.0 ? mix(rgb, vec3(bri), 0.26 * k) : rgb * (1.0 + 0.13 * k);\n"
    "    } else {\n"
    "      float contrast = kind == GRASS ? 0.32 : 0.19;\n"
    "      vec3 sunlit = mix(rgb, vec3(bri), 0.55);\n"
    "      rgb = k > 0.0 ? mix(rgb, sunlit, contrast * k) : rgb * (1.0 + contrast * k);\n"
    "    }\n"
    "  }\n"
    "#ifdef HAVE_AO\n"
    "  if (u_ao == 3 && u_textured == 0)\n"
    "    rgb *= 1.0 - shade * (1.0 - v_glow);\n"
    "#endif\n"
    "  if (u_haze_mode > 0.5) {\n"
    "    mediump vec3 rel = v_rel;\n"
    "    mediump float len = length(rel);\n"
    "    if (u_haze_mode > 1.5) {\n"
    "      mediump float down = -rel.y / max(len, 1e-6);\n"
    "      len = u_haze_eye / max(down, u_haze_eye / 64.0 + 1e-3);\n"
    "      rel.y = -u_haze_eye;\n"
    "    }\n"
    "    mediump float y = rel.y;\n"
    "    mediump float mean = abs(y) < 1e-3 ? 1.0 - 0.5 * y : (1.0 - exp(-y)) / y;\n"
    "    mediump float depth = u_haze_density * len * exp(-u_haze_eye) * mean;\n"
    "    mediump vec3 haze = u_haze_color;\n"
    "    mediump float hgrey = (3.0 * haze.r + 4.0 * haze.g + haze.b) / 8.0;\n"
    "    haze = (vec3(hgrey) + (haze - vec3(hgrey)) * u_sat) * u_bri;\n"
    "    rgb = mix(rgb, haze, 1.0 - exp(-depth));\n"
    "  }\n"
    /* Interleave two Bayer ranks and center each threshold in its bin. */
    "  if (u_dither) {\n"
    "    vec2 p = floor(gl_FragCoord.xy);\n"
    "    float rank = 4.0 * bayer2(p) + bayer2(floor(p * 0.5));\n"
    "    rgb = floor(rgb * 31.0 + (rank + 0.5) / 16.0) / 31.0;\n"
    "  }\n"
    "  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        fprintf(stderr, "%s\n", log);
        return 0;
    }
    return shader;
}

static GLuint link_program(const char *vertex_src, const char *fragment_src)
{
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_src);
    if (!vs || !fs)
        return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "a_pos");
    glBindAttribLocation(program, 1, "a_color");
    glBindAttribLocation(program, 2, "a_origin");
    glBindAttribLocation(program, 3, "a_out");
    glBindAttribLocation(program, 4, "a_side");
    glBindAttribLocation(program, 5, "a_size");
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512];
        glGetProgramInfoLog(program, sizeof log, NULL, log);
        fprintf(stderr, "%s\n", log);
        return 0;
    }
    return program;
}

static void perspective(float *m, float fovy, float aspect, float near, float far)
{
    memset(m, 0, 16 * sizeof *m);
    float f = 1.f / tanf(fovy * 0.5f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (far + near) / (near - far);
    m[11] = -1.f;
    m[14] = (2.f * far * near) / (near - far);
}

/* An off-axis frustum from the tangents of its half angles. Left and
 * down are negative. */
typedef struct {
    float left, right, down, up;
} Fov;

static Fov symmetric_fov(float fovy, float aspect)
{
    float t = tanf(fovy * 0.5f);
    Fov fov = {-t * aspect, t * aspect, -t, t};
    return fov;
}

static void frustum(float *m, Fov fov, float near, float far)
{
    memset(m, 0, 16 * sizeof *m);
    m[0] = 2.f / (fov.right - fov.left);
    m[5] = 2.f / (fov.up - fov.down);
    m[8] = (fov.right + fov.left) / (fov.right - fov.left);
    m[9] = (fov.up + fov.down) / (fov.up - fov.down);
    /* Keep the extruded end of a shadow volume on the far clip plane. */
    m[10] = isinf(far) ? -1.f : (far + near) / (near - far);
    m[11] = -1.f;
    m[14] = isinf(far) ? -2.f * near : (2.f * far * near) / (near - far);
}

static void look(float *m, float eye_x, float eye_y, float eye_z,
                 float at_x, float at_y, float at_z)
{
    float fx = at_x - eye_x, fy = at_y - eye_y, fz = at_z - eye_z;
    float fl = sqrtf(fx * fx + fy * fy + fz * fz);
    fx /= fl; fy /= fl; fz /= fl;
    float ux = 0, uy = 1, uz = 0;
    float sx = fy * uz - fz * uy;
    float sy = fz * ux - fx * uz;
    float sz = fx * uy - fy * ux;
    float sl = sqrtf(sx * sx + sy * sy + sz * sz);
    if (sl < 1e-4f) {
        sx = 1; sy = 0; sz = 0; sl = 1;
    }
    sx /= sl; sy /= sl; sz /= sl;
    ux = sy * fz - sz * fy;
    uy = sz * fx - sx * fz;
    uz = sx * fy - sy * fx;
    memset(m, 0, 16 * sizeof *m);
    m[0] = sx; m[4] = sy; m[8] = sz;
    m[1] = ux; m[5] = uy; m[9] = uz;
    m[2] = -fx; m[6] = -fy; m[10] = -fz;
    m[12] = -(sx * eye_x + sy * eye_y + sz * eye_z);
    m[13] = -(ux * eye_x + uy * eye_y + uz * eye_z);
    m[14] = fx * eye_x + fy * eye_y + fz * eye_z;
    m[15] = 1;
}

static void multiply(float *out, const float *a, const float *b)
{
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            out[col * 4 + row] =
                a[row] * b[col * 4] + a[4 + row] * b[col * 4 + 1] +
                a[8 + row] * b[col * 4 + 2] + a[12 + row] * b[col * 4 + 3];
        }
    }
}

/* File angles, with yaw already stored negated. The game's matrix is
 * yaw × pitch × roll in Y-down space (1f59:04e5). Negating pitch and
 * roll and applying roll, then pitch, then yaw is that matrix with Y
 * flipped up. Local +Z is the nose and the direction the camera looks. */
/* Keep the original three rotations and their rounding, but evaluate
 * the trigonometry just once per placement. Scenery only translates. */
typedef struct {
    float cr, sr, cp, sp, cy, sy;
} ObjectRotation;

static ObjectRotation object_rotation(float yaw, float pitch, float roll)
{
    return (ObjectRotation){cosf(-roll), sinf(-roll), cosf(-pitch), sinf(-pitch),
                            cosf(yaw), sinf(yaw)};
}

SDL_FORCE_INLINE void rotate_point(const ObjectRotation *rotation, float x, float y, float z,
                                   float *ox, float *oy, float *oz)
{
    if (!rotation) {
        *ox = x;
        *oy = y;
        *oz = z;
        return;
    }
    float cr = rotation->cr, sr = rotation->sr;
    float cp = rotation->cp, sp = rotation->sp;
    float cy = rotation->cy, sy = rotation->sy;
    float x1 = cr * x - sr * y;
    float y1 = sr * x + cr * y;
    float z1 = z;
    float y2 = cp * y1 - sp * z1;
    float z2 = sp * y1 + cp * z1;
    float x2 = x1;
    *ox = cy * x2 + sy * z2;
    *oy = y2;
    *oz = -sy * x2 + cy * z2;
}

/* Eye at the origin. +X is screen right, +Y is screen up, +Z is forward. */
static void object_basis(float *m, float yaw, float pitch, float roll)
{
    ObjectRotation rotation = object_rotation(yaw, pitch, roll);
    float rx, ry, rz, ux, uy, uz, fx, fy, fz;
    rotate_point(&rotation, 1, 0, 0, &rx, &ry, &rz);
    rotate_point(&rotation, 0, 1, 0, &ux, &uy, &uz);
    rotate_point(&rotation, 0, 0, 1, &fx, &fy, &fz);
    memset(m, 0, 16 * sizeof *m);
    m[0] = rx; m[4] = ry; m[8] = rz;
    m[1] = ux; m[5] = uy; m[9] = uz;
    m[2] = -fx; m[6] = -fy; m[10] = -fz;
    m[15] = 1;
}

/* 5×7 glyphs, seven rows, the low five bits, top row first. */
static int glyph_row(char c, int row)
{
    static const uint8_t digit[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
        {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x0E, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x0E},
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x0E},
    };
    static const uint8_t letter[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
        {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    };
    static const struct {
        char c;
        uint8_t rows[7];
    } mark[] = {
        {'.', {0, 0, 0, 0, 0, 0x0C, 0x0C}},
        {',', {0, 0, 0, 0, 0x0C, 0x04, 0x08}},
        {':', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0}},
        {'-', {0, 0, 0, 0x1F, 0, 0, 0}},
        {'+', {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0}},
        {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}},
        {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
        {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}},
        {'_', {0, 0, 0, 0, 0, 0, 0x1F}},
        {'\'', {0x04, 0x04, 0x08, 0, 0, 0, 0}},
        {'=', {0, 0, 0x1F, 0, 0x1F, 0, 0}},
        {'/', {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10}},
        {'\\', {0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01}},
        {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04}},
        {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04}},
        {'&', {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D}},
        {'$', {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04}},
        {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
        {'*', {0, 0x04, 0x15, 0x0E, 0x15, 0x04, 0}},
        {'<', {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}},
        {'>', {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}},
        {'@', {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E}},
        {';', {0, 0x0C, 0x0C, 0, 0x0C, 0x04, 0x08}},
        {'"', {0x0A, 0x0A, 0, 0, 0, 0, 0}},
        {'{', {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02}},
        {'}', {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08}},
        {'[', {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E}},
        {']', {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E}},
    };
    for (size_t i = 0; i < sizeof mark / sizeof mark[0]; i++)
        if (mark[i].c == c)
            return row >= 0 && row <= 6 ? mark[i].rows[row] : 0;
    if (row < 0 || row > 6)
        return 0;
    if (c >= '0' && c <= '9')
        return digit[c - '0'][row];
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z')
        return letter[c - 'A'][row];
    return 0;
}

static void ortho(float *m, float w, float h)
{
    memset(m, 0, 16 * sizeof *m);
    m[0] = 2.f / w;
    m[5] = 2.f / h;
    m[10] = -1.f;
    m[12] = -1.f;
    m[13] = -1.f;
    m[15] = 1.f;
}

static int push_quad(float *verts, int n, int cap,
                     float x, float y, float w, float h,
                     float r, float g, float b)
{
    if (n + 6 > cap)
        return n;
    float corners[6][2] = {
        {x, y}, {x + w, y}, {x, y + h},
        {x, y + h}, {x + w, y}, {x + w, y + h},
    };
    for (int i = 0; i < 6; i++) {
        float *v = &verts[n * 6];
        v[0] = corners[i][0];
        v[1] = corners[i][1];
        v[2] = 0;
        v[3] = r; v[4] = g; v[5] = b;
        n++;
    }
    return n;
}

/* PFONT.BIN is loaded at DS:BE50. Byte c is the width of character c.
 * The 8-row bitmap starts at file offset 0x80 + c*8. The high bit is
 * the leftmost pixel. Printable glyphs sit past the 256 width bytes. */
static struct {
    int ready;
    uint8_t width[128];
    uint8_t row[128][8];
} font;

static const Card *card_at(const Film *film, double time)
{
    const Card *card = NULL;
    for (int i = 0; i < film->card_count; i++) {
        if (film->cards[i].time > time)
            break;
        card = &film->cards[i];
    }
    if (!card || !card->on)
        return NULL;
    if (!card->line[0][0] && !card->line[1][0])
        return NULL;
    return card;
}

static int string_px(const char *text)
{
    int width = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p < 128)
            width += font.width[*p];
    }
    return width;
}

static float *title_verts;
static int title_cap;

static int title_quad(int n, float x, float y, float w, float h,
                      float r, float g, float b)
{
    if (n + 6 > title_cap) {
        int next = title_cap ? title_cap * 2 : 1024;
        while (n + 6 > next)
            next *= 2;
        float *grown = realloc(title_verts, (size_t)next * 6 * sizeof(float));
        if (!grown)
            return n;
        title_verts = grown;
        title_cap = next;
    }
    return push_quad(title_verts, n, title_cap, x, y, w, h, r, g, b);
}

/* The largest 4:3 frame that fits the window, centered, in GL window
 * pixels. One unit is one pixel of the game's 320x200 screen. */
typedef struct {
    float ox, oy, sx, sy;
    int win_h;
    uint32_t *pixels; /* Optional 320x200 software surface for live overlays. */
} Frame43;

static Frame43 frame43(int win_w, int win_h)
{
    float unit = fminf(win_w / 4.f, win_h / 3.f);
    Frame43 f = {
        .ox = (win_w - unit * 4.f) * 0.5f,
        .oy = (win_h - unit * 3.f) * 0.5f,
        .sx = unit * 4.f / VGA_WIDTH,
        .sy = unit * 3.f / VGA_HEIGHT,
        .win_h = win_h,
    };
    return f;
}

/* (gx, gy) is the top left in game pixels, rows counted downward. */
static int vga_rect(int n, const Frame43 *f, float gx, float gy, float gw, float gh,
                    const float rgb[3])
{
    if (f->pixels) {
        uint32_t color = 0xff000000u | (uint32_t)lroundf(rgb[0] * 255) << 16 |
                         (uint32_t)lroundf(rgb[1] * 255) << 8 | (uint32_t)lroundf(rgb[2] * 255);
        for (int y = SDL_max(0, (int)gy); y < SDL_min(VGA_HEIGHT, (int)(gy + gh)); ++y)
            for (int x = SDL_max(0, (int)gx); x < SDL_min(VGA_WIDTH, (int)(gx + gw)); ++x)
                f->pixels[y * VGA_WIDTH + x] = color;
        return n;
    }
    float y = (float)f->win_h - f->oy - (gy + gh) * f->sy;
    return title_quad(n, f->ox + gx * f->sx, y, gw * f->sx, gh * f->sy,
                      rgb[0], rgb[1], rgb[2]);
}

/* 6511 centers each line in the clip rectangle. The intro sets that
 * rectangle to the full frame (0,0)–(319,199) on every view, which
 * puts the first line on row 85 and the second 20 rows lower. The
 * ink is palette 255 with the same glyph in color 0, one pixel to
 * the right, drawn first. */
static int blit_line(int n, int win_w, int win_h, int gx, int gy,
                     const char *text, float r, float g, float b)
{
    /* The game drew on a 4:3 screen, so a 320x200 pixel is 1.2 times
     * taller than wide. Lay the text out on the largest 4:3 frame that
     * fits the window instead of stretching it to the window's aspect. */
    Frame43 f = frame43(win_w, win_h);
    const float rgb[3] = {r, g, b};
    int pen = gx;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p >= 128)
            continue;
        int width = font.width[*p];
        for (int row = 0; row < 8; row++) {
            unsigned bits = font.row[*p][row];
            for (int col = 0; col < width && col < 8; col++) {
                if (!(bits & (0x80 >> col)))
                    continue;
                n = vga_rect(n, &f, (float)(pen + col), (float)(gy + row), 1, 1, rgb);
            }
        }
        pen += width;
    }
    return n;
}

static int build_title(const Film *film, double time, int win_w, int win_h)
{
    const Card *card = card_at(film, time);
    if (!card || !font.ready)
        return 0;
    int n = 0;
    int y = (VGA_HEIGHT - 1 - TITLE_CENTERING_HEIGHT) / 2;
    for (int pass = 0; pass < 2; pass++) {
        float r = pass ? 1.f : 0.f;
        float g = r, b = r;
        int shift = pass ? 0 : 1;
        for (int line = 0; line < 2; line++) {
            if (!card->line[line][0])
                continue;
            int x = (VGA_WIDTH - 1 - string_px(card->line[line])) / 2 + shift;
            n = blit_line(n, win_w, win_h, x, y + line * TITLE_LINE_STEP,
                          card->line[line], r, g, b);
        }
    }
    return n;
}

static int push_text(float *verts, int n, int cap, float x, float y, const char *text)
{
    for (const char *p = text; *p; p++) {
        for (int row = 0; row < 7; row++) {
            int bits = glyph_row(*p, row);
            for (int col = 0; col < 5; col++) {
                if (bits & (0x10 >> col))
                    n = push_quad(verts, n, cap,
                                  x + col * 2.f, y + (6 - row) * 2.f, 2.f, 2.f,
                                  1.f, 1.f, 1.f);
            }
        }
        x += 12.f;
    }
    return n;
}

static int glyph_bit(unsigned char c, int col, int row)
{
    if (c >= 128 || row < 0 || row > 7 || col < 0 || col > 7)
        return 0;
    return (font.row[c][row] & (0x80 >> col)) != 0;
}

/* The game's dialogs draw lettering in three shades. A pixel with no
 * ink above it is dark, the rest of the stroke is mid, and the pixel
 * under a stroke is light, so text looks pressed into the panel.
 * Without light, the text is flat in dark. */
static int vga_text(int n, const Frame43 *f, int gx, int gy, const char *text,
                    const float dark[3], const float mid[3], const float light[3])
{
    int pen = gx;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p >= 128)
            continue;
        int width = font.width[*p];
        if (width > 8)
            width = 8;
        for (int row = 0; row <= 8; row++) {
            for (int col = 0; col < width; col++) {
                int ink = glyph_bit(*p, col, row);
                int above = glyph_bit(*p, col, row - 1);
                const float *rgb = NULL;
                if (ink)
                    rgb = light && above ? mid : dark;
                else if (above && light)
                    rgb = light;
                if (rgb)
                    n = vga_rect(n, f, (float)(pen + col), (float)(gy + row), 1, 1, rgb);
            }
        }
        pen += width;
    }
    return n;
}

/* Colors from the game's PREFERENCES dialog. */
static const float ui_black[3] = {0.f, 0.f, 0.f};
static const float ui_white[3] = {243 / 255.f, 243 / 255.f, 243 / 255.f};
static const float ui_panel[3] = {130 / 255.f, 113 / 255.f, 113 / 255.f};
static const float ui_panel_light[3] = {162 / 255.f, 113 / 255.f, 130 / 255.f};
static const float ui_panel_dark[3] = {113 / 255.f, 81 / 255.f, 97 / 255.f};
static const float ui_title_ink[3] = {48 / 255.f, 32 / 255.f, 48 / 255.f};
static const float ui_face[3] = {97 / 255.f, 113 / 255.f, 162 / 255.f};
static const float ui_face_light[3] = {130 / 255.f, 162 / 255.f, 195 / 255.f};
static const float ui_face_dark[3] = {65 / 255.f, 97 / 255.f, 146 / 255.f};
static const float ui_face_ink[3] = {32 / 255.f, 32 / 255.f, 81 / 255.f};

/* A menu is a column of rows in a game style dialog: option rows with
 * a label and a button per choice, action and submenu rows with one
 * wide button, and the OK button last. A submenu takes the place of
 * its parent, and its OK, Back, Escape, or right click returns there.
 * The 200 pixel screen has room for MENU_MAX_ROWS rows. */
enum {
    MENU_MAX_ROWS = 8,
    MENU_MAX_CHOICES = 3,
    MENU_X = 64,
    MENU_W = 192,
    MENU_ROW_STEP = 18,
    MENU_BUTTON_W = 39,
    MENU_BUTTON_H = 14,
    MENU_ACTION_W = 128,
    MENU_ACTION_X = MENU_X + (MENU_W - MENU_ACTION_W) / 2,
    MENU_OK_W = 56,
    MENU_OK_X = MENU_X + (MENU_W - MENU_OK_W) / 2,
    MENU_STICK_PRESS = 20000,
    MENU_STICK_RELEASE = 12000,
};

typedef struct Menu Menu;

typedef struct {
    const char *label;
    /* An option row has choices and a value. An action row has
     * neither, and choosing it closes the menu with its action. A
     * submenu row opens sub. */
    int choices;
    const char *choice[MENU_MAX_CHOICES];
    int *value;
    /* A stepper keeps the middle button selected. It resets on activation. */
    void (*step)(void *context, int direction);
    void *context;
    int action;
    Menu *sub;
} MenuRow;

struct Menu {
    const char *title;
    int open;
    int focus;
    int stick_x, stick_y;
    int rows;
    MenuRow row[MENU_MAX_ROWS];
    /* The action of the row that closed the menu, else 0. Set on the
     * top menu, whichever submenu the row is in. */
    int action;
    /* The submenu shown in place of this one, else NULL, and the menu
     * this one is a submenu of. */
    Menu *child;
    Menu *parent;
};

static MenuRow *menu_row(Menu *menu)
{
    if (menu->rows >= MENU_MAX_ROWS) {
        fprintf(stderr, "stunt-film: menu %s has more than %d rows\n", menu->title,
                MENU_MAX_ROWS);
        abort();
    }
    return &menu->row[menu->rows++];
}

static void menu_option(Menu *menu, const char *label, int *value, const char *off,
                        const char *on)
{
    *menu_row(menu) = (MenuRow){.label = label, .choices = 2, .choice = {off, on}, .value = value};
}

static void menu_action(Menu *menu, const char *label, int action)
{
    *menu_row(menu) = (MenuRow){.label = label, .action = action};
}

static void menu_submenu(Menu *menu, const char *label, Menu *sub)
{
    sub->parent = menu;
    *menu_row(menu) = (MenuRow){.label = label, .sub = sub};
}

/* The menu on screen: the deepest open submenu. */
static Menu *menu_shown(Menu *menu)
{
    while (menu->child)
        menu = menu->child;
    return menu;
}

static Menu *menu_root(Menu *menu)
{
    while (menu->parent)
        menu = menu->parent;
    return menu;
}

/* Closes the whole menu from any of its submenus. */
static void menu_close_all(Menu *menu)
{
    Menu *root = menu_root(menu);
    for (Menu *m = root; m; m = m->child)
        m->open = 0;
    for (Menu *m = root, *next; m; m = next) {
        next = m->child;
        m->child = NULL;
    }
}

/* Leaves a submenu for its parent, or closes the top menu. */
static void menu_back(Menu *menu)
{
    if (!menu->parent) {
        menu_close_all(menu);
        return;
    }
    menu->open = 0;
    menu->parent->child = NULL;
}

/* The rows and the OK button, top to bottom, in game pixels. */
static int menu_h(const Menu *menu)
{
    return 22 + menu->rows * MENU_ROW_STEP + 30;
}

static int menu_y(const Menu *menu)
{
    return (VGA_HEIGHT - menu_h(menu)) / 2;
}

static int menu_row_y(const Menu *menu, int row)
{
    return menu_y(menu) + 22 + row * MENU_ROW_STEP;
}

static int menu_ok_y(const Menu *menu)
{
    return menu_y(menu) + menu_h(menu) - 24;
}

static int menu_buttons_x(const MenuRow *row)
{
    return MENU_X + MENU_W - 8 - row->choices * (MENU_BUTTON_W + 1);
}

static void menu_set(Menu *menu, int row, int choice)
{
    if (row < 0 || row >= menu->rows || !menu->row[row].choices)
        return;
    if (choice < 0)
        choice = 0;
    if (choice >= menu->row[row].choices)
        choice = menu->row[row].choices - 1;
    MenuRow *option = &menu->row[row];
    if (option->step)
        option->step(option->context, choice - 1);
    else
        *option->value = choice;
}

/* A raised button has a light top and left edge and a dark bottom and
 * right edge. A pressed one is flat and sits a pixel lower and to the
 * right, which leaves the black backing showing above and left of it. */
static int vga_button(int n, const Frame43 *f, int x, int y, int w, int h,
                      const char *text, int pressed)
{
    if (pressed) {
        n = vga_rect(n, f, (float)x + 1, (float)y + 1, (float)w - 1, (float)h - 1, ui_face);
    } else {
        n = vga_rect(n, f, (float)x, (float)y, (float)w, (float)h, ui_face_dark);
        n = vga_rect(n, f, (float)x, (float)y, (float)w - 1, (float)h - 1, ui_face_light);
        n = vga_rect(n, f, (float)x + 1, (float)y + 1, (float)w - 2, (float)h - 2, ui_face);
    }
    int tx = x + (w - string_px(text)) / 2 + pressed;
    int ty = y + (h - 9) / 2 + 1 + pressed;
    return vga_text(n, f, tx, ty, text, ui_face_ink, ui_face_dark, ui_face_light);
}

/* A button in a black frame, which turns white around the focus. */
static int vga_framed_button(int n, const Frame43 *f, int x, int y, int w, const char *text,
                             int focus)
{
    n = vga_rect(n, f, (float)x - 2, (float)y - 2, (float)w + 4, MENU_BUTTON_H + 4,
                 focus ? ui_white : ui_black);
    n = vga_rect(n, f, (float)x - 1, (float)y - 1, (float)w + 2, MENU_BUTTON_H + 2, ui_black);
    return vga_button(n, f, x, y, w, MENU_BUTTON_H, text, 0);
}

/* The raised panel with its title, as in the PREFERENCES dialog. */
static int vga_panel(int n, const Frame43 *f, int x, int y, int w, int h, const char *title)
{
    n = vga_rect(n, f, (float)x - 1, (float)y - 1, (float)w + 2, (float)h + 2, ui_black);
    n = vga_rect(n, f, (float)x, (float)y, (float)w, (float)h, ui_panel_dark);
    n = vga_rect(n, f, (float)x, (float)y, (float)w - 1, (float)h - 1, ui_panel_light);
    n = vga_rect(n, f, (float)x + 1, (float)y + 1, (float)w - 2, (float)h - 2, ui_panel);
    return vga_text(n, f, x + (w - string_px(title)) / 2, y + 5, title,
                    ui_title_ink, ui_panel_dark, ui_panel_light);
}

static int paint_menu(Menu *top, Frame43 f)
{
    if (!top->open)
        return 0;
    const Menu *menu = menu_shown(top);
    int n = vga_panel(0, &f, MENU_X, menu_y(menu), MENU_W, menu_h(menu), menu->title);
    for (int r = 0; r < menu->rows; r++) {
        const MenuRow *row = &menu->row[r];
        int y = menu_row_y(menu, r);
        int focus = menu->focus == r;
        if (!row->choices) {
            n = vga_framed_button(n, &f, MENU_ACTION_X, y, MENU_ACTION_W, row->label, focus);
            continue;
        }
        if (focus)
            n = vga_text(n, &f, MENU_X + 9, y + 4, row->label, ui_black, ui_black, NULL);
        n = vga_text(n, &f, MENU_X + 8, y + 3, row->label,
                     focus ? ui_white : ui_black, focus ? ui_white : ui_black, NULL);
        int bx = menu_buttons_x(row);
        n = vga_rect(n, &f, bx - 2, y - 2, row->choices * (MENU_BUTTON_W + 1) + 3,
                     MENU_BUTTON_H + 4, focus ? ui_white : ui_black);
        n = vga_rect(n, &f, bx - 1, y - 1, row->choices * (MENU_BUTTON_W + 1) + 1,
                     MENU_BUTTON_H + 2, ui_black);
        for (int c = 0; c < row->choices; c++)
            n = vga_button(n, &f, bx + c * (MENU_BUTTON_W + 1), y, MENU_BUTTON_W,
                           MENU_BUTTON_H, row->choice[c], *row->value == c);
    }
    return vga_framed_button(n, &f, MENU_OK_X, menu_ok_y(menu), MENU_OK_W,
                             menu->parent ? "Back" : "OK", menu->focus == menu->rows);
}

static int build_menu(Menu *top, int win_w, int win_h)
{
    return paint_menu(top, frame43(win_w, win_h));
}

/* The row and choice under a point in game pixels. Choice -1 is an
 * option row's label, choice 0 an action row's button, and row
 * menu->rows the OK button. Returns 0 off any. */
static int menu_hit(const Menu *menu, float gx, float gy, int *row, int *choice)
{
    for (int r = 0; r < menu->rows; r++) {
        const MenuRow *mr = &menu->row[r];
        float y = (float)menu_row_y(menu, r);
        if (gy < y - 1 || gy >= y + MENU_BUTTON_H + 1 || gx < MENU_X || gx >= MENU_X + MENU_W)
            continue;
        *row = r;
        *choice = -1;
        if (!mr->choices) {
            if (gx >= MENU_ACTION_X && gx < MENU_ACTION_X + MENU_ACTION_W)
                *choice = 0;
            return 1;
        }
        for (int c = 0; c < mr->choices; c++) {
            float x = (float)(menu_buttons_x(mr) + c * (MENU_BUTTON_W + 1));
            if (gx >= x && gx < x + MENU_BUTTON_W + 1)
                *choice = c;
        }
        return 1;
    }
    float oy = (float)menu_ok_y(menu);
    if (gx >= MENU_OK_X && gx < MENU_OK_X + MENU_OK_W && gy >= oy && gy < oy + MENU_BUTTON_H) {
        *row = menu->rows;
        *choice = -1;
        return 1;
    }
    return 0;
}

/* A window point in game pixels on the 4:3 frame. */
static void menu_mouse(SDL_Window *window, float x, float y, float *gx, float *gy)
{
    int ww = 1, wh = 1, pw = 1, ph = 1;
    SDL_GetWindowSize(window, &ww, &wh);
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    Frame43 f = frame43(pw, ph);
    float px = ww ? x * (float)pw / (float)ww : 0;
    float py = wh ? y * (float)ph / (float)wh : 0;
    *gx = (px - f.ox) / f.sx;
    *gy = (py - f.oy) / f.sy;
}

static void menu_move(Menu *menu, int dx, int dy)
{
    if (dy)
        menu->focus = (menu->focus + dy + menu->rows + 1) % (menu->rows + 1);
    if (dx && menu->focus < menu->rows && menu->row[menu->focus].choices)
        menu_set(menu, menu->focus, *menu->row[menu->focus].value + dx);
}

/* Enter, Space, A, and a click on OK close the menu, or go back from
 * a submenu. An action row closes it with its action, and a submenu
 * row opens its submenu. On an option row they step to the next
 * choice. */
static void menu_activate(Menu *menu)
{
    if (menu->focus >= menu->rows) {
        menu_back(menu);
        return;
    }
    const MenuRow *row = &menu->row[menu->focus];
    if (row->sub) {
        menu->child = row->sub;
        row->sub->open = 1;
        row->sub->focus = 0;
        row->sub->child = NULL;
        return;
    }
    if (!row->choices) {
        menu_root(menu)->action = row->action;
        menu_close_all(menu);
        return;
    }
    menu_set(menu, menu->focus, row->step ? 1 : (*row->value + 1) % row->choices);
}

/* A stick tilt moves once and again only after it returns near center. */
static int stick_step(int *latched, int value)
{
    int dir = value > MENU_STICK_PRESS ? 1 : value < -MENU_STICK_PRESS ? -1 : 0;
    if (abs(value) < MENU_STICK_RELEASE) {
        *latched = 0;
        return 0;
    }
    if (!dir || dir == *latched)
        return 0;
    *latched = dir;
    return dir;
}

/* Handles an event while the menu is open. Escape, B, and a right
 * click go back one level, and M and Start close the whole menu. */
static void menu_event(Menu *top, SDL_Window *window, const SDL_Event *event)
{
    Menu *menu = menu_shown(top);
    if (event->type == SDL_EVENT_KEY_DOWN) {
        switch (event->key.key) {
        case SDLK_ESCAPE:
            if (!event->key.repeat)
                menu_back(menu);
            break;
        case SDLK_M:
        case SDLK_F12:
            if (!event->key.repeat)
                menu_close_all(menu);
            break;
        case SDLK_UP:
        case SDLK_W:
            menu_move(menu, 0, -1);
            break;
        case SDLK_DOWN:
        case SDLK_S:
            menu_move(menu, 0, 1);
            break;
        case SDLK_LEFT:
        case SDLK_A:
            menu_move(menu, -1, 0);
            break;
        case SDLK_RIGHT:
        case SDLK_D:
            menu_move(menu, 1, 0);
            break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE:
            if (!event->key.repeat)
                menu_activate(menu);
            break;
        default:
            break;
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        switch (event->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_START:
            menu_close_all(menu);
            break;
        case SDL_GAMEPAD_BUTTON_EAST:
            menu_back(menu);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_UP:
            menu_move(menu, 0, -1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
            menu_move(menu, 0, 1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
            menu_move(menu, -1, 0);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
            menu_move(menu, 1, 0);
            break;
        case SDL_GAMEPAD_BUTTON_SOUTH:
            menu_activate(menu);
            break;
        default:
            break;
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX)
            menu_move(menu, stick_step(&top->stick_x, event->gaxis.value), 0);
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY)
            menu_move(menu, 0, stick_step(&top->stick_y, event->gaxis.value));
    } else if (event->type == SDL_EVENT_MOUSE_MOTION) {
        float gx, gy;
        int row, choice;
        menu_mouse(window, event->motion.x, event->motion.y, &gx, &gy);
        if (menu_hit(menu, gx, gy, &row, &choice))
            menu->focus = row;
    } else if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (event->button.button == SDL_BUTTON_RIGHT) {
            menu_back(menu);
            return;
        }
        if (event->button.button != SDL_BUTTON_LEFT)
            return;
        float gx, gy;
        int row, choice;
        menu_mouse(window, event->button.x, event->button.y, &gx, &gy);
        if (!menu_hit(menu, gx, gy, &row, &choice))
            return;
        menu->focus = row;
        if (row == menu->rows)
            menu_back(menu);
        else if (!menu->row[row].choices && choice == 0)
            menu_activate(menu);
        else if (choice >= 0)
            menu_set(menu, row, choice);
    }
}

/* The file browser lists folders and the .FLM and .TKE files in one
 * folder, below shortcuts to the game's VAULT and the saved takes. In
 * the web player it lists the titles of the page's collection. */
enum {
    BROWSE_PLACE,
    BROWSE_PARENT,
    BROWSE_DIR,
    BROWSE_FILE,
};

enum {
    BROWSE_X = 24,
    BROWSE_W = 272,
    BROWSE_ROWS = 12,
    BROWSE_ROW_H = 10,
    BROWSE_H = 172,
    BROWSE_Y = (VGA_HEIGHT - BROWSE_H) / 2,
    BROWSE_DIR_Y = BROWSE_Y + 17,
    BROWSE_LIST_X = BROWSE_X + 8,
    BROWSE_LIST_Y = BROWSE_Y + 29,
    BROWSE_LIST_W = BROWSE_W - 16,
    BROWSE_LIST_H = BROWSE_ROWS * BROWSE_ROW_H + 2,
    BROWSE_SCROLL_W = 9,
    BROWSE_CANCEL_W = 56,
    BROWSE_CANCEL_X = BROWSE_X + BROWSE_W - 8 - BROWSE_CANCEL_W,
    BROWSE_CANCEL_Y = BROWSE_Y + BROWSE_H - 21,
};

typedef struct {
    int kind;
    char name[NAME_MAX + 2];
    char *path;
    /* The web player knows a film's length, director and year. */
    char length[12];
    char detail[96];
} BrowseEntry;

typedef struct {
    int open;
    char dir[PATH_MAX];
    BrowseEntry *entries;
    int count, cap;
    int focus, top;
    int stick_y;
    char status[80];
    /* The file picked, for the caller to load, and its listed name. */
    char chosen[PATH_MAX];
    char picked[64];
} Browser;

/* The game tree the world came from, and the folder of the game's own
 * saved takes. */
static char *game_root;

static void saved_vault(char *out, size_t size)
{
    const char *state = user_dir(USER_STATE);
    snprintf(out, size, "%s%s", state ? state : "", state ? "/VAULT" : "");
}

static int is_dir(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static int is_film_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ".FLM") == 0 || strcasecmp(dot, ".TKE") == 0);
}

static void browse_free(Browser *b)
{
    for (int i = 0; i < b->count; i++)
        free(b->entries[i].path);
    free(b->entries);
    b->entries = NULL;
    b->count = b->cap = 0;
}

static void browse_add(Browser *b, int kind, const char *name, const char *path)
{
    if (b->count >= b->cap) {
        int next = b->cap ? b->cap * 2 : 64;
        BrowseEntry *grown = realloc(b->entries, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        b->entries = grown;
        b->cap = next;
    }
    BrowseEntry *e = &b->entries[b->count++];
    *e = (BrowseEntry){.kind = kind};
    snprintf(e->name, sizeof e->name, "%s", name);
    e->path = path ? strdup(path) : NULL;
}

static int browse_order(const void *pa, const void *pb)
{
    const BrowseEntry *a = pa, *b = pb;
    if (a->kind != b->kind)
        return a->kind - b->kind;
    if (a->kind < BROWSE_DIR)
        return 0;
    return strcasecmp(a->name, b->name);
}

/* Scrolls to a first row and keeps the focus in sight. */
static void browse_view(Browser *b, int top)
{
    int max_top = b->count > BROWSE_ROWS ? b->count - BROWSE_ROWS : 0;
    b->top = top < 0 ? 0 : top > max_top ? max_top : top;
    if (b->focus < b->top)
        b->focus = b->top;
    if (b->focus >= b->top + BROWSE_ROWS)
        b->focus = b->top + BROWSE_ROWS - 1;
}

static void browse_scroll(Browser *b)
{
    if (b->focus < 0)
        b->focus = 0;
    if (b->focus >= b->count)
        b->focus = b->count ? b->count - 1 : 0;
    if (b->focus < b->top)
        b->top = b->focus;
    if (b->focus >= b->top + BROWSE_ROWS)
        b->top = b->focus - BROWSE_ROWS + 1;
    int max_top = b->count > BROWSE_ROWS ? b->count - BROWSE_ROWS : 0;
    if (b->top > max_top)
        b->top = max_top;
    if (b->top < 0)
        b->top = 0;
}

/* Lists dir, or leaves the old listing and returns 0 if it cannot be
 * read. focus_name, if listed, takes the focus. */
static int browse_read(Browser *b, const char *dir, const char *focus_name)
{
    char real[PATH_MAX];
    if (!realpath(dir, real))
        return 0;
    DIR *d = opendir(real);
    if (!d)
        return 0;
    browse_free(b);
    snprintf(b->dir, sizeof b->dir, "%s", real);
    char place[PATH_MAX];
    if (game_root) {
        snprintf(place, sizeof place, "%s/VAULT", game_root);
        if (is_dir(place))
            browse_add(b, BROWSE_PLACE, "[Game vault]", place);
    }
    saved_vault(place, sizeof place);
    if (place[0] && is_dir(place))
        browse_add(b, BROWSE_PLACE, "[Saved takes]", place);
    if (strcmp(real, "/") != 0)
        browse_add(b, BROWSE_PARENT, "..", NULL);
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (ent->d_name[0] == '.')
            continue;
        char path[PATH_MAX + NAME_MAX + 2];
        snprintf(path, sizeof path, "%s/%s", real, ent->d_name);
        struct stat info;
        if (stat(path, &info))
            continue;
        if (S_ISDIR(info.st_mode))
            browse_add(b, BROWSE_DIR, ent->d_name, NULL);
        else if (S_ISREG(info.st_mode) && is_film_name(ent->d_name))
            browse_add(b, BROWSE_FILE, ent->d_name, NULL);
    }
    closedir(d);
    qsort(b->entries, (size_t)b->count, sizeof *b->entries, browse_order);
    b->focus = 0;
    for (int i = 0; i < b->count; i++)
        if (b->entries[i].kind == BROWSE_FILE || b->entries[i].kind == BROWSE_DIR) {
            b->focus = i;
            break;
        }
    for (int i = 0; focus_name && i < b->count; i++)
        if (b->entries[i].kind >= BROWSE_DIR && strcmp(b->entries[i].name, focus_name) == 0)
            b->focus = i;
    b->top = 0;
    browse_scroll(b);
    b->status[0] = 0;
    return 1;
}

#ifdef __EMSCRIPTEN__
/* The page owns the collection. Only the selected film is mounted, so
 * the list is a copy of the page's, and a pick is a request that
 * browse_take polls while the current film stays on the screen. */
EM_JS_DEPS(film_list, "$stringToUTF8");
EM_JS(int, list_films, (int *current), {
    window.films = parent.filmList();
    window.filmRequest = null;
    HEAP32[current >> 2] = window.films.findIndex(film => film.current);
    return window.films.length;
});
EM_JS(void, list_film, (int i, char *name, int name_size, char *length, int length_size,
                        char *detail, int detail_size), {
    const film = window.films[i];
    stringToUTF8(film.title, name, name_size);
    stringToUTF8(film.length, length, length_size);
    stringToUTF8(film.detail, detail, detail_size);
});
EM_JS(void, request_film, (int i), {
    const request = window.filmRequest = {};
    parent.loadFilm(window.films[i].key).then(
        film => { request.film = film; },
        error => { request.error = error.message; });
});
/* Returns 1 with the path of the film, now mounted, -1 with the reason
 * in text, or 0 while there is nothing new. */
EM_JS(int, poll_film, (char *text, int size), {
    const request = window.filmRequest;
    if (!request || !(request.film || request.error)) return 0;
    window.filmRequest = null;
    window.opened = request.film;
    stringToUTF8(request.film ? mountFilm(request.film) : request.error, text, size);
    return request.film ? 1 : -1;
});
EM_JS(void, show_film, (), { parent.showFilm(window.opened); });
/* Tells the page the time in the film. Returns the time that the page
 * wants instead, or -1. Both are in seconds. */
EM_JS(double, film_clock, (double seconds), {
    const seek = window.filmSeek;
    window.filmTime = seconds;
    window.filmSeek = undefined;
    return seek === undefined ? -1 : seek;
});
#endif

/* Opens on the folder of the current film, else the game's VAULT,
 * else the saved takes, else the working directory. A second open
 * keeps the folder of the first. */
static void browse_open(Browser *b, SDL_Window *window, const char *film_path)
{
    b->open = 1;
    b->stick_y = 0;
    b->chosen[0] = 0;
    SDL_SetWindowRelativeMouseMode(window, false);
#ifdef __EMSCRIPTEN__
    (void)film_path;
    browse_free(b);
    int count = list_films(&b->focus);
    for (int i = 0; i < count; i++) {
        browse_add(b, BROWSE_FILE, "", NULL);
        if (b->count <= i)
            break;
        BrowseEntry *e = &b->entries[i];
        list_film(i, e->name, sizeof e->name, e->length, sizeof e->length, e->detail,
                  sizeof e->detail);
    }
    b->top = b->focus - BROWSE_ROWS / 2;
    browse_scroll(b);
    b->status[0] = 0;
#else
    if (b->dir[0] && browse_read(b, b->dir, NULL))
        return;
    char dir[PATH_MAX];
    if (film_path) {
        snprintf(dir, sizeof dir, "%s", film_path);
        char *slash = strrchr(dir, '/');
        if (slash)
            *slash = 0;
        else
            snprintf(dir, sizeof dir, ".");
        const char *base = strrchr(film_path, '/');
        if (browse_read(b, dir, base ? base + 1 : film_path))
            return;
    }
    if (game_root) {
        snprintf(dir, sizeof dir, "%s/VAULT", game_root);
        if (browse_read(b, dir, NULL))
            return;
    }
    saved_vault(dir, sizeof dir);
    if (dir[0] && browse_read(b, dir, NULL))
        return;
    browse_read(b, ".", NULL);
#endif
}

static void browse_parent(Browser *b)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", b->dir);
    char *slash = strrchr(dir, '/');
    if (!slash)
        return;
    char name[NAME_MAX + 1];
    snprintf(name, sizeof name, "%s", slash + 1);
    if (slash == dir)
        slash[1] = 0;
    else
        *slash = 0;
    browse_read(b, dir, name);
}

/* Enters a folder, or picks a file into b->chosen. */
static void browse_activate(Browser *b)
{
    if (b->focus < 0 || b->focus >= b->count)
        return;
    const BrowseEntry *e = &b->entries[b->focus];
    char path[PATH_MAX + NAME_MAX + 2];
    switch (e->kind) {
    case BROWSE_PLACE:
        snprintf(path, sizeof path, "%s", e->path);
        browse_read(b, path, NULL);
        break;
    case BROWSE_PARENT:
        browse_parent(b);
        break;
    case BROWSE_DIR:
        snprintf(path, sizeof path, "%s/%s", strcmp(b->dir, "/") ? b->dir : "", e->name);
        if (!browse_read(b, path, NULL))
            snprintf(b->status, sizeof b->status, "Cannot open %.60s", e->name);
        break;
    default:
        snprintf(b->picked, sizeof b->picked, "%.63s", e->name);
#ifdef __EMSCRIPTEN__
        snprintf(b->status, sizeof b->status, "Loading %s...", b->picked);
        request_film(b->focus);
#else
        snprintf(b->chosen, sizeof b->chosen, "%s/%s", strcmp(b->dir, "/") ? b->dir : "",
                 e->name);
#endif
        break;
    }
}

/* text, shortened from the left with "..." until it is at most
 * width game pixels wide. */
static void fit_left(char *out, size_t size, const char *text, int width)
{
    snprintf(out, size, "%s", text);
    if (string_px(out) <= width)
        return;
    for (const char *p = text; *p; p++) {
        snprintf(out, size, "...%s", p);
        if (string_px(out) <= width)
            return;
    }
}

static void fit_right(char *out, size_t size, const char *text, int width)
{
    snprintf(out, size, "%s", text);
    size_t len = strlen(out);
    while (len && string_px(out) > width) {
        out[--len] = 0;
        if (len >= 3)
            memcpy(out + len - 3, "...", 3);
    }
}

static int build_browser(const Browser *b, int win_w, int win_h)
{
    if (!b->open)
        return 0;
    Frame43 f = frame43(win_w, win_h);
    int n = vga_panel(0, &f, BROWSE_X, BROWSE_Y, BROWSE_W, BROWSE_H, "OPEN FILM");
    char text[PATH_MAX];
    if (b->focus < b->count && b->entries[b->focus].detail[0])
        fit_right(text, sizeof text, b->entries[b->focus].detail, BROWSE_W - 16);
    else
        fit_left(text, sizeof text, b->dir, BROWSE_W - 16);
    n = vga_text(n, &f, BROWSE_X + 8, BROWSE_DIR_Y, text, ui_title_ink, ui_title_ink, NULL);
    /* The list sits in a sunken black well. */
    n = vga_rect(n, &f, BROWSE_LIST_X - 1, BROWSE_LIST_Y - 1, BROWSE_LIST_W + 2,
                 BROWSE_LIST_H + 2, ui_panel_dark);
    n = vga_rect(n, &f, BROWSE_LIST_X, BROWSE_LIST_Y, BROWSE_LIST_W + 1, BROWSE_LIST_H + 1,
                 ui_panel_light);
    n = vga_rect(n, &f, BROWSE_LIST_X, BROWSE_LIST_Y, BROWSE_LIST_W, BROWSE_LIST_H, ui_black);
    int scroll = b->count > BROWSE_ROWS;
    int row_w = BROWSE_LIST_W - (scroll ? BROWSE_SCROLL_W : 0);
    for (int r = 0; r < BROWSE_ROWS && b->top + r < b->count; r++) {
        int i = b->top + r;
        const BrowseEntry *e = &b->entries[i];
        int y = BROWSE_LIST_Y + 1 + r * BROWSE_ROW_H;
        int focus = i == b->focus;
        if (focus)
            n = vga_rect(n, &f, BROWSE_LIST_X + 1, y, row_w - 2, BROWSE_ROW_H, ui_face);
        char name[NAME_MAX + 2];
        snprintf(name, sizeof name, "%s%s", e->name, e->kind == BROWSE_DIR ? "/" : "");
        int length_w = e->length[0] ? string_px(e->length) + 6 : 0;
        fit_right(text, sizeof text, name, row_w - 8 - length_w);
        const float *ink = focus ? ui_white
                           : e->kind == BROWSE_FILE ? ui_white
                           : e->kind == BROWSE_PLACE ? ui_face_light
                                                     : ui_panel_light;
        n = vga_text(n, &f, BROWSE_LIST_X + 4, y + 1, text, ink, ink, NULL);
        if (length_w)
            n = vga_text(n, &f, BROWSE_LIST_X + row_w + 2 - length_w, y + 1, e->length,
                         focus ? ui_white : ui_face_light, focus ? ui_white : ui_face_light,
                         NULL);
    }
    if (scroll) {
        float track = (float)BROWSE_LIST_H - 4;
        float thumb = track * BROWSE_ROWS / (float)b->count;
        float at = track * (float)b->top / (float)b->count;
        n = vga_rect(n, &f, BROWSE_LIST_X + BROWSE_LIST_W - BROWSE_SCROLL_W + 1,
                     (float)BROWSE_LIST_Y + 2 + at, BROWSE_SCROLL_W - 3,
                     thumb, ui_face_light);
    }
    if (!b->count)
        n = vga_text(n, &f, BROWSE_LIST_X + 4, BROWSE_LIST_Y + 2, "(empty)", ui_panel_light,
                     ui_panel_light, NULL);
    const char *hint = b->status[0] ? b->status : "Enter or A opens, B cancels";
    fit_right(text, sizeof text, hint, BROWSE_CANCEL_X - BROWSE_X - 12);
    n = vga_text(n, &f, BROWSE_X + 8, BROWSE_CANCEL_Y + 3, text,
                 b->status[0] ? ui_white : ui_title_ink, b->status[0] ? ui_white : ui_title_ink,
                 NULL);
    return vga_framed_button(n, &f, BROWSE_CANCEL_X, BROWSE_CANCEL_Y, BROWSE_CANCEL_W, "Cancel",
                             0);
}

/* The entry under a point, -2 for Cancel, -3 for the scroll bar, or -1
 * for none. */
static int browse_hit(const Browser *b, float gx, float gy)
{
    if (gx >= BROWSE_CANCEL_X && gx < BROWSE_CANCEL_X + BROWSE_CANCEL_W &&
        gy >= BROWSE_CANCEL_Y && gy < BROWSE_CANCEL_Y + MENU_BUTTON_H)
        return -2;
    if (gx < BROWSE_LIST_X || gx >= BROWSE_LIST_X + BROWSE_LIST_W || gy < BROWSE_LIST_Y + 1)
        return -1;
    if (b->count > BROWSE_ROWS && gx >= BROWSE_LIST_X + BROWSE_LIST_W - BROWSE_SCROLL_W)
        return gy < BROWSE_LIST_Y + BROWSE_LIST_H ? -3 : -1;
    int r = (int)((gy - BROWSE_LIST_Y - 1) / BROWSE_ROW_H);
    if (r < 0 || r >= BROWSE_ROWS || b->top + r >= b->count)
        return -1;
    return b->top + r;
}

static void browse_move(Browser *b, int dy)
{
    if (!b->count)
        return;
    b->focus += dy;
    if (b->focus < 0)
        b->focus = 0;
    if (b->focus >= b->count)
        b->focus = b->count - 1;
    browse_scroll(b);
}

/* Centers the scroll bar's thumb on a point. */
static void browse_drag(Browser *b, float gy)
{
    float at = (gy - BROWSE_LIST_Y - 2) / (BROWSE_LIST_H - 4);
    browse_view(b, (int)lroundf(at * (float)b->count - BROWSE_ROWS / 2.f));
}

/* Handles an event while the browser is open. */
static void browse_event(Browser *b, SDL_Window *window, const SDL_Event *event)
{
    if (event->type == SDL_EVENT_KEY_DOWN) {
        switch (event->key.key) {
        case SDLK_ESCAPE:
        case SDLK_O:
            if (!event->key.repeat)
                b->open = 0;
            break;
        case SDLK_UP:
        case SDLK_W:
            browse_move(b, -1);
            break;
        case SDLK_DOWN:
        case SDLK_S:
            browse_move(b, 1);
            break;
        case SDLK_PAGEUP:
            browse_move(b, -(BROWSE_ROWS - 1));
            break;
        case SDLK_PAGEDOWN:
            browse_move(b, BROWSE_ROWS - 1);
            break;
        case SDLK_HOME:
            browse_move(b, -b->count);
            break;
        case SDLK_END:
            browse_move(b, b->count);
            break;
        case SDLK_BACKSPACE:
        case SDLK_LEFT:
            browse_parent(b);
            break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE:
        case SDLK_RIGHT:
            if (!event->key.repeat)
                browse_activate(b);
            break;
        default:
            break;
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        switch (event->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_START:
        case SDL_GAMEPAD_BUTTON_EAST:
            b->open = 0;
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_UP:
            browse_move(b, -1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
            browse_move(b, 1);
            break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
            browse_move(b, -(BROWSE_ROWS - 1));
            break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
            browse_move(b, BROWSE_ROWS - 1);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
        case SDL_GAMEPAD_BUTTON_WEST:
            browse_parent(b);
            break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
        case SDL_GAMEPAD_BUTTON_SOUTH:
            browse_activate(b);
            break;
        default:
            break;
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY)
            browse_move(b, stick_step(&b->stick_y, event->gaxis.value));
    } else if (event->type == SDL_EVENT_MOUSE_WHEEL) {
        browse_view(b, b->top - (int)event->wheel.y * 3);
    } else if (event->type == SDL_EVENT_MOUSE_MOTION) {
        float gx, gy;
        menu_mouse(window, event->motion.x, event->motion.y, &gx, &gy);
        int i = browse_hit(b, gx, gy);
        if (i >= 0)
            b->focus = i;
        else if (i == -3 && (event->motion.state & SDL_BUTTON_LMASK))
            browse_drag(b, gy);
    } else if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (event->button.button == SDL_BUTTON_RIGHT) {
            b->open = 0;
            return;
        }
        if (event->button.button != SDL_BUTTON_LEFT)
            return;
        float gx, gy;
        menu_mouse(window, event->button.x, event->button.y, &gx, &gy);
        int i = browse_hit(b, gx, gy);
        if (i == -2) {
            b->open = 0;
        } else if (i == -3) {
            browse_drag(b, gy);
        } else if (i >= 0) {
            b->focus = i;
            browse_activate(b);
        }
    }
}

#ifndef __EMSCRIPTEN__
static int mkdir_parents(char *path)
{
    for (char *slash = path + 1; *slash; slash++) {
        if (*slash != '/')
            continue;
        *slash = '\0';
        if (mkdir(path, 0755) && errno != EEXIST)
            return -1;
        *slash = '/';
    }
    if (mkdir(path, 0755) && errno != EEXIST)
        return -1;
    return 0;
}

static int run_command(char *const argv[])
{
    pid_t pid;
    int error = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (error) {
        errno = error;
        return -1;
    }
    int status;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return -1;
    return 0;
}

static bool is_inno_setup(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    char buf[512 * 1024];
    size_t n = fread(buf, 1, sizeof buf, file);
    fclose(file);
    const char mark[] = "Inno Setup";
    if (n < sizeof mark - 1)
        return false;
    for (size_t i = 0; i <= n - (sizeof mark - 1); i++) {
        if (memcmp(buf + i, mark, sizeof mark - 1) == 0)
            return true;
    }
    return false;
}

/* Unpack the GOG installer the same way stunt-island does, and return
 * the app directory. The caller frees it. */
static char *extract_gog_app(const char *installer)
{
    struct stat info;
    if (stat(installer, &info)) {
        fprintf(stderr, "stunt-film: could not stat '%s': %s\n", installer, strerror(errno));
        return NULL;
    }
    const char *cache_home = user_dir(USER_CACHE);
    if (!cache_home)
        return NULL;
    char cache[1024];
    snprintf(cache, sizeof cache, "%s/gog-%lld-%lld", cache_home, (long long)info.st_size,
             (long long)info.st_mtime);
    char app[1100];
    snprintf(app, sizeof app, "%s/app", cache);
    char exe[1200];
    snprintf(exe, sizeof exe, "%s/STUNT.EXE", app);
    if (access(exe, R_OK) == 0)
        return strdup(app);

    char *rm[] = {"rm", "-rf", cache, NULL};
    if (run_command(rm)) {
        fprintf(stderr, "stunt-film: could not clear '%s': %s\n", cache, strerror(errno));
        return NULL;
    }
    if (mkdir_parents(cache)) {
        fprintf(stderr, "stunt-film: could not create '%s': %s\n", cache, strerror(errno));
        return NULL;
    }
    fprintf(stderr, "stunt-film: extracting '%s' with innoextract\n", installer);
    char *extract[] = {
        "innoextract", "-e", "-s", "-m", "-d", cache, "-I", "app", (char *)installer, NULL
    };
    if (run_command(extract) || access(exe, R_OK)) {
        fprintf(stderr, "stunt-film: innoextract failed on '%s'\n", installer);
        return NULL;
    }
    return strdup(app);
}
#endif

static int res_has_planes(const char *dir)
{
    char probe[PATH_MAX + 16];
    snprintf(probe, sizeof probe, "%s/PLANES.RES", dir);
    return access(probe, R_OK) == 0;
}

/* game is a directory or a GOG installer. *res_dir receives the RES
 * directory. Returns 0, or 1 on error. */
static int resolve_game(const char *game, char **res_dir)
{
    *res_dir = NULL;
    struct stat info;
    if (stat(game, &info)) {
        fprintf(stderr, "stunt-film: could not stat '%s': %s\n", game, strerror(errno));
        return 1;
    }
    char root[1100];
    char *extracted = NULL;
    if (S_ISDIR(info.st_mode)) {
        snprintf(root, sizeof root, "%s", game);
#ifndef __EMSCRIPTEN__
    } else if (is_inno_setup(game)) {
        extracted = extract_gog_app(game);
        if (!extracted)
            return 1;
        snprintf(root, sizeof root, "%s", extracted);
#endif
    } else {
        fprintf(stderr, "stunt-film: '%s' is not a game directory or a GOG installer\n", game);
        return 1;
    }
    char res[1200];
    snprintf(res, sizeof res, "%s/RES", root);
    if (!res_has_planes(res) && res_has_planes(root))
        snprintf(res, sizeof res, "%s", root);
    free(extracted);
    if (!res_has_planes(res)) {
        fprintf(stderr, "stunt-film: no RES/PLANES.RES under '%s'\n", root);
        return 1;
    }
    *res_dir = strdup(res);
    return *res_dir ? 0 : 1;
}

static int load_pfont(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    uint8_t data[0x480];
    size_t n = fread(data, 1, sizeof data, file);
    fclose(file);
    if (n < sizeof data)
        return 0;
    memcpy(font.width, data, sizeof font.width);
    for (int c = 0; c < 128; c++)
        memcpy(font.row[c], data + 0x80 + c * 8, 8);
    font.ready = 1;
    return 1;
}

static void load_font(const char *res_dir)
{
    char path[1600];
    snprintf(path, sizeof path, "%s/../PFONT.BIN", res_dir);
    if (load_pfont(path))
        return;
    snprintf(path, sizeof path, "%s/PFONT.BIN", res_dir);
    load_pfont(path);
}

/* The RES directory the world came from. Sound reads it too. */
static char *world_res_dir;

static void load_world(const char *res_dir)
{
    free(world_res_dir);
    world_res_dir = strdup(res_dir);
    /* The game tree holds RES, or is RES itself. */
    char up[PATH_MAX];
    snprintf(up, sizeof up, "%s/..", res_dir);
    const char *base = strrchr(res_dir, '/');
    base = base ? base + 1 : res_dir;
    free(game_root);
    game_root = realpath(strcasecmp(base, "RES") == 0 ? up : res_dir, NULL);
    mesh_load(res_dir);
    load_font(res_dir);
    char exe[1600];
    snprintf(exe, sizeof exe, "%s/../STUNT.EXE", res_dir);
    if (island_load_exe(exe) == -1) {
        snprintf(exe, sizeof exe, "%s/STUNT.EXE", res_dir);
        island_load_exe(exe);
    }
}

static FilmPack *world_pack;
/* Shapes of the film's own pack that the game tree lacks. */
static FilmPack *extra_pack;
/* GAME on the command line serves every film. Otherwise each film picks
 * its own pack or the game tree around it. */
static bool world_fixed;

/* DOS filenames in shared films often have mixed case. */
static bool find_file(char path[PATH_MAX], const char *dir, const char *name)
{
    if (snprintf(path, PATH_MAX, "%s/%s", dir, name) >= PATH_MAX)
        return false;
    if (access(path, R_OK) == 0)
        return true;
    DIR *d = opendir(dir);
    if (!d)
        return false;
    bool found = false;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        if (!strcasecmp(name, entry->d_name)) {
            found = snprintf(path, PATH_MAX, "%s/%s", dir, entry->d_name) < PATH_MAX;
            break;
        }
    }
    closedir(d);
    return found;
}

static void load_playone(const char *dir)
{
    /* A player beside the film, a VAULT under the player, or the
     * shared Playone directory beside a multi-part film directory. */
    const char *locations[] = {".", "..", "../..", "../Playone", "../PLAYONE"};
    bool island = false;
    for (size_t i = 0; i < SDL_arraysize(locations); i++) {
        char root[PATH_MAX], path[PATH_MAX];
        if (snprintf(root, sizeof root, "%s/%s", dir, locations[i]) >= PATH_MAX)
            continue;
        if (!font.ready && find_file(path, root, "PFONT.BIN"))
            load_pfont(path);
        if (!island && find_file(path, root, "PLAYONE.EXE"))
            island = island_load_exe(path) == 0;
    }
    if (!island)
        fprintf(stderr, "stunt-film: no usable PLAYONE.EXE, island unavailable\n");
    if (!font.ready)
        fprintf(stderr, "stunt-film: PFONT.BIN unavailable for titles\n");
}

/* The pack that goes with a film: NAME.ALL beside NAME.FLM. */
static bool find_pack(char path[PATH_MAX], const char *dir, const char *film_name)
{
    char name[NAME_MAX + 5];
    snprintf(name, sizeof name, "%s", film_name);
    char *dot = strrchr(name, '.');
    if (!dot)
        return false;
    strcpy(dot, ".ALL");
    return find_file(path, dir, name);
}

static void drop_world(void)
{
    island_reset();
    mesh_unload();
    mesh_set_extra(NULL);
    film_pack_close(extra_pack);
    extra_pack = NULL;
    film_pack_close(world_pack);
    world_pack = NULL;
}

/* Loads the game tree at res_dir, which may be world_res_dir, and lets
 * extra add the shapes it lacks. Takes ownership of extra. */
static void load_world_with(const char *res_dir, FilmPack *extra)
{
    char *res = strdup(res_dir);
    drop_world();
    extra_pack = extra;
    mesh_set_extra(extra);
    if (res)
        load_world(res);
    free(res);
}

/* Switch resources only after leaving the previous player or viewer.
 * Both the island and the viewer keep pointers into the mesh cache. */
static int load_film_world(const char *film_path)
{
    char dir[PATH_MAX];
    if (!realpath(film_path, dir))
        return world_fixed ? 0 : 1;
    char *slash = strrchr(dir, '/');
    if (!slash)
        return 1;
    char name[NAME_MAX + 1];
    snprintf(name, sizeof name, "%s", slash + 1);
    if (slash == dir)
        slash++;
    *slash = 0;
    char path[PATH_MAX];
    FilmPack *pack = NULL;
    if (find_pack(path, dir, name)) {
        pack = film_pack_open(path);
        if (!pack) {
            fprintf(stderr, "stunt-film: invalid resource pack %s\n", path);
            if (!world_fixed)
                return 1;
        }
    }
    if (world_fixed) {
        if (pack || extra_pack)
            load_world_with(world_res_dir, pack);
        return 0;
    }
    /* MAKEONE puts the palette in every pack. A pack without it only
     * holds a film's own models and needs the game for the rest. */
    size_t size;
    bool whole = pack && film_pack_get(pack, 0x8042, &size);
    char probe[PATH_MAX + 4], root[PATH_MAX];
    bool found = false;
    snprintf(root, sizeof root, "%s", dir);
    for (int up = 0; up < 5 && !whole; up++) {
        snprintf(probe, sizeof probe, "%s/RES", root);
        found = res_has_planes(probe);
        slash = strrchr(root, '/');
        if (found || !slash || slash == root)
            break;
        *slash = 0;
    }
    /* A film without resources of its own keeps the last game tree. */
    if (!whole && world_res_dir && (!found || strcmp(probe, world_res_dir) == 0)) {
        if (pack || extra_pack)
            load_world_with(world_res_dir, pack);
        return 0;
    }
    font.ready = 0;
    if (found) {
        load_world_with(probe, pack);
        return 0;
    }
    drop_world();
    free(world_res_dir);
    world_res_dir = NULL;
    if (pack) {
        world_pack = pack;
        mesh_set_pack(world_pack);
        load_playone(dir);
    } else {
        fprintf(stderr, "stunt-film: no matching .ALL or game resources, using placeholders\n");
    }
    return 0;
}

/* Reads and decodes a film, with the cameras its .SET adds. Returns 0, or 1
 * with the reason in err. flags may be NULL. */
static int open_film(const char *path, Film *film, unsigned *flags, char *err, size_t err_size)
{
    memset(film, 0, sizeof *film);
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(err, err_size, "%s: %s", path, strerror(errno));
        return 1;
    }
    long length = -1;
    if (fseek(file, 0, SEEK_END) == 0)
        length = ftell(file);
    if (length < 0) {
        snprintf(err, err_size, "%s: %s", path, strerror(errno));
        fclose(file);
        return 1;
    }
    rewind(file);
    uint8_t *data = malloc(length ? (size_t)length : 1);
    if (!data || fread(data, 1, (size_t)length, file) != (size_t)length) {
        snprintf(err, err_size, "could not read %s", path);
        free(data);
        fclose(file);
        return 1;
    }
    fclose(file);
    if (flags)
        *flags = length >= FILM_HEADER_SIZE ? rd16(data + FILM_FLAGS_OFFSET) : 0;
    int ok = load_film(data, (size_t)length, film);
    free(data);
    if (!ok) {
        snprintf(err, err_size, "%s is not a film this player understands", path);
        free_film(film);
        memset(film, 0, sizeof *film);
        return 1;
    }
    snprintf(film->path, sizeof film->path, "%s", path);
    load_set_cameras(film, path);
    mark_film_cameras(film);
    return 0;
}

/* GL's origin is the bottom row. SDL's surface origin is the top. */
static int save_bmp(const char *path, int w, int h)
{
    if (w < 1 || h < 1)
        return 1;
    /* GLES2 glReadPixels accepts GL_RGBA. GL_RGB is rejected. */
    unsigned char *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba)
        return 1;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    SDL_Surface *surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGB24);
    if (!surface) {
        free(rgba);
        fprintf(stderr, "%s\n", SDL_GetError());
        return 1;
    }
    for (int y = 0; y < h; y++) {
        unsigned char *dst = (unsigned char *)surface->pixels +
                             (size_t)y * (size_t)surface->pitch;
        const unsigned char *src = rgba + (size_t)(h - 1 - y) * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            dst[x * 3] = src[x * 4];
            dst[x * 3 + 1] = src[x * 4 + 1];
            dst[x * 3 + 2] = src[x * 4 + 2];
        }
    }
    free(rgba);
    bool ok = SDL_SaveBMP(surface, path);
    SDL_DestroySurface(surface);
    if (!ok)
        fprintf(stderr, "%s\n", SDL_GetError());
    return ok ? 0 : 1;
}

static int clamp15(float v)
{
    float s = v * 32767.f;
    if (s >= 32767.f)
        return 32767;
    if (s <= -32768.f)
        return -32768;
    return (int)rintf(s);
}

static int isqrt_u32(uint32_t n)
{
    uint32_t r = (uint32_t)sqrt((double)n);
    while ((uint64_t)r * r > n)
        r--;
    while ((uint64_t)(r + 1) * (r + 1) <= n)
        r++;
    return (int)r;
}

/* ((component >> 2) << 16) / bx, then an arithmetic shift of 4.
 * bx == 0 forces 0x3fff before that shift. */
static int band_component(int component, int bx)
{
    if (bx == 0)
        return 0x3ff;
    int32_t shifted = (int16_t)component >> 2;
    int32_t quot = (int32_t)(((int64_t)shifted << 16) / bx);
    return quot >> 4;
}

static void index_rgb(int index, float rgb[3])
{
    if (mesh_color(index, rgb))
        return;
    if (index == OCEAN_COLOR) {
        rgb[0] = 19.f / 255.f;
        rgb[1] = 75.f / 255.f;
        rgb[2] = 123.f / 255.f;
        return;
    }
    rgb[0] = rgb[1] = rgb[2] = 0.5f;
}

/* The palette grade for one frame, from 6599 and 6f33.
 * sat and bri apply to indexes 0 through 0xD0, and to 0xD1 through
 * 0xD6 by day. glow_bri is the undimmed brightness of the indexes in
 * pal, where the alpha is 1 for the ones the night leaves out. */
typedef struct {
    float sat, bri, glow_bri;
    float pal[MESH_TIME_COLORS][4];
    float haze[3];
} Grade;

/* The haze is not the game's. Haze is the sea-level distance in feet
 * over which it covers about two thirds of a color, and 0 turns it
 * off. HAZE_HEIGHT is its scale height: it thins by e every so many
 * feet up, so a view down from high up stays clear. Its color is the
 * sky this far from the horizon toward the zenith, a pale blue by day
 * that follows the sky through dusk and night. */
#define HAZE_DEFAULT 20000.f
#define HAZE_HEIGHT 3000.f
#define HAZE_SKY_BLEND 0.3f

/* The speckles are not the game's. They reach this many feet from
 * the eye, and 0 turns them off. Their dots are about one game pixel
 * wide, SPECKLE_DOT in pixels of its 200 lines. */
#define SPECKLE_DEFAULT 6000.f
#define SPECKLE_DOT 0.6f
/* The period of the eye position passed to the shader: 1024 of the
 * largest cells, 256 feet, which all the smaller ones divide. */
#define SPECKLE_PERIOD (1024.0 * 256.0)

/* 6f33 points the light 0x4000 back from the sun angle and tilts it
 * by 0x071c. In file axes it is (cos a cos b, -sin a, -cos a sin b);
 * here Y is up. Noon lights straight down, and midnight straight up. */
static int sun_light[3] = {0, -32767, 0};

/* 32b8: day and night pairs of the overhead and horizon sky colors.
 * 32ca and 32d0: the day and the night colors of 0xD5 and 0xD6. All
 * are 6-bit DAC values. */
static const uint8_t sky_ends[12] = {0x00, 0x00, 0x28, 0x00, 0x3f, 0x00,
                                     0x34, 0x1a, 0x34, 0x00, 0x34, 0x1a};
static const uint8_t lamp_day[6] = {0x28, 0x26, 0x26, 0x1d, 0x1a, 0x1a};
static const uint8_t lamp_night[6] = {0x3f, 0x2e, 0x00, 0x38, 0x37, 0x37};

enum {
    SUN_DAY_SPAN = 0x2000,
    SUN_NIGHT_SPAN = 0x4000,
    SUN_NIGHT_HALF = 0x20,
    SUN_LIGHT_TILT = 0x071c,
    LAMP_COLOR = 0xd5,
    DAY_GLOW_FIRST = 0xd7,
    DAC_MAX = 63,
};

static float sun_cos(int angle)
{
    /* 05d2 looks up its sine and cosine tables at angle >> 4. */
    return cosf((float)(angle & 0xfff0) / 65536.f * radians_per_turn);
}

static float sun_sin(int angle)
{
    return sinf((float)(angle & 0xfff0) / 65536.f * radians_per_turn);
}

/* 6599 measures the sun's distance from noon and leaves it at 0 for
 * three hours either side of noon and at 64 from nine hours on. From
 * that night value it blends the two ends of the sky ramp, spreads
 * the 15 colors 0xE0 through 0xEE between them, and dims brightness
 * by up to three quarters. The dimming covers indexes 0 through 0xD6
 * while night is under 32, and 0 through 0xD0 after, so the lamps at
 * 0xD5 and 0xD6 light up. They switch to their night colors at the
 * same time. The sky ramp and the indexes past 0xD6 always keep the
 * undimmed brightness. */
static void grade_build(Grade *g, int sat, int bri, int sun_word)
{
    int angle = (int16_t)sun_word;
    int night = angle < 0 ? -angle : angle;
    night -= SUN_DAY_SPAN;
    if (night < 0)
        night = 0;
    if (night > SUN_NIGHT_SPAN)
        night = SUN_NIGHT_SPAN;
    night >>= 8;
    int keep = (0x80 - (night + (night >> 1))) & 0xff;
    int dim = ((keep * bri) << 1) >> 8 & 0xff;
    g->sat = sat / (float)PALETTE_GRADE_UNITY;
    g->bri = dim / (float)PALETTE_GRADE_UNITY;
    g->glow_bri = bri / (float)PALETTE_GRADE_UNITY;

    int ends[6];
    for (int k = 0; k < 6; k++) {
        int day = sky_ends[k * 2];
        int diff = (int8_t)(sky_ends[k * 2 + 1] - day);
        ends[k] = (day + ((int16_t)(diff * night * 4) >> 8)) & 0xff;
    }
    const uint8_t *lamp = night < SUN_NIGHT_HALF ? lamp_day : lamp_night;
    int glow_first = night < SUN_NIGHT_HALF ? DAY_GLOW_FIRST : MESH_TIME_FIRST;
    for (int i = 0; i < MESH_TIME_COLORS; i++) {
        int index = MESH_TIME_FIRST + i;
        float *out = g->pal[i];
        index_rgb(index, out);
        if (index == LAMP_COLOR || index == LAMP_COLOR + 1) {
            for (int c = 0; c < 3; c++)
                out[c] = lamp[(index - LAMP_COLOR) * 3 + c] / (float)DAC_MAX;
        } else if (index >= SKY_ZENITH_COLOR && index <= SKY_HORIZON_COLOR) {
            int step = index - SKY_ZENITH_COLOR + 1;
            for (int c = 0; c < 3; c++) {
                int diff = (int8_t)(ends[3 + c] - ends[c]);
                int value = (ends[c] + (int16_t)(diff * step) / SKY_BAND_COUNT) & 0xff;
                out[c] = value / (float)DAC_MAX;
            }
        }
        out[3] = index >= glow_first ? 1.f : 0.f;
    }
    const float *horizon = g->pal[SKY_HORIZON_COLOR - MESH_TIME_FIRST];
    const float *zenith = g->pal[SKY_ZENITH_COLOR - MESH_TIME_FIRST];
    for (int c = 0; c < 3; c++)
        g->haze[c] = horizon[c] + (zenith[c] - horizon[c]) * HAZE_SKY_BLEND;

    int a = (sun_word - 0x4000) & 0xffff;
    float ca = sun_cos(a), sa = sun_sin(a);
    float cb = sun_cos(SUN_LIGHT_TILT), sb = sun_sin(SUN_LIGHT_TILT);
    sun_light[0] = (int)lroundf(ca * cb * 32767.f);
    sun_light[1] = (int)lroundf(sa * 32767.f);
    sun_light[2] = (int)lroundf(-ca * sb * 32767.f);
}

typedef struct {
    float x, y;
} SkyPt;

static int clip_half(const SkyPt *in, int n, SkyPt *out, float nx, float ny,
                     float limit, int keep_greater)
{
    if (n <= 0)
        return 0;
    int m = 0;
    for (int i = 0; i < n; i++) {
        SkyPt a = in[i];
        SkyPt b = in[(i + 1) % n];
        float ta = nx * a.x + ny * a.y;
        float tb = nx * b.x + ny * b.y;
        int a_in = keep_greater ? ta >= limit : ta <= limit;
        int b_in = keep_greater ? tb >= limit : tb <= limit;
        if (a_in && m < 16)
            out[m++] = a;
        if (a_in != b_in && fabsf(ta - tb) >= 1e-8f && m < 16) {
            float u = (limit - ta) / (tb - ta);
            out[m].x = a.x + u * (b.x - a.x);
            out[m].y = a.y + u * (b.y - a.y);
            m++;
        }
    }
    return m;
}

/* WebGL has no client arrays. Stream each interleaved batch once, even
 * when several draws use subranges of it. Native GLES accepts the
 * pointers directly. The second attribute is either RGB or UV. A NULL
 * pointer on WebGL reuses the data in the currently bound buffer. */
static void bind_vertices(const float *vertices, int count, int components)
{
    GLsizei stride = (3 + components) * sizeof(float);
#ifdef __EMSCRIPTEN__
    if (vertices)
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)count * stride, vertices, GL_STREAM_DRAW);
    const void *position = NULL;
    const void *attribute = (const void *)(3 * sizeof(float));
#else
    (void)count;
    const void *position = vertices;
    const void *attribute = vertices + 3;
#endif
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, position);
    glVertexAttribPointer(1, components, GL_FLOAT, GL_FALSE, stride, attribute);
}

static void draw_fan(const SkyPt *p, int n, float r, float g, float b)
{
    if (n < 3)
        return;
    if (n > 16)
        n = 16;
    float v[16 * 6];
    for (int i = 0; i < n; i++) {
        v[i * 6] = p[i].x;
        v[i * 6 + 1] = p[i].y;
        v[i * 6 + 2] = 0.f;
        v[i * 6 + 3] = r;
        v[i * 6 + 4] = g;
        v[i * 6 + 5] = b;
    }
    bind_vertices(v, n, 3);
    glDrawArrays(GL_TRIANGLE_FAN, 0, n);
}

/* The haze mode uniform, for draw_span to haze the sea fill. -1
 * while the haze is off. */
static GLint sea_haze_mode = -1;

/* The speckle mode uniform, for draw_span and draw_island to speckle
 * the sea and the ground. -1 while the speckles are off. */
static GLint speckle_mode = -1;

static void draw_span(float nx, float ny, float lo, float hi, int color)
{
    if (lo > hi)
        return;
    int sea = color == OCEAN_COLOR && sea_haze_mode >= 0;
    int speckled = color == OCEAN_COLOR && speckle_mode >= 0;
    SkyPt a[16], b[16];
    a[0] = (SkyPt){-1.f, -1.f};
    a[1] = (SkyPt){1.f, -1.f};
    a[2] = (SkyPt){1.f, 1.f};
    a[3] = (SkyPt){-1.f, 1.f};
    int n = clip_half(a, 4, b, nx, ny, lo, 1);
    n = clip_half(b, n, a, nx, ny, hi, 0);
    float rgb[3];
    index_rgb(color, rgb);
    mesh_vertex_color(color, rgb);
    if (sea)
        glUniform1f(sea_haze_mode, 2.f);
    if (speckled)
        glUniform1f(speckle_mode, 2.f);
    draw_fan(a, n, rgb[0], rgb[1], rgb[2]);
    if (sea)
        glUniform1f(sea_haze_mode, 0.f);
    if (speckled)
        glUniform1f(speckle_mode, 0.f);
}

static int sky_front(int x, int yd, int z, int fx15, int fy15, int fz15)
{
    int64_t prod = (int64_t)x * fx15 + (int64_t)yd * fy15 + (int64_t)z * fz15;
    return (prod >> 16) >= SKY_MIN_DEPTH;
}

static int project_t(float rx, float ry, float rz, float ux, float uy, float uz,
                     float fx, float fy, float fz, Fov fov,
                     float nx, float ny, int x, int yd, int z, float *t)
{
    float dx = (float)x;
    float dy = -(float)yd;
    float dz = (float)z;
    float cam_z = fx * dx + fy * dy + fz * dz;
    if (cam_z <= 1.f)
        return 0;
    float cam_x = rx * dx + ry * dy + rz * dz;
    float cam_y = ux * dx + uy * dy + uz * dz;
    float sx = (2.f * cam_x / cam_z - (fov.right + fov.left)) / (fov.right - fov.left);
    float sy = (2.f * cam_y / cam_z - (fov.up + fov.down)) / (fov.up - fov.down);
    *t = nx * sx + ny * sy;
    return 1;
}

/* 1f59:0a05. Bands run 0xE0 overhead through 0xEE at the horizon.
 * The fill past the last line is 0xD0, unless a band falls behind the
 * eye before the count reaches 0. A view with no horizon is flat
 * 0xD0 looking down and flat 0xE0 looking up. The band colors come
 * from the time of day in Grade. The sun disc is not drawn. */
static void draw_sky(const float *view, Fov fov)
{
    float rx = view[0], ry = view[4], rz = view[8];
    float ux = view[1], uy = view[5], uz = view[9];
    float fx = -view[2], fy = -view[6], fz = -view[10];
    /* A ray through NDC (sx, sy) has camera direction (cx + hx*sx,
     * cy + hy*sy, 1), where hx and hy are half the frustum's width and
     * height at unit distance and cx, cy its center. World Y is level
     * on the line hx*ry*sx + hy*uy*sy = const. The projected up vector
     * is short by the aspect squared and tilts the bands off the
     * island. */
    float nx = (fov.right - fov.left) * 0.5f * ry;
    float ny = (fov.up - fov.down) * 0.5f * uy;
    float nlen = sqrtf(nx * nx + ny * ny);
    if (nlen < 1e-3f) {
        draw_span(0.f, 1.f, -1e8f, 1e8f, fy > 0.f ? SKY_ZENITH_COLOR : OCEAN_COLOR);
        return;
    }
    nx /= nlen;
    ny /= nlen;

    int cc = clamp15(fx);
    int d0 = clamp15(fz);
    int bx = isqrt_u32((uint32_t)((int64_t)cc * cc + (int64_t)d0 * d0));
    int step_x = band_component(cc, bx);
    int step_z = band_component(d0, bx);
    int fx15 = clamp15(fx);
    int fy15 = clamp15(-fy);
    int fz15 = clamp15(fz);

    int x = 0, yd = SKY_INITIAL_HEIGHT, z = 0;
    int band = SKY_BAND_COUNT;
    int succeeded = 0;
    float line_t[SKY_BAND_COUNT];
    int line_color[SKY_BAND_COUNT];
    int nlines = 0;
    int ground = OCEAN_COLOR;
    while (band > 0) {
        x += step_x;
        yd += SKY_BAND_HEIGHT_STEP;
        z += step_z;
        float t = 0.f;
        int front = sky_front(x, yd, z, fx15, fy15, fz15) &&
                    project_t(rx, ry, rz, ux, uy, uz, fx, fy, fz, fov,
                              nx, ny, x, yd, z, &t);
        if (!front) {
            if (!succeeded) {
                if (--band == 0)
                    break;
                continue;
            }
            ground = SKY_HORIZON_COLOR + 1 - band;
            break;
        }
        succeeded = 1;
        line_t[nlines] = t;
        line_color[nlines] = SKY_HORIZON_COLOR + 1 - band;
        nlines++;
        band--;
    }
    if (!succeeded) {
        draw_span(0.f, 1.f, -1e8f, 1e8f, fy > 0.f ? SKY_ZENITH_COLOR : OCEAN_COLOR);
        return;
    }
    if (band == 0)
        ground = OCEAN_COLOR;
    if (nlines >= 2 && line_t[1] > line_t[0]) {
        nx = -nx;
        ny = -ny;
        for (int i = 0; i < nlines; i++)
            line_t[i] = -line_t[i];
    }
    draw_span(nx, ny, line_t[0], 1e8f, line_color[0]);
    for (int i = 0; i + 1 < nlines; i++)
        draw_span(nx, ny, line_t[i + 1], line_t[i], line_color[i + 1]);
    draw_span(nx, ny, -1e8f, line_t[nlines - 1], ground);
}

/* Cruise is 200 ft/s. Shift and X multiply it. The mouse and the
 * right stick look. WASD and the left stick move along the view and
 * strafe. LT lowers and RT raises, in world up. Arrows and the d-pad
 * seek the film. The shoulders step one frame. Yaw 0 pitch 0 looks
 * along +Z. */
#define FREE_SPEED 200.f
#define FREE_FAST 8.f
#define FREE_MOUSE 0.0022f
#define FREE_STICK 2.2f
#define FREE_PITCH_MAX 1.553343f

typedef struct {
    int on;
    int ready;
    int eat_mouse;
    float x, y, z;
    float yaw, pitch;
    float zoom;
    float mouse_dx, mouse_dy;
} FreeCam;

static void open_gamepad(SDL_Gamepad **pad)
{
    if (*pad)
        return;
    int count = 0;
    SDL_JoystickID *devices = SDL_GetGamepads(&count);
    for (int i = 0; devices && i < count && !*pad; i++)
        report_gamepad(*pad = SDL_OpenGamepad(devices[i]));
    SDL_free(devices);
}

static float stick_unit(int raw)
{
    const float dead = 8000.f;
    float v = (float)raw;
    float span = fabsf(v);
    if (span <= dead)
        return 0;
    float unit = (span - dead) / (32767.f - dead);
    if (unit > 1.f)
        unit = 1.f;
    return v < 0.f ? -unit : unit;
}

static void free_set(SDL_Window *window, FreeCam *cam, int on)
{
    if (cam->on == on)
        return;
    cam->on = on;
    cam->ready = 0;
    cam->eat_mouse = on ? 2 : 0;
    cam->mouse_dx = 0;
    cam->mouse_dy = 0;
    SDL_SetWindowRelativeMouseMode(window, on);
}

static void free_forward(float yaw, float pitch, float *fx, float *fy, float *fz)
{
    float level = cosf(pitch);
    *fx = sinf(yaw) * level;
    *fy = sinf(pitch);
    *fz = cosf(yaw) * level;
}

static void free_seed(FreeCam *cam, const float *view, float x, float y, float z, float zoom)
{
    cam->x = x;
    cam->y = y;
    cam->z = z;
    float fx = -view[2], fy = -view[6], fz = -view[10];
    if (fy > 1.f)
        fy = 1.f;
    if (fy < -1.f)
        fy = -1.f;
    cam->pitch = asinf(fy);
    cam->yaw = fabsf(cosf(cam->pitch)) > 1e-3f ? atan2f(fx, fz) : 0.f;
    cam->zoom = zoom > 0 ? zoom : FLIGHT_DEFAULT_ZOOM;
    cam->ready = 1;
    cam->mouse_dx = 0;
    cam->mouse_dy = 0;
}

static void free_move(FreeCam *cam, SDL_Gamepad *pad, float dt)
{
    float forward = 0, strafe = 0, lift = 0;
    const bool *keys = SDL_GetKeyboardState(NULL);
    if (keys[SDL_SCANCODE_W])
        forward += 1.f;
    if (keys[SDL_SCANCODE_S])
        forward -= 1.f;
    if (keys[SDL_SCANCODE_D])
        strafe += 1.f;
    if (keys[SDL_SCANCODE_A])
        strafe -= 1.f;
    float look_x = 0, look_y = 0;
    int fast = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
    if (pad) {
        forward -= stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY));
        strafe += stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX));
        look_x = stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX));
        look_y = stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
        /* Triggers rest at 0 and run to 32767. LT lowers, RT raises. */
        lift += stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        lift -= stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST))
            fast = 1;
    }
    float mag = sqrtf(forward * forward + strafe * strafe);
    if (mag > 1.f) {
        forward /= mag;
        strafe /= mag;
    }
    cam->yaw += cam->mouse_dx * FREE_MOUSE + look_x * FREE_STICK * dt;
    cam->pitch -= cam->mouse_dy * FREE_MOUSE + look_y * FREE_STICK * dt;
    cam->mouse_dx = 0;
    cam->mouse_dy = 0;
    if (cam->pitch > FREE_PITCH_MAX)
        cam->pitch = FREE_PITCH_MAX;
    if (cam->pitch < -FREE_PITCH_MAX)
        cam->pitch = -FREE_PITCH_MAX;
    float fx, fy, fz;
    free_forward(cam->yaw, cam->pitch, &fx, &fy, &fz);
    float step = FREE_SPEED * (fast ? FREE_FAST : 1.f) * dt;
    cam->x += (forward * fx + strafe * cosf(cam->yaw)) * step;
    cam->y += (forward * fy + lift) * step;
    cam->z += (forward * fz - strafe * sinf(cam->yaw)) * step;
}

/* One HUD frame is one film tick. Stepping lands on that tick and pauses. */
static void step_frame(double *film_time, int dir, int *paused)
{
    double next = floor(*film_time) + (dir > 0 ? 1.0 : -1.0);
    if (next < 0)
        next = 0;
    *film_time = next;
    *paused = 1;
}

/* Fires when a direction is first held, and repeats after a delay. */
static bool hold_repeat(int dir, double dt, int *held, double *until)
{
    if (dir != *held) {
        *held = dir;
        *until = 0.40;
        return dir != 0;
    }
    *until -= dt;
    if (!dir || *until > 0)
        return false;
    *until = 0.12;
    return true;
}

/* The d-pad seeks two seconds, then repeats while it is held. */
static void seek_pad(SDL_Gamepad *pad, double *film_time, double dt,
                     int *held, double *until)
{
    int dir = 0;
    if (pad) {
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))
            dir++;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))
            dir--;
    }
    if (hold_repeat(dir, dt, held, until))
        *film_time += (double)dir * TICK_HZ * 2.0;
}

/* LB and RB step one frame, then repeat while held. */
static void step_pad(SDL_Gamepad *pad, double *film_time, double dt,
                     int *held, double *until, int *paused)
{
    int dir = 0;
    if (pad) {
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))
            dir++;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))
            dir--;
    }
    if (hold_repeat(dir, dt, held, until))
        step_frame(film_time, dir, paused);
}

/* The game projects with the same 256-pixel focal length on both
 * axes (1a9e), as if its pixels were square, and the 4:3 screen then
 * shows each 320x200 pixel 1.2 times taller than wide. The models
 * carry no correction (the Ferris Wheel is 75 by 75 units), so the
 * game's scene is stretched up by 1.2. Pixel shape Game multiplies
 * this into the projection's aspect, and Square draws undistorted. */
static const float GAME_PIXEL_ASPECT = (320.f / 200.f) / (4.f / 3.f);

/* 67c3 uses a 256-pixel focal length at the default camera zoom
 * and global zoom 0x7fff. The horizontal view spans the VGA width. */
static float flight_fovy(float zoom, float aspect)
{
    if (zoom <= 0)
        zoom = FLIGHT_DEFAULT_ZOOM;
    float focal = FLIGHT_DEFAULT_FOCAL_PIXELS * (zoom / FLIGHT_DEFAULT_ZOOM);
    if (focal < MIN_FOCAL_PIXELS)
        focal = MIN_FOCAL_PIXELS;
    float hfov = 2.f * atanf((VGA_WIDTH * 0.5f) / focal);
    return 2.f * atanf(tanf(hfov * 0.5f) / aspect);
}

static void free_view(const FreeCam *cam, float aspect, float *view, float *fovy)
{
    if (aspect < 1e-4f)
        aspect = 1.f;
    *fovy = flight_fovy(cam->zoom, aspect);
    object_basis(view, cam->yaw, cam->pitch, 0.f);
}

typedef struct {
    float yaw, pitch, distance;
} Orbit;

enum { CAM_FILM, CAM_CHASE, CAM_ORBIT, CAM_LOCK, CAM_FLYBY, CAM_COUNT };
static const char *const camera_names[] = {"FILM", "CHASE", "ORBIT", "LOCK", "FLYBY"};

typedef struct {
    int mode, last;
    Orbit orbit;
    float zoom;
    float eye[3];
    bool placed;
} ExternalCam;

static void reset_external(ExternalCam *cam)
{
    cam->orbit = (Orbit){0, -0.22f, 100.f};
    cam->zoom = 1.f;
    cam->placed = false;
}

static void select_camera(ExternalCam *cam, int mode, SDL_Window *window, FreeCam *free_cam)
{
    if (mode == CAM_FLYBY && free_cam->on && free_cam->ready) {
        cam->eye[0] = free_cam->x;
        cam->eye[1] = free_cam->y;
        cam->eye[2] = free_cam->z;
        cam->placed = true;
    }
    free_set(window, free_cam, 0);
    cam->mode = mode;
    if (mode != CAM_FILM)
        cam->last = mode;
}

static bool active_shape(unsigned shape, unsigned flags)
{
    unsigned active = FILM_HAS_DEFINITION | FILM_HAS_SHAPE;
    return shape && ((shape >> 8) != GAME_RES_BANK || (flags & active) == active);
}

static bool followable(const Slot *slot, double time)
{
    return !slot->camera && pose_at(slot, time).has_pos &&
           active_shape(shape_at(slot, time), word_at_time(&slot->definitions, time));
}

static int follow_slot(const Film *film, double time, int current, int dir)
{
    int first = -1;
    for (int n = 1; n <= MAX_SLOTS; n++) {
        int i = (current + dir * n + MAX_SLOTS) % MAX_SLOTS;
        const Slot *slot = &film->slots[i];
        unsigned shape = shape_at(slot, time);
        if (!followable(slot, time))
            continue;
        /* Prefer PLANES.RES on entry. Tab still reaches scenery. */
        if (current >= 0 || (shape >> 8) == PLANES_RES_BANK)
            return i;
        if (first < 0)
            first = i;
    }
    return first;
}

static void external_move(ExternalCam *cam, SDL_Gamepad *pad, float dt)
{
    const bool *keys = SDL_GetKeyboardState(NULL);
    float x = keys[SDL_SCANCODE_D] - keys[SDL_SCANCODE_A];
    float y = keys[SDL_SCANCODE_S] - keys[SDL_SCANCODE_W];
    float in = keys[SDL_SCANCODE_EQUALS] - keys[SDL_SCANCODE_MINUS];
    if (pad) {
        x += stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX));
        y += stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY));
        in += stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        in -= stick_unit(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    }
    if (cam->mode != CAM_FLYBY) {
        cam->orbit.yaw += x * FREE_STICK * dt;
        cam->orbit.pitch -= y * FREE_STICK * dt;
        cam->orbit.distance *= expf(-in * dt * 2.f);
    } else {
        cam->zoom *= expf(in * dt * 2.f);
    }
    cam->zoom *= expf((keys[SDL_SCANCODE_Z] - keys[SDL_SCANCODE_X]) * dt * 2.f);
}

/* Row two points back from the target to the eye. A locked orbit is
 * expressed in body axes, so even an inverted loop needs no world up. */
static void external_view(ExternalCam *cam, Sample target, float *view)
{
    Orbit *o = &cam->orbit;
    o->pitch = SDL_clamp(o->pitch, -FREE_PITCH_MAX, FREE_PITCH_MAX);
    o->distance = SDL_clamp(o->distance, 2.f, 50000.f);
    cam->zoom = SDL_clamp(cam->zoom, 0.25f, 32.f);
    if (cam->mode == CAM_FLYBY && cam->placed) {
        float x = target.x - cam->eye[0], y = target.y - cam->eye[1];
        float z = target.z - cam->eye[2];
        object_basis(view, atan2f(x, z), atan2f(y, hypotf(x, z)), 0);
        return;
    }
    float heading = target.has_ang ? target.yaw * radians_per_turn : 0;
    if (cam->mode == CAM_LOCK && target.has_ang) {
        float local[16], body[16];
        object_basis(local, o->yaw, o->pitch, 0);
        object_basis(body, heading, target.pitch * radians_per_turn,
                     target.roll * radians_per_turn);
        /* Undo object_basis's +Z to -Z conversion between transforms. */
        body[2] *= -1;
        body[6] *= -1;
        body[10] *= -1;
        multiply(view, local, body);
    } else {
        object_basis(view, o->yaw + (cam->mode == CAM_ORBIT ? 0 : heading), o->pitch, 0);
    }
    cam->eye[0] = target.x + view[2] * o->distance;
    cam->eye[1] = target.y + view[6] * o->distance;
    cam->eye[2] = target.z + view[10] * o->distance;
    cam->placed = true;
}

static GLuint billboard_texture(GLuint textures[256], unsigned sprite)
{
    unsigned index = sprite & 0xff;
    if (textures[index])
        return textures[index];
    MeshBitmap bitmap;
    if (!mesh_bitmap(sprite, &bitmap))
        return 0;
    size_t count = (size_t)bitmap.width * bitmap.height;
    uint8_t *rgba = malloc(count * 4);
    if (!rgba)
        return 0;
    for (size_t i = 0; i < count; i++) {
        uint8_t color = bitmap.pixels[i];
        float rgb[3] = {color / 255.f, color / 255.f, color / 255.f};
        mesh_color(color, rgb);
        for (int c = 0; c < 3; c++)
            rgba[i * 4 + c] = (uint8_t)lroundf(rgb[c] * 255.f);
        rgba[i * 4 + 3] = color ? 255 : 0;
    }
    GLuint *texture = &textures[index];
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, bitmap.width, bitmap.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    free(rgba);
    return *texture;
}

/* Desktop sprites lie in the view plane. In XR both eyes see the same
 * plane facing the midpoint between them, independent of head rotation.
 * The head is relative to the scene origin, in world axes. */
typedef struct {
    float pos[3];
    float side;
    float px_scale;
} Head;

typedef struct {
    const float *plane;
    const Head *head;
} SpriteView;

typedef struct {
    float right[3], up[3];
    float distance;
} SpriteAxes;

static SpriteAxes sprite_axes(SpriteView sprites, float x, float y, float z)
{
    const float *m = sprites.plane;
    if (!sprites.head)
        return (SpriteAxes){{m[0], m[4], m[8]}, {m[1], m[5], m[9]}, 0.f};

    x -= sprites.head->pos[0];
    y -= sprites.head->pos[1];
    z -= sprites.head->pos[2];
    float horizontal = sqrtf(x * x + z * z);
    float distance = sqrtf(horizontal * horizontal + y * y);
    /* Project world up into the plane. At the poles pick a fixed
     * meridian so even an overhead sprite is independent of gaze. */
    float dx = horizontal > 0.f ? x / horizontal : 0.f;
    float dz = horizontal > 0.f ? z / horizontal : 1.f;
    float pitch = distance > 0.f ? y / distance : 0.f;
    float level = distance > 0.f ? horizontal / distance : 1.f;
    return (SpriteAxes){{sprites.head->side * dz, 0.f, -sprites.head->side * dx},
                        {-pitch * dx, level, -pitch * dz}, distance};
}

/* Strip corners are (0,0), (0,1), (1,0), (1,1). The border walks the
 * silhouette, which is not the strip order. */
static void draw_billboards(const MeshBillboard *sprites, int count,
                            SpriteView view, const float eye[3], GLuint textures[256], int wire)
{
    static const float uv[4][2] = {{0, 0}, {0, 1}, {1, 0}, {1, 1}};
    static const int border[4][2] = {{0, 2}, {2, 3}, {3, 1}, {1, 0}};
    for (int i = 0; i < count; i++) {
        const MeshBillboard *sprite = &sprites[i];
        GLuint texture = 0;
        if (!wire) {
            texture = billboard_texture(textures, sprite->sprite);
            if (!texture)
                continue;
        }
        float center[3] = {sprite->x, sprite->y, sprite->z};
        SpriteAxes axes = sprite_axes(view, center[0] - eye[0], center[1] - eye[1],
                                      center[2] - eye[2]);
        float quad[4][5];
        for (int corner = 0; corner < 4; corner++) {
            float right = (uv[corner][0] - 0.5f) * sprite->side;
            float up = (0.5f - uv[corner][1]) * sprite->side;
            for (int axis = 0; axis < 3; axis++)
                quad[corner][axis] = center[axis] + right * axes.right[axis] +
                                     up * axes.up[axis];
            quad[corner][3] = uv[corner][0];
            quad[corner][4] = uv[corner][1];
        }
        if (wire) {
            float edge[8][6];
            for (int e = 0; e < 4; e++) {
                for (int end = 0; end < 2; end++) {
                    float *v = edge[e * 2 + end];
                    const float *c = quad[border[e][end]];
                    v[0] = c[0];
                    v[1] = c[1];
                    v[2] = c[2];
                    v[3] = v[4] = v[5] = 1.f;
                }
            }
            bind_vertices(edge[0], 8, 3);
            glDrawArrays(GL_LINES, 0, 8);
            continue;
        }
        glBindTexture(GL_TEXTURE_2D, texture);
        bind_vertices(quad[0], 4, 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}

typedef struct {
    float plane[5][4];
} Frustum;

static void frustum_planes(Frustum *fr, const float mvp[16])
{
    /* The side planes and the near plane of the frustum, each
     * normalized so that it gives the distance in feet. Row r of the
     * column-major mvp is mvp[r], mvp[4 + r], mvp[8 + r], mvp[12 + r]. */
    float (*plane)[4] = fr->plane;
    static const int rows[5][2] = {{0, 1}, {0, -1}, {1, 1}, {1, -1}, {2, 1}};
    for (int p = 0; p < 5; p++) {
        int r = rows[p][0];
        float sign = (float)rows[p][1];
        float len = 0.f;
        for (int k = 0; k < 4; k++) {
            plane[p][k] = mvp[k * 4 + 3] + sign * mvp[k * 4 + r];
            if (k < 3)
                len += plane[p][k] * plane[p][k];
        }
        len = sqrtf(len);
        for (int k = 0; k < 4; k++)
            plane[p][k] = len > 0.f ? plane[p][k] / len : 0.f;
    }
}

static bool sphere_visible(const Frustum *fr, float x, float y, float z, float radius)
{
    for (int p = 0; p < 5; p++) {
        const float *n = fr->plane[p];
        if (n[0] * x + n[1] * y + n[2] * z + n[3] < -radius)
            return false;
    }
    return true;
}

/* Opcode 28 projects one radius. Keep the ring in the same plane
 * as a bitmap at that center. */
static void draw_circles(const MeshCircle *circles, int count, SpriteView view,
                         const float mvp[16], const float eye[3], int viewport_h, int wire)
{
    /* All of them in one draw: the island alone keeps tens of
     * thousands of circles around the eye, and a draw call each costs
     * many milliseconds. Those outside the frustum are left out, and a
     * small one is drawn with fewer sides. A filled ring is a fan of
     * sides - 2 triangles, a wire ring a line segment per side. */
    enum { STEPS = 16, FILLED = (STEPS - 2) * 3, WIRED = STEPS * 2 };
    static float unit[STEPS][2];
    static int unit_ready;
    static float *buf;
    static int cap;
    if (count <= 0)
        return;
    if (!unit_ready) {
        for (int step = 0; step < STEPS; step++) {
            float angle = 6.2831853f * (float)step / (float)STEPS;
            unit[step][0] = cosf(angle);
            unit[step][1] = sinf(angle);
        }
        unit_ready = 1;
    }
    int per = wire ? WIRED : FILLED;
    if (count > INT_MAX / per)
        return;
    int need = count * per;
    if (need > cap) {
        int next = cap ? cap : 4096;
        while (next < need)
            next = next > INT_MAX / 2 ? need : next * 2;
        float *grown = realloc(buf, (size_t)next * 6 * sizeof(float));
        if (!grown)
            return;
        buf = grown;
        cap = next;
    }
    Frustum fr;
    frustum_planes(&fr, mvp);
    /* Pixels per foot at unit depth, from row 1. */
    float row1 = sqrtf(mvp[1] * mvp[1] + mvp[5] * mvp[5] + mvp[9] * mvp[9]);
    /* Both eyes must pick the same ring, even with asymmetric frusta. */
    float px_scale = view.head ? view.head->px_scale : row1 * 0.5f * (float)viewport_h;
    /* Pack one-pixel markers from the far end of the same buffer. */
    int n = 0, points = 0;
    for (int i = 0; i < count; i++) {
        const MeshCircle *circle = &circles[i];
        float cx = circle->x - eye[0], cy = circle->y - eye[1], cz = circle->z - eye[2];
        if (!sphere_visible(&fr, cx, cy, cz, circle->radius))
            continue;
        if (!circle->radius) {
            float *v = buf + (size_t)(need - ++points) * 6;
            v[0] = circle->x;
            v[1] = circle->y;
            v[2] = circle->z;
            v[3] = circle->r;
            v[4] = circle->g;
            v[5] = circle->b;
            continue;
        }
        SpriteAxes axes = sprite_axes(view, cx, cy, cz);
        float w = view.head ? axes.distance :
                  mvp[3] * cx + mvp[7] * cy + mvp[11] * cz + mvp[15];
        int stride = 1;
        if (w > circle->radius) {
            float px = circle->radius * px_scale / w;
            stride = px < 2.f ? 4 : px < 6.f ? 2 : 1;
        }
        int sides = STEPS / stride;
        float ring[STEPS][6];
        for (int k = 0; k < sides; k++) {
            float c = unit[k * stride][0] * circle->radius;
            float s = unit[k * stride][1] * circle->radius;
            float *v = ring[k];
            v[0] = circle->x + c * axes.right[0] + s * axes.up[0];
            v[1] = circle->y + c * axes.right[1] + s * axes.up[1];
            v[2] = circle->z + c * axes.right[2] + s * axes.up[2];
            v[3] = circle->r;
            v[4] = circle->g;
            v[5] = circle->b;
        }
        float *out = buf + (size_t)n * 6;
        if (wire) {
            for (int k = 0; k < sides; k++) {
                memcpy(out, ring[k], sizeof ring[0]);
                memcpy(out + 6, ring[(k + 1) % sides], sizeof ring[0]);
                out += 12;
            }
            n += sides * 2;
        } else {
            for (int k = 1; k < sides - 1; k++) {
                memcpy(out, ring[0], sizeof ring[0]);
                memcpy(out + 6, ring[k], sizeof ring[0]);
                memcpy(out + 12, ring[k + 1], sizeof ring[0]);
                out += 18;
            }
            n += (sides - 2) * 3;
        }
    }
    if (n) {
        bind_vertices(buf, n, 3);
        glDrawArrays(wire ? GL_LINES : GL_TRIANGLES, 0, n);
    }
    if (points) {
        bind_vertices(buf + (size_t)(need - points) * 6, points, 3);
        glDrawArrays(GL_POINTS, 0, points);
    }
}

/* One 24-bit window step, as a subtraction from NDC z. Lines are not
 * filled, so polygon offset does not move them. They take one step
 * more than the models they belong to. */
#define DEPTH_STEP (1.f / 8388608.f)

/* Half the width of a model's lines and strokes in world feet. The
 * game draws every line one pixel wide at any distance, which at high
 * resolutions makes the wires of a far plane fat and those of a near
 * one hairlines. A width in the world grows and shrinks with the model
 * instead. It is one 320x200 pixel at the default camera zoom (a
 * 256-pixel focal length) when the model is at the viewer's starting
 * distance, 2.4 times its radius: about 0.12 feet for a plane and half
 * a foot for a bridge's road stripes. Lines never get thinner than a
 * screen pixel, so far ones stay visible. */
static float line_half_width(const Mesh *mesh)
{
    return mesh->radius * 2.4f / 256.f * 0.5f;
}

/* GLES 2 has no polygon mode. Each triangle becomes its three edges.
 * The buffer is reused after the draw copies it. */
static void draw_colored(const float *xyzrgb, int count, int wire)
{
    if (count <= 0 || !xyzrgb)
        return;
    if (!wire) {
        bind_vertices(xyzrgb, count, 3);
        glDrawArrays(GL_TRIANGLES, 0, count);
        return;
    }
    static float *edges;
    static int cap;
    int tris = count / 3;
    int need = tris * 6;
    if (need > cap) {
        int next = cap ? cap : 4096;
        while (need > next)
            next *= 2;
        float *grown = realloc(edges, (size_t)next * 6 * sizeof(float));
        if (!grown)
            return;
        edges = grown;
        cap = next;
    }
    int out = 0;
    for (int t = 0; t < tris; t++) {
        const float *tri = xyzrgb + t * 18;
        for (int e = 0; e < 3; e++) {
            const float *a = tri + e * 6;
            const float *b = tri + ((e + 1) % 3) * 6;
            memcpy(edges + out * 6, a, 6 * sizeof(float));
            memcpy(edges + (out + 1) * 6, b, 6 * sizeof(float));
            out += 2;
        }
    }
    bind_vertices(edges, out, 3);
    glDrawArrays(GL_LINES, 0, out);
}

static bool reserve_colored(float **buffer, int *capacity, int need)
{
    if (need <= *capacity)
        return true;
    int next = SDL_max(need, *capacity ? *capacity * 2 : 4096);
    float *grown = realloc(*buffer, (size_t)next * 6 * sizeof(float));
    if (!grown)
        return false;
    *buffer = grown;
    *capacity = next;
    return true;
}

/* Appends GL_LINES pairs of xyzrgb vertices to a triangle buffer as
 * ribbons facing the eye at the origin, or the sun when casting a
 * shadow so the ribbon can't turn edge-on to the light as the camera
 * moves. Wide GL lines are optional in GLES2, and many drivers clamp
 * them to one pixel. A ribbon is half wide on each side, or half a
 * screen pixel when that is wider. The pixel argument
 * is the height of one screen pixel at unit distance. Each end is
 * pushed out by half a screen pixel so the lines of a polyline meet at
 * the corners. */
static void append_wide_lines(float **buffer, int *count, int *capacity,
                              const float *lines, int nverts, float pixel, float half,
                              bool shadow)
{
    if (!reserve_colored(buffer, capacity, *count + nverts / 2 * 6))
        return;
    float *tris = *buffer;
    int out = *count;
    for (int i = 0; i + 1 < nverts; i += 2) {
        const float *a = lines + i * 6, *b = lines + (i + 1) * 6;
        float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        float length = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (length <= 0.f)
            continue;
        for (int k = 0; k < 3; k++)
            d[k] /= length;
        float facing[3];
        for (int k = 0; k < 3; k++)
            facing[k] = shadow ? sun_light[k] : (a[k] + b[k]) * 0.5f;
        float side[3] = {
            d[1] * facing[2] - d[2] * facing[1],
            d[2] * facing[0] - d[0] * facing[2],
            d[0] * facing[1] - d[1] * facing[0],
        };
        float side_len = sqrtf(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
        if (side_len <= 0.f)
            continue; /* Seen end on. */
        for (int k = 0; k < 3; k++)
            side[k] /= side_len;
        float ea = 0.5f * pixel * sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        float eb = 0.5f * pixel * sqrtf(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
        float ha = fmaxf(half, ea);
        float hb = fmaxf(half, eb);
        float p[4][6];
        for (int k = 0; k < 3; k++) {
            p[0][k] = a[k] - d[k] * ea + side[k] * ha;
            p[1][k] = a[k] - d[k] * ea - side[k] * ha;
            p[2][k] = b[k] + d[k] * eb - side[k] * hb;
            p[3][k] = b[k] + d[k] * eb + side[k] * hb;
            p[0][k + 3] = p[1][k + 3] = a[k + 3];
            p[2][k + 3] = p[3][k + 3] = b[k + 3];
        }
        static const int order[6] = {0, 1, 2, 0, 2, 3};
        for (int v = 0; v < 6; v++)
            memcpy(tris + (out++) * 6, p[order[v]], 6 * sizeof(float));
    }
    *count = out;
}

/* Draws ribbons from append_wide_lines. The polygon offset is turned
 * off. The caller sets u_depth_bias and chooses the next offset
 * explicitly, so there is no need to query WebGL state here. */
static void draw_wide_lines(const float *tris, int count)
{
    if (!count)
        return;
    glDisable(GL_POLYGON_OFFSET_FILL);
    bind_vertices(tris, count, 3);
    glDrawArrays(GL_TRIANGLES, 0, count);
}

/* Negative polygon offset pulls toward the camera. One scale of steps
 * covers the terrain and the models. Base terrain stays at zero, and a
 * patch or polygon that lies on an earlier one takes one more step.
 * Models start one step past the highest terrain rank, since the game
 * paints them after the ground. The factor follows the steps, so a
 * grazing decal still wins, and it stays small enough that a wing does
 * not step through a pylon. Models share the steps. The aircraft is
 * drawn after the island, so an equal depth still prefers it. */
static void painter_offset(int steps)
{
    if (steps <= 0) {
        glDisable(GL_POLYGON_OFFSET_FILL);
        return;
    }
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-(float)steps, -(float)steps);
}

/* The model viewer's K colors each draw by its offset steps, so a
 * tie between two polygons on one step shows as one flat color. */
static int tint_steps;

/* Debug overrides for the film. The game draws no camera props in a
 * film, and it casts a shadow only for objects with flag bit 2. */
static int show_cameras;
static int all_shadows;

/* The film's haze, on by default: the menu's switch and --haze. */
static int haze_on = 1;
static float haze_feet = HAZE_DEFAULT;

static int ao_on;
static int dither_on;
static int shadow_volumes = 1;

/* The ground speckles, on by default: the menu's switch and --speckles. */
static int speckles_on = 1;
static float speckle_feet = SPECKLE_DEFAULT;

static void tint_triangles(float *xyzrgb, int count, int steps)
{
    static const float hue[8][3] = {
        {0.25f, 0.45f, 1.f}, {0.2f, 0.9f, 0.3f}, {1.f, 0.85f, 0.2f}, {1.f, 0.3f, 0.25f},
        {0.85f, 0.35f, 1.f}, {0.2f, 0.95f, 0.95f}, {1.f, 0.6f, 0.2f}, {1.f, 1.f, 1.f},
    };
    const float *h = hue[(steps < 0 ? 0 : steps) & 7];
    for (int i = 0; i < count; i++) {
        float *c = xyzrgb + i * 6 + 3;
        float grey = 0.4f + 0.6f * (3.f * c[0] + 4.f * c[1] + c[2]) / 8.f;
        c[0] = h[0] * grey;
        c[1] = h[1] * grey;
        c[2] = h[2] * grey;
    }
}

/* Whether triangle t lies in the plane of triangle r, with the same
 * front. The slack grows with r's size, since the mesh snaps each
 * point to integer units, and with its distance from the origin for
 * the rounding of world coordinates. */
static int same_plane(const float *r, const float *t)
{
    float ux = r[6] - r[0], uy = r[7] - r[1], uz = r[8] - r[2];
    float vx = r[12] - r[0], vy = r[13] - r[1], vz = r[14] - r[2];
    float n[3] = {uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx};
    float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len <= 0.f)
        return 0;
    for (int k = 0; k < 3; k++)
        n[k] /= len;
    float edge = fmaxf(sqrtf(ux * ux + uy * uy + uz * uz), sqrtf(vx * vx + vy * vy + vz * vz));
    float far = fmaxf(fmaxf(fabsf(r[0]), fabsf(r[1])), fabsf(r[2]));
    float slack = 0.01f * edge + 1e-5f * far;
    for (int i = 0; i < 3; i++) {
        const float *p = t + i * 6;
        float d = n[0] * (p[0] - r[0]) + n[1] * (p[1] - r[1]) + n[2] * (p[2] - r[2]);
        if (fabsf(d) > slack)
            return 0;
    }
    float tu[3] = {t[6] - t[0], t[7] - t[1], t[8] - t[2]};
    float tv[3] = {t[12] - t[0], t[13] - t[1], t[14] - t[2]};
    float tn[3] = {tu[1] * tv[2] - tu[2] * tv[1], tu[2] * tv[0] - tu[0] * tv[2],
                   tu[0] * tv[1] - tu[1] * tv[0]};
    return n[0] * tn[0] + n[1] * tn[1] + n[2] * tn[2] > 0.f;
}

/* Draws the last painter rank. It holds every polygon that lies on
 * three or more earlier ones, such as the dozens of overlapping fans
 * of a flat cloud (3F10), and offset steps cannot keep them apart. A
 * run of consecutive triangles in one plane is drawn in paint order
 * without depth writes, so each one covers the earlier ones as in
 * the game, and then once more into the depth buffer alone. Other
 * geometry still hides a run, and a run still hides what comes
 * after it. */
static void draw_stacked(const float *xyzrgb, int count)
{
    int tris = count / 3;
    GLboolean mask[4];
    bool saved = false;
    bind_vertices(xyzrgb, count, 3);
    for (int start = 0; start < tris;) {
        const float *ref = xyzrgb + start * 18;
        int end = start + 1;
        while (end < tris && same_plane(ref, xyzrgb + end * 18))
            end++;
        if (end - start == 1) {
            glDrawArrays(GL_TRIANGLES, start * 3, 3);
        } else {
            /* Keep this eye's anaglyph mask for later draws and shadows. */
            if (!saved) {
                glGetBooleanv(GL_COLOR_WRITEMASK, mask);
                saved = true;
            }
            glDepthMask(GL_FALSE);
            glDrawArrays(GL_TRIANGLES, start * 3, (end - start) * 3);
            glDepthMask(GL_TRUE);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glDrawArrays(GL_TRIANGLES, start * 3, (end - start) * 3);
            glColorMask(mask[0], mask[1], mask[2], mask[3]);
        }
        start = end;
    }
}

/* WebGL retains the two winding batches of each scenery layer for
 * subsequent eyes and occlusion passes. The last, stacked rank still
 * needs its CPU triangles for the coplanarity tests. */
typedef struct {
    GLuint buffer[2], stream;
    bool uploaded;
} Layer;

/* Keep paint order within each winding. Wireframe uses only the first
 * batch and retains the original order across windings as well. */
typedef struct {
    float *verts[2];
    int count[2], cap[2];
    bool tinted;
} Faces;

static void clear_faces(Faces *faces)
{
    faces->count[0] = faces->count[1] = 0;
    faces->tinted = false;
}

static bool reserve_faces(Faces *faces, int side, int vertices)
{
    return reserve_colored(&faces->verts[side], &faces->cap[side], faces->count[side] + vertices);
}

SDL_FORCE_INLINE float *next_triangle(Faces *faces, int side)
{
    if (!reserve_faces(faces, side, 3))
        return NULL;
    float *v = faces->verts[side] + faces->count[side] * 6;
    faces->count[side] += 3;
    return v;
}

SDL_FORCE_INLINE int triangle_side(const float *a, const float *b, const float *c,
                                   float ex, float ey, float ez)
{
    float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
    float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
    float nx = uy * vz - uz * vy;
    float ny = uz * vx - ux * vz;
    float nz = ux * vy - uy * vx;
    float cx = (a[0] + b[0] + c[0]) / 3.f - ex;
    float cy = (a[1] + b[1] + c[1]) / 3.f - ey;
    float cz = (a[2] + b[2] + c[2]) / 3.f - ez;
    return nx * cx + ny * cy + nz * cz > 0.f;
}

/* A wing is two polygons on one plane, with opposite windings. The
 * side whose winding faces the camera keeps the rank offset. The
 * other sits two depth units farther, so it does not show through. */
static void draw_layered(Faces *faces, int steps, int stacked, int wire, Layer *layer)
{
    if (!faces->count[0] && !faces->count[1])
        return;
    if (wire) {
        draw_colored(faces->verts[0], faces->count[0], 1);
        return;
    }
    if (layer && !layer->stream)
        layer = NULL;
    for (int side = 1; side >= 0; side--) {
        int n = faces->count[side];
        if (!n)
            continue;
        float *v = faces->verts[side];
        if (tint_steps && !faces->tinted)
            tint_triangles(v, n, steps);
        if (side) {
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(steps > 0 ? -(float)(steps - 1) : 0.f, -(float)steps + 2.f);
        } else {
            painter_offset(steps);
        }
        if (stacked) {
            draw_stacked(v, n);
        } else {
            if (layer)
                glBindBuffer(GL_ARRAY_BUFFER, layer->buffer[side]);
            bind_vertices(layer && layer->uploaded ? NULL : v, n, 3);
            glDrawArrays(GL_TRIANGLES, 0, n);
        }
    }
    faces->tinted = tint_steps;
    if (layer) {
        layer->uploaded = true;
        glBindBuffer(GL_ARRAY_BUFFER, layer->stream);
    }
}

/* Terrain is already in world coordinates. Its winding uses the same
 * eye that the vertex shader subtracts. */
static void draw_ground(const float *ground, int count, int rank, int wire,
                        float ex, float ey, float ez)
{
    if (wire) {
        draw_colored(ground, count, 1);
        return;
    }
    static Faces faces;
    clear_faces(&faces);
    for (int i = 0; i < count; i += 3) {
        const float *v = ground + i * 6;
        int side = triangle_side(v, v + 6, v + 12, ex, ey, ez);
        float *dst = next_triangle(&faces, side);
        if (!dst)
            return;
        memcpy(dst, v, 18 * sizeof(float));
    }
    draw_layered(&faces, rank, rank == MESH_PAINTER_RANKS - 1, 0, NULL);
}

/* Opcode 38 keeps the high word of normal · light, clamps it, and
 * negates it. A negative dot is the side facing the sun and becomes
 * a positive shade. Opcodes 36, 37, and 40 then shift by 1. Opcodes
 * 77 and 78 shift by 2. The high byte of a positive result is added
 * to the base index. Opcodes 36, 37, and 77 also subtract 2 from that
 * byte when the base is 16, and drop the shade if the byte goes
 * negative. The light is sun_light, the direction 6f33 gives the
 * film's time of day. */
static int shade_index(int nx, int ny, int nz, int shift, int base, int bias)
{
    const int lx = sun_light[0], ly = sun_light[1], lz = sun_light[2];
    int64_t dot = (int64_t)nx * lx + (int64_t)ny * ly + (int64_t)nz * lz;
    int hi = (int)(dot >> 16);
    if (hi > 0x3fff)
        hi = 0x3fff;
    if (hi < -0x3fff)
        hi = -0x3fff;
    int shade = -hi;
    if (shift > 0)
        shade >>= shift;
    if (shade < 0)
        shade = 0;
    int step = shade >> 8;
    if (bias && base == 16) {
        step -= 2;
        if (step < 0)
            step = 0;
    }
    int index = base + step;
    if (index > 239)
        index = 239;
    if (index < 0)
        index = 0;
    return index;
}

static int clamp_i16(float value)
{
    int n = (int)lroundf(value);
    if (n > 32767)
        return 32767;
    if (n < -32768)
        return -32768;
    return n;
}

SDL_FORCE_INLINE void place_point(const ObjectRotation *rotation, const float *s, float *v,
                                  float ox, float oy, float oz)
{
    rotate_point(rotation, s[0], s[1], s[2], &v[0], &v[1], &v[2]);
    v[0] += ox;
    v[1] += oy;
    v[2] += oz;
}

static int place_lines(float **buffer, int *capacity, const Mesh *mesh,
                       const ObjectRotation *rotation, float ox, float oy, float oz)
{
    if (mesh->line_verts > *capacity) {
        float *grown = realloc(*buffer, (size_t)mesh->line_verts * 6 * sizeof(float));
        if (!grown)
            return 0;
        *buffer = grown;
        *capacity = mesh->line_verts;
    }
    for (int i = 0; i < mesh->line_verts; i++) {
        const float *s = mesh->line_xyzrgb + i * 6;
        float *v = *buffer + i * 6;
        place_point(rotation, s, v, ox, oy, oz);
        memcpy(v + 3, s + 3, 3 * sizeof(float));
    }
    return mesh->line_verts;
}

/* The color of a vertex under sun_light. rgb is the one stored in the mesh. */
SDL_FORCE_INLINE void shade_vertex(const MeshLight *l, const ObjectRotation *rotation,
                                   const float *rgb, float *out)
{
    if (l->shift) {
        int nx = l->nx, ny = l->ny, nz = l->nz;
        if (rotation) {
            float x, y, z;
            rotate_point(rotation, nx, ny, nz, &x, &y, &z);
            nx = clamp_i16(x);
            ny = clamp_i16(y);
            nz = clamp_i16(z);
        }
        if (mesh_vertex_color(shade_index(nx, ny, nz, l->shift, l->base, l->bias), out))
            return;
    }
    memcpy(out, rgb, 3 * sizeof(float));
}

/* Route triangles straight to their winding batch while their placed
 * coordinates are still in hand. Both eyes use the same batches. */
SDL_FORCE_INLINE void append_faces(Faces *faces, int wire, const float *source, int vertices,
                                   const MeshLight *light, const uint8_t *facing,
                                   const ObjectRotation *rotation, float ox, float oy, float oz)
{
    /* Either winding can receive the entire run. Reserve once so
     * placing a triangle only has to advance its output pointer. */
    if (!reserve_faces(faces, 0, vertices) ||
        (!wire && !reserve_faces(faces, 1, vertices)))
        return;
    float *front = faces->verts[0] + faces->count[0] * 6;
    float *back = wire ? NULL : faces->verts[1] + faces->count[1] * 6;
    for (int p = 0; p < vertices; p += 3) {
        const MeshLight *face = light ? &light[p + 2] : NULL;
        if (face && face->facing && (!facing || !facing[face->facing - 1]))
            continue;
        const float *s = source + p * 6;
        float a[3], b[3], c[3];
        place_point(rotation, s, a, ox, oy, oz);
        place_point(rotation, s + 6, b, ox, oy, oz);
        place_point(rotation, s + 12, c, ox, oy, oz);
        if (face && !face->facing && face->sided) {
            float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
            float wx = c[0] - a[0], wy = c[1] - a[1], wz = c[2] - a[2];
            float nx = uy * wz - uz * wy;
            float ny = uz * wx - ux * wz;
            float nz = ux * wy - uy * wx;
            if (nx * a[0] + ny * a[1] + nz * a[2] >= 0.f)
                continue;
        }
        float *t;
        if (!wire && triangle_side(a, b, c, 0, 0, 0)) {
            t = back;
            back += 18;
        } else {
            t = front;
            front += 18;
        }
        memcpy(t, a, sizeof a);
        memcpy(t + 6, b, sizeof b);
        memcpy(t + 12, c, sizeof c);
        /* Most island triangles use facing tests without shading. */
        if (!light || (!light[p].shift && !light[p + 1].shift && !light[p + 2].shift)) {
            memcpy(t + 3, s + 3, 3 * sizeof(float));
            memcpy(t + 9, s + 9, 3 * sizeof(float));
            memcpy(t + 15, s + 15, 3 * sizeof(float));
            continue;
        }
        for (int k = 0; k < 3; k++)
            shade_vertex(&light[p + k], rotation, s + k * 6 + 3, t + k * 6 + 3);
    }
    faces->count[0] = (int)((front - faces->verts[0]) / 6);
    if (!wire)
        faces->count[1] = (int)((back - faces->verts[1]) / 6);
}

/* Runs the mesh's facing tests for one placed instance. Entry i is 1
 * when the code that test guards runs, which needs every enclosing
 * test to pass too. The result is valid until the next call. */
SDL_FORCE_INLINE const uint8_t *facing_tests(const Mesh *mesh, const ObjectRotation *rotation,
                                             float ox, float oy, float oz)
{
    static uint8_t *result;
    static int capacity;
    if (!mesh->facing_count)
        return NULL;
    if (mesh->facing_count > capacity) {
        uint8_t *grown = realloc(result, (size_t)mesh->facing_count);
        if (!grown)
            return NULL;
        result = grown;
        capacity = mesh->facing_count;
    }
    for (int i = 0; i < mesh->facing_count; i++) {
        const MeshFacing *test = &mesh->facing[i];
        if (test->parent && test->parent <= i && !result[test->parent - 1]) {
            result[i] = 0;
            continue;
        }
        /* Sibling outcomes are complementary only under a visible parent. */
        if (test->opposite) {
            result[i] = !result[i - test->opposite];
            continue;
        }
        float q[9];
        place_point(rotation, test->p, q, ox, oy, oz);
        place_point(rotation, test->p + 3, q + 3, ox, oy, oz);
        place_point(rotation, test->p + 6, q + 6, ox, oy, oz);
        float ux = q[3] - q[0], uy = q[4] - q[1], uz = q[5] - q[2];
        float wx = q[6] - q[0], wy = q[7] - q[1], wz = q[8] - q[2];
        float nx = uy * wz - uz * wy;
        float ny = uz * wx - ux * wz;
        float nz = ux * wy - uy * wx;
        int front = nx * q[0] + ny * q[1] + nz * q[2] < 0.f;
        result[i] = front == test->front;
    }
    return result;
}

/* Keep the strip corners at fixed offsets so the compiler can keep
 * their coordinates in registers through the winding test and copy. */
SDL_FORCE_INLINE bool stroke_triangle(Faces *faces, int wire, const float *rgb,
                                      const float *a, const float *b, const float *c)
{
    int side = !wire && triangle_side(a, b, c, 0, 0, 0);
    float *out = next_triangle(faces, side);
    if (!out)
        return false;
    memcpy(out, a, 3 * sizeof(float));
    memcpy(out + 3, rgb, 3 * sizeof(float));
    memcpy(out + 6, b, 3 * sizeof(float));
    memcpy(out + 9, rgb, 3 * sizeof(float));
    memcpy(out + 12, c, 3 * sizeof(float));
    memcpy(out + 15, rgb, 3 * sizeof(float));
    return true;
}

/* Widens each stroke of a placed mesh into a strip as wide as a model
 * line (see line_half_width) in the plane of the polygon under it, and appends its two
 * triangles to the buffer of the stroke's rank. The strip then gets
 * the same polygon offset as a decal on that rank and is drawn over
 * the decals it outlines. pixel is the height of one pixel at unit
 * distance. The eye is the origin, as in append_faces. */
static void append_strokes(Faces *faces, int wire,
                           const Mesh *mesh, const uint8_t *facing, int decal, int first_rank,
                           float pixel, const ObjectRotation *rotation,
                           float ox, float oy, float oz)
{
    for (int i = 0; i < mesh->stroke_count; i++) {
        const MeshStroke *stroke = &mesh->strokes[i];
        if (stroke->rank < first_rank)
            continue;
        if (stroke->facing && (!facing || !facing[stroke->facing - 1]))
            continue;
        float a[3], b[3], n[3];
        place_point(rotation, stroke->a, a, ox, oy, oz);
        place_point(rotation, stroke->b, b, ox, oy, oz);
        rotate_point(rotation, stroke->n[0], stroke->n[1], stroke->n[2],
                     &n[0], &n[1], &n[2]);
        /* Seen from behind its polygon, as the far side of a wing. */
        if (n[0] * a[0] + n[1] * a[1] + n[2] * a[2] >= 0.f)
            continue;
        float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        float length = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (length <= 0.f)
            continue;
        for (int k = 0; k < 3; k++)
            d[k] /= length;
        float side[3] = {
            n[1] * d[2] - n[2] * d[1],
            n[2] * d[0] - n[0] * d[2],
            n[0] * d[1] - n[1] * d[0],
        };
        float mid[3] = {(a[0] + b[0]) * 0.5f, (a[1] + b[1]) * 0.5f, (a[2] + b[2]) * 0.5f};
        float distance = sqrtf(mid[0] * mid[0] + mid[1] * mid[1] + mid[2] * mid[2]);
        if (distance <= 0.f)
            continue;
        /* A strip seen at a slant is foreshortened across its width.
         * Keep it at least a screen pixel wide on the screen, widening
         * it up to four times. */
        float across = (side[0] * mid[0] + side[1] * mid[1] + side[2] * mid[2]) / distance;
        float shown = sqrtf(fmaxf(0.f, 1.f - across * across));
        float half = fmaxf(line_half_width(mesh),
                           0.5f * pixel * distance / fmaxf(shown, 0.25f));
        /* Extend the ends so the strips of an outline meet at corners. */
        float p[4][3];
        for (int k = 0; k < 3; k++) {
            float s = side[k] * half, e = d[k] * half;
            p[0][k] = a[k] - e + s;
            p[1][k] = a[k] - e - s;
            p[2][k] = b[k] + e - s;
            p[3][k] = b[k] + e + s;
        }
        /* Wind the strip like its polygon, so it is the front side. */
        float u[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]};
        float v[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
        float wind = n[0] * (u[1] * v[2] - u[2] * v[1]) +
                     n[1] * (u[2] * v[0] - u[0] * v[2]) +
                     n[2] * (u[0] * v[1] - u[1] * v[0]);
        Faces *batch = &faces[decal ? 0 : stroke->rank];
        if (wind < 0.f) {
            if (!stroke_triangle(batch, wire, stroke->rgb, p[0], p[2], p[1]) ||
                !stroke_triangle(batch, wire, stroke->rgb, p[0], p[3], p[2]))
                return;
        } else {
            if (!stroke_triangle(batch, wire, stroke->rgb, p[0], p[1], p[2]) ||
                !stroke_triangle(batch, wire, stroke->rgb, p[0], p[2], p[3]))
                return;
        }
    }
}

typedef struct {
    float *verts;
    int count, capacity;
} FlatShadows;

/* The original player drops the entire posed mesh onto one height
 * under its origin. Project the line scratch buffer before widening
 * it, then return the ribbons to the island's world coordinates. */
static void append_flat_shadow(FlatShadows *out, const Mesh *mesh,
                               const ObjectRotation *rotation, const Sample *pose,
                               float *lines, int nlines, float pixel, float half,
                               float eye_x, float eye_y, float eye_z)
{
    if (!mesh->verts && !nlines)
        return;
    float ground = 0.f;
    island_ground(pose->x, pose->y, pose->z, &ground);
    ground += 0.4f;
    if (!reserve_colored(&out->verts, &out->capacity, out->count + mesh->verts))
        return;
    for (int i = 0; i < mesh->verts; i++) {
        float *v = out->verts + out->count++ * 6;
        place_point(rotation, mesh->xyzrgb + i * 6, v, pose->x, 0.f, pose->z);
        v[1] = ground;
        v[3] = v[4] = v[5] = 0.f;
    }
    for (int i = 0; i < nlines; i++) {
        float *v = lines + i * 6;
        v[1] = ground - eye_y;
        v[3] = v[4] = v[5] = 0.f;
    }
    int start = out->count;
    append_wide_lines(&out->verts, &out->count, &out->capacity,
                      lines, nlines, pixel, half, false);
    for (int i = start; i < out->count; i++) {
        float *v = out->verts + i * 6;
        v[0] += eye_x;
        v[1] += eye_y;
        v[2] += eye_z;
    }
}

/* RES polygons can be open sheets, duplicated with opposite winding,
 * or drawn by only one camera-facing branch. Treat each triangle as a
 * caster in its own right. The far cap of a directional shadow volume
 * collapses to a single homogeneous point at infinity. */
typedef struct {
    float x, y, z, w;
} ShadowVertex;

typedef struct {
    ShadowVertex *verts;
    int count, capacity;
} Shadows;

/* Opposite edges of adjacent caps would draw the same wall twice,
 * all the way to infinity. Cancel them before rasterizing. Keep the
 * signed multiplicity for edges shared by more than two triangles. */
typedef struct {
    int a, b, winding;
} ShadowEdge;

static void shadow_edge(ShadowEdge *edges, unsigned mask, unsigned hash,
                        const ShadowVertex *v, int a, int b)
{
    int sign = 1;
    if (memcmp(&v[a], &v[b], sizeof *v) > 0) {
        int tmp = a;
        a = b;
        b = tmp;
        sign = -1;
    }
    for (unsigned i = hash & mask; ; i = (i + 1) & mask) {
        ShadowEdge *edge = &edges[i];
        if (edge->a == edge->b) {
            *edge = (ShadowEdge){a, b, sign};
            return;
        }
        if (!memcmp(&v[a], &v[edge->a], sizeof *v) &&
            !memcmp(&v[b], &v[edge->b], sizeof *v)) {
            edge->winding += sign;
            return;
        }
    }
}

static void append_shadows(Shadows *out, const float *source, int vertices,
                           const ObjectRotation *rotation, float x, float y, float z)
{
    if (!vertices)
        return;
    /* At most one cap and three side triangles per input triangle. */
    int need = out->count + 4 * vertices;
    if (need > out->capacity) {
        int next = SDL_max(need, 2 * out->capacity);
        ShadowVertex *grown = realloc(out->verts, (size_t)next * sizeof *grown);
        if (!grown)
            return;
        out->verts = grown;
        out->capacity = next;
    }
    static ShadowEdge *edges;
    static int capacity;
    int size = 1;
    while (size < vertices * 2)
        size *= 2;
    if (size > capacity) {
        ShadowEdge *grown = realloc(edges, (size_t)size * sizeof *grown);
        if (!grown)
            return;
        edges = grown;
        capacity = size;
    }
    memset(edges, 0, (size_t)size * sizeof *edges);
    const ShadowVertex ray = {sun_light[0] / 32767.f, sun_light[1] / 32767.f,
                              sun_light[2] / 32767.f, 0.f};
    for (int i = 0; i < vertices; i += 3) {
        float p[3][3];
        for (int j = 0; j < 3; j++)
            place_point(rotation, source + (i + j) * 6, p[j], x, y, z);
        float ux = p[1][0] - p[0][0], uy = p[1][1] - p[0][1], uz = p[1][2] - p[0][2];
        float vx = p[2][0] - p[0][0], vy = p[2][1] - p[0][1], vz = p[2][2] - p[0][2];
        float dot = (uy * vz - uz * vy) * ray.x + (uz * vx - ux * vz) * ray.y +
                    (ux * vy - uy * vx) * ray.z;
        if (dot == 0.f)
            continue;
        /* Face the cap toward the sun so overlapping volumes add.
         * Start just inside the shadow to avoid shading the cap itself. */
        const float bias = 0.02f; /* feet along the light ray */
        unsigned hashes[3];
        for (int j = 0; j < 3; j++) {
            const float *a = p[dot > 0.f ? 2 - j : j];
            ShadowVertex *v = &out->verts[out->count + j];
            *v = (ShadowVertex){a[0] + bias * ray.x, a[1] + bias * ray.y,
                                a[2] + bias * ray.z, 1.f};
            hashes[j] = SDL_murmur3_32(v, sizeof *v, 0);
        }
        for (int j = 0; j < 3; j++) {
            int k = (j + 1) % 3;
            shadow_edge(edges, size - 1, hashes[j] ^ hashes[k],
                        out->verts, out->count + k, out->count + j);
        }
        out->count += 3;
    }
    for (int i = 0; i < size; i++) {
        ShadowEdge edge = edges[i];
        for (int j = 0; j < abs(edge.winding); j++) {
            out->verts[out->count++] = out->verts[edge.winding > 0 ? edge.a : edge.b];
            out->verts[out->count++] = out->verts[edge.winding > 0 ? edge.b : edge.a];
            out->verts[out->count++] = ray;
        }
    }
}

typedef struct {
    SDL_Window *window;
    SDL_GLContext context;
    /* Ground decals, then all scenery ranks except the stacked one. */
    Layer layers[MESH_PAINTER_RANKS];
    GLuint vertex_buffer, sky_dome;
    bool pooled; /* Draws the scenery from the buffers below, see SceneryVertex */
    GLuint pool, pool_index;
    GLint pixel;
    GLuint shadow_program;
    GLint shadow_mvp;
    GLuint program;
    GLint mvp, cut, eye, bias, sat, bri, glow_bri, time_colors, textured;
    GLint haze_mode, haze_unit, haze_density, haze_eye, haze_color, sky_ray;
    GLint ao, depth, samples, rect, rays;
    GLuint ao_frame, ao_texture[2], ao_buffer;
    int ao_width, ao_height;
    GLint dither;
    GLint speckle, spk_eye, spk_px, spk_dot, spk_reach;
} Gl;

_Static_assert(MESH_TIME_COLORS == 31, "u_time_colors in vertex_src");

static void use_grade(const Gl *gl, const Grade *g)
{
    glUniform1f(gl->sat, g->sat);
    glUniform1f(gl->bri, g->bri);
    glUniform1f(gl->glow_bri, g->glow_bri);
    glUniform4fv(gl->time_colors, MESH_TIME_COLORS, &g->pal[0][0]);
}

/* Index 255, the HUD, and the menu are outside the graded table. */
static void ungraded(const Gl *gl)
{
    glUniform1f(gl->sat, 1.f);
    glUniform1f(gl->bri, 1.f);
    glUniform1f(gl->glow_bri, 1.f);
}

/* 3 means the GL context could not be created, so the caller may
 * retry under Xvfb. A capture uses a fixed 640x480 window. OpenXR
 * runtimes take desktop OpenGL, not GLES. A compatibility context
 * runs the same GLES2 calls and client-side vertex arrays. */
static int gl_open(Gl *gl, const char *title, int capturing, int desktop, bool embedded)
{
    memset(gl, 0, sizeof *gl);
#ifdef __EMSCRIPTEN__
    SDL_SetHint(SDL_HINT_EMSCRIPTEN_ASYNCIFY, "0");
    SDL_SetHint(SDL_HINT_EMSCRIPTEN_KEYBOARD_ELEMENT, "#canvas");
#endif
    if (!embedded && !SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "%s\n", SDL_GetError());
        return 3;
    }
    if (desktop) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    } else {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    }
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    int window_w = capturing ? 640 : 960;
    int window_h = capturing ? 480 : 540;
    SDL_WindowFlags flags = SDL_WINDOW_OPENGL;
    if (embedded)
        flags |= SDL_WINDOW_HIDDEN;
    if (!capturing)
        flags |= SDL_WINDOW_RESIZABLE;
    SDL_Window *window = SDL_CreateWindow(title, window_w, window_h, flags);
    if (!window) {
        fprintf(stderr, "%s\n", SDL_GetError());
        if (!embedded)
            SDL_Quit();
        return 3;
    }
    SDL_GLContext context = SDL_GL_CreateContext(window);
    if (!context) {
        fprintf(stderr, "%s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        if (!embedded)
            SDL_Quit();
        return 3;
    }
    if (!capturing)
        SDL_GL_SetSwapInterval(1);
    report_video(window);

    GLuint program = link_program(vertex_src, fragment_src);
    gl->shadow_program = link_program(
        "#version 100\n"
        "attribute vec4 a_pos; uniform mat4 u_mvp;\n"
        "void main() { gl_Position = u_mvp * a_pos; }\n",
        "#version 100\n"
        "void main() { gl_FragColor = vec4(1.0); }\n");
    if (!program || !gl->shadow_program) {
        SDL_GL_DestroyContext(context);
        SDL_DestroyWindow(window);
        return 1;
    }
    gl->shadow_mvp = glGetUniformLocation(gl->shadow_program, "u_mvp");
    gl->window = window;
    gl->context = context;
#ifdef __EMSCRIPTEN__
    glGenBuffers(1, &gl->vertex_buffer);
    glBindBuffer(GL_ARRAY_BUFFER, gl->vertex_buffer);
    for (int i = 0; i < MESH_PAINTER_RANKS; i++)
        glGenBuffers(2, gl->layers[i].buffer);
#else
    gl->pooled = desktop || SDL_GL_ExtensionSupported("GL_OES_element_index_uint");
#endif
    gl->program = program;
    gl->mvp = glGetUniformLocation(program, "u_mvp");
    gl->cut = glGetUniformLocation(program, "u_cut");
    gl->eye = glGetUniformLocation(program, "u_eye");
    gl->pixel = glGetUniformLocation(program, "u_pixel");
    gl->bias = glGetUniformLocation(program, "u_depth_bias");
    gl->sat = glGetUniformLocation(program, "u_sat");
    gl->bri = glGetUniformLocation(program, "u_bri");
    gl->glow_bri = glGetUniformLocation(program, "u_glow_bri");
    gl->time_colors = glGetUniformLocation(program, "u_time_colors");
    gl->textured = glGetUniformLocation(program, "u_textured");
    gl->haze_mode = glGetUniformLocation(program, "u_haze_mode");
    gl->haze_unit = glGetUniformLocation(program, "u_haze_unit");
    gl->haze_density = glGetUniformLocation(program, "u_haze_density");
    gl->haze_eye = glGetUniformLocation(program, "u_haze_eye");
    gl->haze_color = glGetUniformLocation(program, "u_haze_color");
    gl->sky_ray = glGetUniformLocation(program, "u_sky_ray");
    gl->speckle = glGetUniformLocation(program, "u_speckle");
    gl->spk_eye = glGetUniformLocation(program, "u_spk_eye");
    gl->spk_px = glGetUniformLocation(program, "u_spk_px");
    gl->spk_dot = glGetUniformLocation(program, "u_spk_dot");
    gl->ao = glGetUniformLocation(program, "u_ao");
    gl->samples = glGetUniformLocation(program, "u_samples");
    gl->depth = glGetUniformLocation(program, "u_depth");
    gl->rect = glGetUniformLocation(program, "u_rect");
    gl->rays = glGetUniformLocation(program, "u_rays");
    gl->dither = glGetUniformLocation(program, "u_dither");
    gl->spk_reach = glGetUniformLocation(program, "u_spk_reach");
    return 0;
}

static void gl_close(Gl *gl)
{
#ifdef __EMSCRIPTEN__
    for (int i = 0; i < MESH_PAINTER_RANKS; i++)
        glDeleteBuffers(2, gl->layers[i].buffer);
    glDeleteBuffers(1, &gl->vertex_buffer);
#endif
    SDL_GL_DestroyContext(gl->context);
    SDL_DestroyWindow(gl->window);
    SDL_Quit();
}

/* Ground decals share one buffer so later placements cover earlier
 * ones, including their strokes. Other surfaces keep their depth ranks,
 * and those below first_rank are left out.
 * Inline the placement loop so the compiler can remove all rotation
 * math from the scenery path, where rotation is always NULL. */
SDL_FORCE_INLINE void append_surfaces(Faces *faces, int wire, const Mesh *mesh,
                                      int decal, int first_rank, float pixel,
                                      const ObjectRotation *rotation,
                                      float ox, float oy, float oz)
{
    const uint8_t *facing = facing_tests(mesh, rotation, ox, oy, oz);
    int begin = 0;
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        int n = mesh->rank_verts[rank];
        int slot = decal ? 0 : rank;
        if (n && rank >= first_rank)
            append_faces(&faces[slot], wire, mesh->xyzrgb + begin * 6, n,
                         mesh->light ? mesh->light + begin : NULL,
                         facing, rotation, ox, oy, oz);
        begin += n;
    }
    if (mesh->stroke_count)
        append_strokes(faces, wire, mesh, facing, decal, first_rank, pixel, rotation, ox, oy, oz);
}

/* Right dot (up cross forward) is positive for the game's mirrored
 * camera basis and negative for a conventional look() camera. */
static float view_side(const float *view)
{
    float r[3] = {view[0], view[4], view[8]};
    float u[3] = {view[1], view[5], view[9]};
    float f[3] = {-view[2], -view[6], -view[10]};
    float det = r[0] * (u[1] * f[2] - u[2] * f[1]) - r[1] * (u[0] * f[2] - u[2] * f[0]) +
                r[2] * (u[0] * f[1] - u[1] * f[0]);
    return det > 0.f ? 1.f : -1.f;
}

/* Scenery never moves, and most of it is strokes, such as the furrows
 * of the fields: a view can have a hundred thousand. So each placement
 * stays in a vertex buffer from when it is first seen, and the vertex
 * shader places it and widens its strokes. A view only picks indices.
 *
 * A stroke has four corners. out points away from its other end and
 * side across it, both as parts of 32767. half is that of
 * line_half_width, and reach is half the length. All are zero in a
 * polygon. */
typedef struct {
    float pos[3], origin[3], rgb[3];
    int16_t out[4], side[4];
    float half, reach;
} SceneryVertex;

/* Consecutive triangles of a mesh that are drawn under the same
 * conditions. Vertices count from the first of the placement. Strokes
 * and the triangles of a polygon opcode show from the front only. */
typedef struct SceneryRun {
    int first, count;
    uint16_t facing;
    uint8_t rank;
    bool front_only, stroke;
} SceneryRun;

typedef struct {
    uint32_t *index;
    int count, cap;
} Indices;

typedef struct {
    const Mesh *mesh;
    const SceneryModelCache *cache;
    ScenerySlot *slot;
    float x, y, z;
    int decal;
} Placement;

static struct {
    Faces ranks[MESH_PAINTER_RANKS], decals;
    float *lines;
    int line_count, line_cap;
    /* The pool has the decals and then the ranks below the stacked one,
     * which needs its triangles on the CPU. The second side is the back. */
    bool pooled;
    float pixel;
    Indices layers[MESH_PAINTER_RANKS][2];
    Placement *seen;
    int seen_count, seen_cap;
    SceneryVertex *staged;
    int staged_cap;
    unsigned generation, sun;
    int light[3];
    int used, capacity;
} scenery;

static int pool_vertices(const Mesh *mesh)
{
    return mesh->verts + 4 * mesh->stroke_count;
}

static bool add_run(SceneryModelCache *cache, int *cap, SceneryRun run)
{
    SceneryRun *last = cache->run_count ? &cache->runs[cache->run_count - 1] : NULL;
    if (last && last->facing == run.facing && last->rank == run.rank &&
        last->front_only == run.front_only && last->stroke == run.stroke) {
        last->count += run.count;
        return true;
    }
    if (cache->run_count == *cap) {
        int next = *cap ? *cap * 2 : 8;
        SceneryRun *grown = realloc(cache->runs, (size_t)next * sizeof *grown);
        if (!grown)
            return false;
        cache->runs = grown;
        *cap = next;
    }
    cache->runs[cache->run_count++] = run;
    return true;
}

/* In paint order, as append_surfaces */
static bool find_runs(SceneryModelCache *cache, const Mesh *mesh)
{
    if (cache->ready)
        return true;
    int cap = 0, p = 0;
    cache->run_count = 0;
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        for (int end = p + mesh->rank_verts[rank]; p < end; p += 3) {
            const MeshLight *face = mesh->light ? &mesh->light[p + 2] : NULL;
            uint16_t facing = face ? face->facing : 0;
            if (!add_run(cache, &cap, (SceneryRun){p, 3, facing, rank,
                                                   face && !facing && face->sided, false}))
                return false;
            for (int k = 0; mesh->light && k < 3; k++)
                cache->lit |= mesh->light[p + k].shift != 0;
        }
    }
    for (int i = 0; i < mesh->stroke_count; i++) {
        const MeshStroke *stroke = &mesh->strokes[i];
        if (!add_run(cache, &cap, (SceneryRun){mesh->verts + 4 * i, 4, stroke->facing,
                                               stroke->rank, true, true}))
            return false;
    }
    for (int i = 0; i < cache->run_count; i++)
        cache->stacked |= cache->runs[i].rank == MESH_PAINTER_RANKS - 1;
    cache->ready = true;
    return true;
}

static int16_t part(float v)
{
    return (int16_t)lroundf(SDL_clamp(v, -1.f, 1.f) * 32767.f);
}

static void fill_placement(SceneryVertex *out, const Placement *item)
{
    const Mesh *mesh = item->mesh;
    memset(out, 0, (size_t)pool_vertices(mesh) * sizeof *out);
    for (int i = 0; i < pool_vertices(mesh); i++) {
        out[i].origin[0] = item->x;
        out[i].origin[1] = item->y;
        out[i].origin[2] = item->z;
    }
    for (int i = 0; i < mesh->verts; i++, out++) {
        const float *s = mesh->xyzrgb + i * 6;
        memcpy(out->pos, s, sizeof out->pos);
        if (mesh->light)
            shade_vertex(&mesh->light[i], NULL, s + 3, out->rgb);
        else
            memcpy(out->rgb, s + 3, sizeof out->rgb);
    }
    for (int i = 0; i < mesh->stroke_count; i++, out += 4) {
        const MeshStroke *stroke = &mesh->strokes[i];
        const float *a = stroke->a, *b = stroke->b, *n = stroke->n;
        float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        float length = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        for (int k = 0; k < 3; k++)
            d[k] = length > 0.f ? d[k] / length : 0.f;
        float side[3] = {
            n[1] * d[2] - n[2] * d[1],
            n[2] * d[0] - n[0] * d[2],
            n[0] * d[1] - n[1] * d[0],
        };
        /* Counterclockwise from the front of the polygon below */
        for (int c = 0; c < 4; c++) {
            SceneryVertex *v = &out[c];
            float along = c < 2 ? -1.f : 1.f, across = c == 0 || c == 3 ? 1.f : -1.f;
            memcpy(v->pos, c < 2 ? a : b, sizeof v->pos);
            memcpy(v->rgb, stroke->rgb, sizeof v->rgb);
            for (int k = 0; k < 3; k++) {
                v->out[k] = part(along * d[k]);
                v->side[k] = part(across * side[k]);
            }
            v->half = length > 0.f ? line_half_width(mesh) : 0.f;
            v->reach = length * 0.5f;
        }
    }
}

static bool add_indices(Indices *out, uint32_t first, const SceneryRun *run)
{
    int n = run->stroke ? run->count / 4 * 6 : run->count;
    if (out->count + n > out->cap) {
        int next = SDL_max(out->count + n, out->cap ? out->cap * 2 : 65536);
        uint32_t *grown = realloc(out->index, (size_t)next * sizeof *grown);
        if (!grown)
            return false;
        out->index = grown;
        out->cap = next;
    }
    uint32_t *index = out->index + out->count;
    out->count += n;
    first += run->first;
    if (!run->stroke) {
        for (int i = 0; i < n; i++)
            index[i] = first + i;
        return true;
    }
    for (int i = 0; i < n; i += 6, first += 4) {
        index[i] = first;
        index[i + 1] = first + 1;
        index[i + 2] = first + 2;
        index[i + 3] = first;
        index[i + 4] = first + 2;
        index[i + 5] = first + 3;
    }
    return true;
}

static bool see_placement(Placement item)
{
    if (scenery.seen_count == scenery.seen_cap) {
        int next = scenery.seen_cap ? scenery.seen_cap * 2 : 4096;
        Placement *grown = realloc(scenery.seen, (size_t)next * sizeof *grown);
        if (!grown)
            return false;
        scenery.seen = grown;
        scenery.seen_cap = next;
    }
    scenery.seen[scenery.seen_count++] = item;
    return true;
}

static bool reserve_staged(int count)
{
    if (count <= scenery.staged_cap)
        return true;
    SceneryVertex *grown = realloc(scenery.staged, (size_t)count * sizeof *grown);
    if (!grown)
        return false;
    scenery.staged = grown;
    scenery.staged_cap = count;
    return true;
}

/* Everything selected around the eye, whichever way it looks */
static int selected_vertices(void)
{
    int count = 0, decal;
    float x, y, z;
    const Mesh *mesh;
    for (int i = 0; (mesh = island_selected_model(i, &x, &y, &z, &decal)); i++)
        count += pool_vertices(mesh);
    return count;
}

/* Bring what is seen into the pool. A full pool starts over, with room
 * for a look all around and some way to go. */
static void fill_pool(Gl *gl)
{
    int total = 0, missing = 0;
    if (!gl->pool) {
        glGenBuffers(1, &gl->pool);
        glGenBuffers(1, &gl->pool_index);
        scenery.capacity = 0;
    }
    if (memcmp(scenery.light, sun_light, sizeof scenery.light)) {
        memcpy(scenery.light, sun_light, sizeof scenery.light);
        scenery.sun++;
    }
    for (int i = 0; i < scenery.seen_count; i++) {
        const Placement *item = &scenery.seen[i];
        int n = pool_vertices(item->mesh);
        total += n;
        if (item->slot->generation != scenery.generation)
            missing += n;
    }
    glBindBuffer(GL_ARRAY_BUFFER, gl->pool);
    if (!scenery.capacity || missing > scenery.capacity - scenery.used) {
        scenery.capacity = SDL_max(scenery.capacity, selected_vertices() / 2 * 3);
        scenery.used = 0;
        scenery.generation++;
        missing = total;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)scenery.capacity * sizeof(SceneryVertex), NULL,
                     GL_DYNAMIC_DRAW);
    }
    if (!reserve_staged(missing)) {
        scenery.seen_count = 0;
        missing = 0;
    }
    int staged = 0;
    for (int i = 0; i < scenery.seen_count; i++) {
        const Placement *item = &scenery.seen[i];
        ScenerySlot *slot = item->slot;
        int n = pool_vertices(item->mesh);
        if (slot->generation != scenery.generation) {
            slot->generation = scenery.generation;
            slot->sun = scenery.sun;
            slot->first = scenery.used + staged;
            fill_placement(scenery.staged + staged, item);
            staged += n;
        }
    }
    if (staged)
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)scenery.used * sizeof(SceneryVertex),
                        (GLsizeiptr)staged * sizeof(SceneryVertex), scenery.staged);
    scenery.used += staged;
    /* The few shaded models follow the time of day. */
    for (int i = 0; i < scenery.seen_count; i++) {
        const Placement *item = &scenery.seen[i];
        int n = pool_vertices(item->mesh);
        if (!item->cache->lit || item->slot->sun == scenery.sun || !reserve_staged(n))
            continue;
        item->slot->sun = scenery.sun;
        fill_placement(scenery.staged, item);
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)item->slot->first * sizeof(SceneryVertex),
                        (GLsizeiptr)n * sizeof(SceneryVertex), scenery.staged);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

static void pick_indices(Gl *gl, const float eye[3])
{
    for (int i = 0; i < scenery.seen_count; i++) {
        const Placement *item = &scenery.seen[i];
        const uint8_t *facing = facing_tests(item->mesh, NULL, item->x - eye[0],
                                             item->y - eye[1], item->z - eye[2]);
        for (int r = 0; r < item->cache->run_count; r++) {
            const SceneryRun *run = &item->cache->runs[r];
            if ((!item->decal && run->rank == MESH_PAINTER_RANKS - 1) ||
                (run->facing && (!facing || !facing[run->facing - 1])))
                continue;
            Indices *layer = scenery.layers[item->decal ? 0 : run->rank + 1];
            add_indices(&layer[0], item->slot->first, run);
            if (!run->front_only)
                add_indices(&layer[1], item->slot->first, run);
        }
    }
    GLsizeiptr size = 0;
    for (int i = 0; i < MESH_PAINTER_RANKS; i++)
        for (int side = 0; side < 2; side++)
            size += scenery.layers[i][side].count * sizeof(uint32_t);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl->pool_index);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, size, NULL, GL_STREAM_DRAW);
    GLintptr at = 0;
    for (int i = 0; i < MESH_PAINTER_RANKS; i++) {
        for (int side = 0; side < 2; side++) {
            const Indices *layer = &scenery.layers[i][side];
            GLsizeiptr n = layer->count * sizeof(uint32_t);
            if (n)
                glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, at, n, layer->index);
            at += n;
        }
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}

/* Like draw_layered, with the sides told apart by the GPU. Expects the
 * eye in u_eye. */
static void draw_pool(const Gl *gl, int layer, int steps, const float *view)
{
    const Indices *sides = scenery.layers[layer];
    if (!sides[0].count && !sides[1].count)
        return;
    GLintptr at = 0;
    for (int i = 0; i < layer; i++)
        at += (scenery.layers[i][0].count + scenery.layers[i][1].count) * sizeof(uint32_t);
    const GLsizei stride = sizeof(SceneryVertex);
    glBindBuffer(GL_ARRAY_BUFFER, gl->pool);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl->pool_index);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride,
                          (void *)offsetof(SceneryVertex, pos));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride,
                          (void *)offsetof(SceneryVertex, rgb));
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride,
                          (void *)offsetof(SceneryVertex, origin));
    glVertexAttribPointer(3, 3, GL_SHORT, GL_TRUE, stride,
                          (void *)offsetof(SceneryVertex, out));
    glVertexAttribPointer(4, 3, GL_SHORT, GL_TRUE, stride,
                          (void *)offsetof(SceneryVertex, side));
    glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, stride,
                          (void *)offsetof(SceneryVertex, half));
    for (int i = 2; i < 6; i++)
        glEnableVertexAttribArray(i);
    glUniform1f(gl->pixel, scenery.pixel);
    glEnable(GL_CULL_FACE);
    glFrontFace(view_side(view) > 0.f ? GL_CW : GL_CCW);
    if (sides[1].count) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(steps > 0 ? -(float)(steps - 1) : 0.f, -(float)steps + 2.f);
        glCullFace(GL_FRONT);
        glDrawElements(GL_TRIANGLES, sides[1].count, GL_UNSIGNED_INT,
                       (void *)(at + sides[0].count * (GLintptr)sizeof(uint32_t)));
    }
    painter_offset(steps);
    glCullFace(GL_BACK);
    glDrawElements(GL_TRIANGLES, sides[0].count, GL_UNSIGNED_INT, (void *)at);
    glFrontFace(GL_CCW);
    glDisable(GL_CULL_FACE);
    for (int i = 2; i < 6; i++) {
        glDisableVertexAttribArray(i);
        glVertexAttrib3f(i, 0.f, 0.f, 0.f);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

/* Selection is cached over short movements. Facing and stroke widths
 * depend on the current camera, so prepare them once per frame. */
static void prepare_scenery(Gl *gl, const float eye[3], float pixel,
                            const Frustum *views, int eyes, int wire)
{
    static float *lines;
    static int line_cap;
#ifdef __EMSCRIPTEN__
    GLuint stream = eyes > 1 || ao_on ? gl->vertex_buffer : 0;
    for (int i = 0; i < MESH_PAINTER_RANKS; i++) {
        gl->layers[i].stream = stream;
        gl->layers[i].uploaded = false;
    }
#endif
    island_select(eye[0], eye[1], eye[2], pixel);
    for (int i = 0; i < MESH_PAINTER_RANKS; i++) {
        clear_faces(&scenery.ranks[i]);
        scenery.layers[i][0].count = scenery.layers[i][1].count = 0;
    }
    clear_faces(&scenery.decals);
    scenery.line_count = 0;
    scenery.seen_count = 0;
    scenery.pixel = pixel;
    scenery.pooled = gl->pooled && !wire && !tint_steps;
    for (int i = 0; ; i++) {
        float x, y, z;
        int decal;
        const Mesh *mesh = island_selected_model(i, &x, &y, &z, &decal);
        if (!mesh)
            break;
        Placement item = {.mesh = mesh, .x = x, .y = y, .z = z, .decal = decal};
        x -= eye[0];
        y -= eye[1];
        z -= eye[2];
        /* Circles and sprites are collected separately by island_select.
         * Keep a placement if either eye can see the expanded geometry.
         * Stroke ends extend by a half width along both axes, with up to
         * fourfold widening at grazing angles. */
        float cx = x + mesh->center[0], cy = y + mesh->center[1], cz = z + mesh->center[2];
        float radius = mesh->radius;
        if (mesh->line_verts || mesh->stroke_count) {
            float far = sqrtf(cx * cx + cy * cy + cz * cz) + radius;
            radius += 2.f * fmaxf(line_half_width(mesh), 2.f * pixel * far);
        }
        int e = 0;
        while (e < eyes && !sphere_visible(&views[e], cx, cy, cz, radius))
            e++;
        if (e == eyes)
            continue;
        if (mesh->verts || mesh->stroke_count) {
            SceneryModelCache *cache = island_selected_cache(i, &item.slot);
            item.cache = cache;
            int first_rank = 0;
            if (scenery.pooled && find_runs(cache, mesh) && see_placement(item))
                first_rank = cache->stacked && !decal ? MESH_PAINTER_RANKS - 1 : MESH_PAINTER_RANKS;
            if (first_rank < MESH_PAINTER_RANKS)
                append_surfaces(decal ? &scenery.decals : scenery.ranks, wire,
                                mesh, decal, first_rank, pixel, NULL, x, y, z);
        }
        if (!mesh->line_verts)
            continue;
        int n = place_lines(&lines, &line_cap, mesh, NULL, x, y, z);
        append_wide_lines(&scenery.lines, &scenery.line_count, &scenery.line_cap,
                          lines, n, pixel, line_half_width(mesh), false);
    }
    if (scenery.pooled) {
        fill_pool(gl);
        pick_indices(gl, eye);
    }
}

/* Terrain first, then scenery, so a model wins a tie with the ground.
 * 7986 draws a patch only on the front of its plane, and that depends
 * on the camera. The eye is absolute feet; this leaves u_eye there.
 * The caller picks the scenery around the eye with prepare_scenery
 * first, once for all the eyes of a frame. */
static void draw_island(Gl *gl, SpriteView view, const float *mvp, int viewport_h,
                        float eye_x, float eye_y, float eye_z, int wire,
                        GLuint textures[256], const FlatShadows *flat)
{
    const int model_steps = island_terrain_ranks();
    glUniform3f(gl->eye, eye_x, eye_y, eye_z);
    if (speckle_mode >= 0)
        glUniform1f(speckle_mode, 1.f);
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        int ground_n = 0;
        const float *ground = island_terrain(eye_x, eye_y, eye_z, rank, &ground_n);
        if (ground && ground_n > 0)
            draw_ground(ground, ground_n, rank, wire, eye_x, eye_y, eye_z);
    }
    /* The fields and pads lying on the ground come next, in the
     * game's paint order, with no depth writes. A later decal covers an
     * earlier one, and the stands of a stadium whose floor lies on the
     * same plane still cover them all. */
    if (scenery.pooled) {
        glDepthMask(GL_FALSE);
        draw_pool(gl, 0, model_steps, view.plane);
        glDepthMask(GL_TRUE);
    } else if (scenery.decals.count[0] || scenery.decals.count[1]) {
        glUniform3f(gl->eye, 0.f, 0.f, 0.f);
        glDepthMask(wire ? GL_TRUE : GL_FALSE);
        draw_layered(&scenery.decals, model_steps, 0, wire, &gl->layers[0]);
        glDepthMask(GL_TRUE);
        glUniform3f(gl->eye, eye_x, eye_y, eye_z);
    }

    /* A flat shadow can lie below a slope. Paint it over the ground
     * and decals, before the rest of the scenery covers it. */
    if (flat && flat->count) {
        if (speckle_mode >= 0)
            glUniform1f(speckle_mode, 0.f);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDisable(GL_DEPTH_TEST);
        draw_colored(flat->verts, flat->count, 0);
        glEnable(GL_DEPTH_TEST);
    }
    if (speckle_mode >= 0)
        glUniform1f(speckle_mode, 3.f);
    if (scenery.pooled)
        for (int rank = 0; rank < MESH_PAINTER_RANKS - 1; rank++)
            draw_pool(gl, rank + 1, model_steps + rank, view.plane);
    glUniform3f(gl->eye, 0.f, 0.f, 0.f);
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++)
        draw_layered(&scenery.ranks[rank], model_steps + rank,
                     rank == MESH_PAINTER_RANKS - 1, wire,
                     rank < MESH_PAINTER_RANKS - 1 ? &gl->layers[rank + 1] : NULL);
    if (speckle_mode >= 0)
        glUniform1f(speckle_mode, 0.f);
    if (scenery.line_count) {
        glUniform1f(gl->bias, (float)(model_steps + 1) * DEPTH_STEP);
        draw_wide_lines(scenery.lines, scenery.line_count);
        glUniform1f(gl->bias, 0.f);
    }
    glUniform3f(gl->eye, eye_x, eye_y, eye_z);
    int sprite_count;
    const MeshBillboard *sprites = island_billboards(&sprite_count);
    if (!wire)
        painter_offset(model_steps);
    glUniform1i(gl->textured, wire ? 0 : 1);
    const float eye[3] = {eye_x, eye_y, eye_z};
    draw_billboards(sprites, sprite_count, view, eye, textures, wire);
    glUniform1i(gl->textured, 0);
    int island_circles_n = 0;
    const MeshCircle *island_circ = island_circles(&island_circles_n);
    draw_circles(island_circ, island_circles_n, view, mvp, eye, viewport_h, wire);
}

/* The free camera holds the mouse. The menu lends it back. */
static void menu_open(Menu *menu, SDL_Window *window)
{
    menu_close_all(menu);
    menu->open = 1;
    menu->action = 0;
    menu->stick_x = 0;
    menu->stick_y = 0;
    SDL_SetWindowRelativeMouseMode(window, false);
}

/* Applies a change of the menu's Fullscreen row. The window's
 * fullscreen events keep the row's value in step with Alt+Enter. */
static void menu_fullscreen(SDL_Window *window, int was, int now)
{
    if (was != now && !SDL_SetWindowFullscreen(window, now != 0))
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Fullscreen: %s", SDL_GetError());
}

static void menu_close(SDL_Window *window, FreeCam *cam)
{
    if (!cam->on)
        return;
    SDL_SetWindowRelativeMouseMode(window, true);
    cam->eat_mouse = 2;
    cam->mouse_dx = 0;
    cam->mouse_dy = 0;
}

/* Stereo 3D. The desktop modes draw two eyes side by side on the
 * camera's x axis, with the frustums sheared so that they meet at the
 * convergence distance, which is where the picture lies in the plane
 * of the screen. */
enum {
    STEREO_OFF,
    STEREO_ANAGLYPH,
    STEREO_SIDE_BY_SIDE,
    STEREO_CROSS,
    STEREO_MODES,
};

static const char *const stereo_name[STEREO_MODES] = {"off", "anaglyph", "sbs", "cross"};

typedef struct {
    int stereo;
    int aspect43;       /* fit the game's screen inside each eye */
    float eye_distance; /* feet */
    float convergence;  /* feet */
    int vr;             /* 1 for a headset, 2 for the simulated one */
    int game_pixels;    /* project like the game, see GAME_PIXEL_ASPECT */
} View3d;

#define EYE_DISTANCE_DEFAULT 5.f
#define CONVERGENCE_DEFAULT 150.f
#define FEET_PER_METRE 3.28084f

/* One eye relative to the camera of the shot. rot is eye to camera,
 * row-major, so column i is the eye's axis i. pos is in feet. */
typedef struct {
    float rot[9];
    float pos[3];
    Fov fov;
} StereoEye;

/* The eye's view: the inverse of the eye's pose in the camera, after
 * the camera's own view. The inverse turn is the transpose of rot,
 * and column j of the column-major m is row j of that transpose:
 * column j of rot. */
static void eye_view(float *out, const StereoEye *e, const float *camera)
{
    float m[16];
    memset(m, 0, sizeof m);
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++)
            m[j * 4 + i] = e->rot[j * 3 + i];
    for (int i = 0; i < 3; i++) {
        float t = 0.f;
        for (int j = 0; j < 3; j++)
            t += e->rot[j * 3 + i] * e->pos[j];
        m[12 + i] = -t;
    }
    m[15] = 1.f;
    multiply(out, m, camera);
}

/* The camera turned about the vertical only, at the same place. A
 * headset turns the view with the head, and a roll or pitch of the
 * film's camera on top of that tilts the horizon in front of the eyes. */
static void level_view(float *view)
{
    float c[3], f[3], u[3];
    for (int k = 0; k < 3; k++) {
        c[k] = -(view[k * 4] * view[12] + view[k * 4 + 1] * view[13] +
                 view[k * 4 + 2] * view[14]);
        f[k] = -view[k * 4 + 2];
        u[k] = view[k * 4 + 1];
    }
    float dx = f[0], dz = f[2];
    if (dx * dx + dz * dz < 1e-6f) {
        /* Straight up or down: the camera's up points along the way it
         * flies when it looks down, and against it when it looks up. */
        float sign = f[1] < 0.f ? 1.f : -1.f;
        dx = u[0] * sign;
        dz = u[2] * sign;
    }
    if (dx * dx + dz * dz < 1e-12f)
        dz = -1.f;
    float side = view_side(view);
    look(view, c[0], c[1], c[2], c[0] + dx, c[1], c[2] + dz);
    if (side > 0.f) {
        view[0] = -view[0];
        view[4] = -view[4];
        view[8] = -view[8];
        view[12] = -view[12];
    }
}

typedef struct {
    const Grade *grade;
    int wire;
    int island;
    float haze; /* feet, 0 for none; see HAZE_DEFAULT */
    float speckles; /* feet, 0 for none; see SPECKLE_DEFAULT */
    float eye_w[3];
    float pixel;
    Faces *objects;
    const float *line_tris;
    int nline_tris;
    Shadows shadows;
    const FlatShadows *flat;
    const MeshBillboard *billboards;
    int billboard_count;
    const MeshCircle *circles;
    int circle_count;
    GLuint *textures;
} Scene;

typedef struct {
    float view[16], mvp[16], sky_mvp[16];
    const Head *head;
    Fov fov;
    int x, y, w, h;
} SceneView;

static void draw_geometry(Gl *gl, const Scene *sc, const SceneView *v)
{
    const int model_steps = island_terrain_ranks();
    SpriteView view = {v->view, v->head};
    const float *mvp = v->mvp;
    int h = v->h;
    glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, mvp);
    if (sc->wire)
        glDisable(GL_POLYGON_OFFSET_FILL);
    if (sc->island) {
        draw_island(gl, view, mvp, h, sc->eye_w[0], sc->eye_w[1], sc->eye_w[2], sc->wire,
                    sc->textures, sc->flat);
        speckle_mode = -1;
        glUniform3f(gl->eye, 0.f, 0.f, 0.f);
    }
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++) {
        draw_layered(&sc->objects[rank], model_steps + rank,
                     rank == MESH_PAINTER_RANKS - 1, sc->wire, NULL);
    }
    if (sc->nline_tris) {
        glUniform1f(gl->bias, (float)(model_steps + 1) * DEPTH_STEP);
        draw_wide_lines(sc->line_tris, sc->nline_tris);
        glUniform1f(gl->bias, 0.f);
    }
    if (!sc->wire)
        painter_offset(model_steps);
    const float origin[3] = {0.f, 0.f, 0.f};
    draw_circles(sc->circles, sc->circle_count, view, mvp, origin, h, sc->wire);
    glUniform1i(gl->textured, sc->wire ? 0 : 1);
    draw_billboards(sc->billboards, sc->billboard_count, view, origin, sc->textures, sc->wire);
    glUniform1i(gl->textured, 0);
}

/* One scratch target shared by successive eyes. Keep the original
 * framebuffer (possibly OpenXR), viewport and anaglyph mask intact. */
static void prepare_occlusion(Gl *gl, const Scene *sc, const SceneView *v)
{
    int x = v->x, y = v->y, w = v->w, h = v->h;
    Fov fov = v->fov;
    if (gl->ao < 0) {
        fprintf(stderr, "stunt-film: ambient occlusion needs high precision and derivatives\n");
        ao_on = 0;
        return;
    }
    GLint target;
    GLboolean mask[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &target);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    if (!gl->ao_frame) {
        glGenFramebuffers(1, &gl->ao_frame);
        glGenTextures(2, gl->ao_texture);
        glGenRenderbuffers(1, &gl->ao_buffer);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, gl->ao_frame);
    if (gl->ao_width != w || gl->ao_height != h) {
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D, gl->ao_texture[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               gl->ao_texture[0], 0);
        glBindRenderbuffer(GL_RENDERBUFFER, gl->ao_buffer);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                                  gl->ao_buffer);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            fprintf(stderr, "stunt-film: ambient occlusion framebuffer unavailable\n");
            glBindFramebuffer(GL_FRAMEBUFFER, target);
            ao_on = 0;
            return;
        }
        gl->ao_width = w;
        gl->ao_height = h;
    }
    glUniform1i(gl->depth, 1);
    glUniform1i(gl->samples, 2);
    glUniform4f(gl->rect, 0, 0, w, h);
    glUniform4f(gl->rays, fov.left, fov.down, fov.right - fov.left, fov.up - fov.down);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, w, h);
    glScissor(0, 0, w, h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GLboolean dither = glIsEnabled(GL_DITHER);
    glDisable(GL_DITHER);
    /* First record depth, then the visible face normals and raw AO.
     * Replay the same geometry to retain exact normals at silhouettes. */
    Scene solids = *sc;
    solids.flat = NULL;
    int mode = speckle_mode;
    for (int i = 0; i < 2; ++i) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               gl->ao_texture[i], 0);
        glClearColor(1, 1, 1, i == 0 ? 1 : 0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUniform1i(gl->ao, i + 1);
        draw_geometry(gl, &solids, v);
        glActiveTexture(GL_TEXTURE1 + i);
        glBindTexture(GL_TEXTURE_2D, gl->ao_texture[i]);
        glActiveTexture(GL_TEXTURE0);
    }
    speckle_mode = mode;
    if (dither)
        glEnable(GL_DITHER);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(x, y, w, h);
    glScissor(x, y, w, h);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glUniform4f(gl->rect, x, y, w, h);
    glUniform1i(gl->ao, 3);
}

/* In a headset each edge has a fixed elevation all around the viewer.
 * Sweep the game's profile (1024 out, 128 down per step) around world
 * Y and extend the last band to the sea. Closing each strip at the
 * same azimuth joins adjacent strips with degenerate triangles. */
static void draw_sky_dome(Gl *gl, const SceneView *v)
{
    enum { SEGMENTS = 192, VERTICES = SKY_BAND_COUNT * (SEGMENTS + 1) * 2 };
    if (!gl->sky_dome) {
        float dome[VERTICES][6];
        for (int i = 0; i <= SEGMENTS; i++) {
            float angle = 6.2831853f * (i % SEGMENTS) / SEGMENTS;
            float dx = 1024.f * cosf(angle), dz = 1024.f * sinf(angle);
            for (int band = 0; band < SKY_BAND_COUNT; band++) {
                for (int j = 0; j < 2; j++) {
                    int step = band + j;
                    float *p = dome[2 * (band * (SEGMENTS + 1) + i) + j];
                    p[0] = step * dx;
                    p[1] = step == SKY_BAND_COUNT ? 0.f :
                           -SKY_INITIAL_HEIGHT - step * SKY_BAND_HEIGHT_STEP;
                    p[2] = step * dz;
                    mesh_vertex_color(SKY_ZENITH_COLOR + band, p + 3);
                }
            }
        }
        glGenBuffers(1, &gl->sky_dome);
        glBindBuffer(GL_ARRAY_BUFFER, gl->sky_dome);
        glBufferData(GL_ARRAY_BUFFER, sizeof dome, dome, GL_STATIC_DRAW);
    } else {
        glBindBuffer(GL_ARRAY_BUFFER, gl->sky_dome);
    }

    /* Without eye translation the last column of projection * view
     * is just the projection's last column. */
    glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, v->sky_mvp);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), NULL);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(3 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, VERTICES);
    glBindBuffer(GL_ARRAY_BUFFER, gl->vertex_buffer);
}

static void draw_shadow_vertices(GLenum mode, const ShadowVertex *verts, int count)
{
#ifdef __EMSCRIPTEN__
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)count * sizeof *verts, verts, GL_STREAM_DRAW);
    verts = NULL;
#endif
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof *verts, verts);
    glDrawArrays(mode, 0, count);
}

/* Count crossings behind the visible surface (z-fail). This also works
 * inside a shadow, or when the near plane cuts through a volume. */
static void draw_shadows(Gl *gl, const Scene *sc, const SceneView *v, const float *ident)
{
    /* A runtime-supplied target without stencil would shade the whole eye. */
    GLint bits;
    glGetIntegerv(GL_STENCIL_BITS, &bits);
    if (!bits)
        return;
    GLboolean mask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glUseProgram(gl->shadow_program);
    glUniformMatrix4fv(gl->shadow_mvp, 1, GL_FALSE, v->mvp);
    glDisableVertexAttribArray(1);

    /* The sea is a screen fill. Give it depth for this test alone,
     * fanning out from below the camera to the horizon. */
    if (sc->eye_w[1] > 0.f) {
        const ShadowVertex sea[] = {
            {0, -sc->eye_w[1], 0, 1},
            {-1, 0, -1, 0}, {1, 0, -1, 0}, {1, 0, 1, 0}, {-1, 0, 1, 0}, {-1, 0, -1, 0},
        };
        draw_shadow_vertices(GL_TRIANGLE_FAN, sea, SDL_arraysize(sea));
    }

    glDepthMask(GL_FALSE);
    glEnable(GL_STENCIL_TEST);
    glClear(GL_STENCIL_BUFFER_BIT);
    glStencilFunc(GL_ALWAYS, 0, 0xff);
    glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR_WRAP, GL_KEEP);
    glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR_WRAP, GL_KEEP);
    draw_shadow_vertices(GL_TRIANGLES, sc->shadows.verts, sc->shadows.count);

    /* Darken once, however many casters overlap. Fade at the horizon. */
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glDisable(GL_DEPTH_TEST);
    glStencilFunc(GL_NOTEQUAL, 0, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glEnable(GL_BLEND);
    float light = 1.f - .48f * fminf(1.f, -sun_light[1] / 8192.f);
    glBlendColor(light, light, light, 1.f);
    glBlendFunc(GL_ZERO, GL_CONSTANT_COLOR);
    glUniformMatrix4fv(gl->shadow_mvp, 1, GL_FALSE, ident);
    static const ShadowVertex screen[] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    draw_shadow_vertices(GL_TRIANGLES, screen, SDL_arraysize(screen));
    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    glDepthMask(GL_TRUE);
    glEnableVertexAttribArray(1);
    glUseProgram(gl->program);
}

/* The ocean, the sky, the island, and the objects, seen through view
 * on the rectangle (x, y, w, h) of the bound framebuffer. */
static void draw_scene(Gl *gl, const Scene *sc, const SceneView *v)
{
    int x = v->x, y = v->y, w = v->w, h = v->h;
    Fov fov = v->fov;
    const float *view = v->view;
    glViewport(x, y, w, h);
    glScissor(x, y, w, h);
    glEnable(GL_SCISSOR_TEST);
    float bg[3];
    index_rgb(OCEAN_COLOR, bg);
    grade_rgb(bg, sc->grade->sat, sc->grade->bri);
    glClearColor(bg[0], bg[1], bg[2], 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(gl->program);
    use_grade(gl, sc->grade);
    glUniform1f(gl->bias, 0.f);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthMask(GL_FALSE);
    float ident[16];
    memset(ident, 0, sizeof ident);
    ident[0] = ident[5] = ident[10] = ident[15] = 1.f;
    glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, ident);
    glUniform3f(gl->eye, 0.f, 0.f, 0.f);
    /* The haze needs the eye's height, which only a scene on the
     * island has. */
    int haze = sc->haze > 0.f && sc->island && !sc->wire;
    int speckles = sc->speckles > 0.f && sc->island && !sc->wire;
    if (haze) {
        float eye_h = fmaxf(sc->eye_w[1], 1.f) / HAZE_HEIGHT;
        glUniform1f(gl->haze_unit, 1.f / HAZE_HEIGHT);
        glUniform1f(gl->haze_density, HAZE_HEIGHT / sc->haze);
        glUniform1f(gl->haze_eye, eye_h);
        glUniform3fv(gl->haze_color, 1, sc->grade->haze);
        sea_haze_mode = gl->haze_mode;
    }
    if (speckles) {
        /* The fov is in tangents, so a pixel is its height over the
         * rows. */
        float span = fov.up - fov.down;
        glUniform3f(gl->spk_eye, (float)fmod(fmod(sc->eye_w[0], SPECKLE_PERIOD) + SPECKLE_PERIOD, SPECKLE_PERIOD),
                    fmaxf(sc->eye_w[1], 1.f),
                    (float)fmod(fmod(sc->eye_w[2], SPECKLE_PERIOD) + SPECKLE_PERIOD, SPECKLE_PERIOD));
        glUniform1f(gl->spk_px, span / (float)(h > 0 ? h : 1));
        glUniform1f(gl->spk_dot, span / 200.f * SPECKLE_DOT);
        glUniform1f(gl->spk_reach, sc->speckles);
        speckle_mode = gl->speckle;
    }
    float ray[9];
    if (v->head || haze || speckles) {
        /* NDC (sx, sy, 1) to the world direction of its ray: right
         * and up scaled by the frustum's half extent, plus forward
         * and the frustum's off-center shift. */
        float hx = (fov.right - fov.left) * 0.5f, cx = (fov.right + fov.left) * 0.5f;
        float hy = (fov.up - fov.down) * 0.5f, cy = (fov.up + fov.down) * 0.5f;
        for (int k = 0; k < 3; k++) {
            float right = view[k * 4], up = view[k * 4 + 1], fwd = -view[k * 4 + 2];
            ray[k] = right * hx;
            ray[3 + k] = up * hy;
            ray[6 + k] = fwd + right * cx + up * cy;
        }
        glUniformMatrix3fv(gl->sky_ray, 1, GL_FALSE, ray);
    }
    glUniform1i(gl->dither, dither_on && !sc->wire);
    if (v->head) {
        /* Only downward rays meet the sea. */
        draw_span(ray[1], ray[4], -1e8f, -ray[7], OCEAN_COLOR);
        draw_sky_dome(gl, v);
    } else {
        draw_sky(view, fov);
    }
    sea_haze_mode = -1;
    if (haze)
        glUniform1f(gl->haze_mode, 1.f);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glClear(GL_DEPTH_BUFFER_BIT);
    /* Equal depths already go to the later draw. Polygon offset
     * does the same for a near tie, which is where the runway and
     * a coplanar marking flicker. */
    glDepthFunc(GL_LEQUAL);
    if (ao_on && !sc->wire && w > 0 && h > 0)
        prepare_occlusion(gl, sc, v);
    draw_geometry(gl, sc, v);
    glUniform1i(gl->ao, 0);
    glDisable(GL_POLYGON_OFFSET_FILL);
    if (sc->shadows.count)
        draw_shadows(gl, sc, v, ident);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glUniform3f(gl->eye, 0.f, 0.f, 0.f);
    glUniform1i(gl->dither, 0);
    glUniform1f(gl->haze_mode, 0.f);
    glUniform1f(gl->speckle, 0.f);
    speckle_mode = -1;
    ungraded(gl);
}

static void draw_tris(const float *verts, int n)
{
    if (n <= 0)
        return;
    bind_vertices(verts, n, 3);
    glDrawArrays(GL_TRIANGLES, 0, n);
}

/* The title, menu and browser builders may reallocate title_verts.
 * Fetch the pointer after the builder has returned its vertex count. */
static void draw_overlay(int count)
{
    draw_tris(title_verts, count);
}

enum { TIMELINE_MARGIN = 12, TIMELINE_HEIGHT = 44, TIMELINE_MS = 1000 };
/* Pixels the pointer may move during a click. */
#define CLICK_TRAVEL 4.f

/* A horizontal pixel position as a fraction of the film. */
static float timeline_fraction(float x, float w)
{
    return SDL_clamp((x - TIMELINE_MARGIN) / fmaxf(1.f, w - 2 * TIMELINE_MARGIN), 0.f, 1.f);
}

/* Hover and click share the same strip, even when the bar is hidden.
 * SDL mouse positions are in window coordinates, the HUD uses pixels. */
static float timeline_position(SDL_Window *window, float x, float y)
{
    int ww, wh, pw, ph;
    if (!SDL_GetWindowSize(window, &ww, &wh) || !SDL_GetWindowSizeInPixels(window, &pw, &ph) ||
        x < 0 || x >= ww || y < 0 || y >= wh || (wh - y) * ph / wh > TIMELINE_HEIGHT)
        return -1.f;
    return timeline_fraction(x * pw / ww, (float)pw);
}

/* Lay out time, frames and camera details above the bar. Wrap whole
 * fields on narrow windows so the frame count stays visible. hover
 * marks a fraction of the film with its time, unless it is negative. */
static int build_hud(float *hud, int cap, const Film *film, double film_time, const char *label,
                     float w, float hover)
{
    int frame = (int)film_time;
    int elapsed = frame / TICK_HZ, total = film->frames / TICK_HZ;
    char time[40], frames[40];
    snprintf(time, sizeof time, "%02d:%02d / %02d:%02d",
             elapsed / 60, elapsed % 60, total / 60, total % 60);
    snprintf(frames, sizeof frames, "FRAME %d / %d", frame, film->frames);
    const char *fields[] = {time, frames, label};
    int nhud = 0;
    float x = TIMELINE_MARGIN, y = 26;
    for (size_t i = 0; i < SDL_arraysize(fields); i++) {
        float width = 12.f * strlen(fields[i]);
        if (i && x + width > w - TIMELINE_MARGIN) {
            x = TIMELINE_MARGIN;
            y += 20;
        }
        nhud = push_quad(hud, nhud, cap, x - 4, y - 3, width + 6, 20, 0.08f, 0.08f, 0.08f);
        nhud = push_text(hud, nhud, cap, x, y, fields[i]);
        x += width + 24;
    }

    float bar_w = fmaxf(1.f, w - 2 * TIMELINE_MARGIN);
    nhud = push_quad(hud, nhud, cap, TIMELINE_MARGIN, 10, bar_w, 8, 0.08f, 0.08f, 0.08f);
    float played = film->frames > 0 ? (float)(film_time / film->frames) : 0;
    if (played < 0)
        played = 0;
    if (played > 1)
        played = 1;
    nhud = push_quad(hud, nhud, cap, TIMELINE_MARGIN, 10, bar_w * played, 8, 0.95f, 0.85f, 0.35f);
    int mark = -2;
    for (int s = 0; s < film->shot_count; s++) {
        if (film->shots[s].camera == mark)
            continue;
        mark = film->shots[s].camera;
        float x = TIMELINE_MARGIN;
        if (film->frames > 0)
            x += bar_w * ((float)film->shots[s].time / (float)film->frames);
        nhud = push_quad(hud, nhud, cap, x, 8, 2, 12, 1.f, 1.f, 1.f);
    }
    if (hover >= 0) {
        int at = (int)(hover * film->frames) / TICK_HZ;
        snprintf(time, sizeof time, "%02d:%02d", at / 60, at % 60);
        float width = 12.f * strlen(time);
        float mark = TIMELINE_MARGIN + bar_w * hover;
        float left = SDL_clamp(mark - width / 2, TIMELINE_MARGIN,
                               fmaxf(TIMELINE_MARGIN, w - TIMELINE_MARGIN - width));
        nhud = push_quad(hud, nhud, cap, mark - 1, 6, 3, 16, 1.f, 0.15f, 0.1f);
        nhud = push_quad(hud, nhud, cap, left - 4, y + 21, width + 6, 20, 0.08f, 0.08f, 0.08f);
        nhud = push_text(hud, nhud, cap, left, y + 24, time);
    }
    return nhud;
}

/* The title card on the rectangle (x, y, w, h) of the window. */
static void draw_title(const Gl *gl, const Film *film, double film_time, int x, int y, int w,
                       int h)
{
    glViewport(x, y, w, h);
    float m[16];
    ortho(m, (float)w, (float)h);
    glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, m);
    draw_overlay(build_title(film, film_time, w, h));
}

/* The rectangle of the window that an eye of a desktop stereo mode
 * draws on, before the 4:3 frame. Anaglyph eyes share the window. */
static void stereo_region(int stereo, int eye, int w, int h, int *rx, int *ry, int *rw, int *rh)
{
    *rx = 0;
    *ry = 0;
    *rw = w;
    *rh = h;
    if (stereo == STEREO_SIDE_BY_SIDE || stereo == STEREO_CROSS) {
        int half = w / 2;
        int right = stereo == STEREO_CROSS ? eye == 0 : eye == 1;
        *rx = right ? w - half : 0;
        *rw = half > 0 ? half : 1;
    }
}

static void fit43(int aspect43, int *x, int *y, int *w, int *h)
{
    if (!aspect43)
        return;
    Frame43 f = frame43(*w, *h);
    int ox = (int)lroundf(f.ox), oy = (int)lroundf(f.oy);
    *x += ox;
    *y += oy;
    *w -= 2 * ox;
    *h -= 2 * oy;
    if (*w < 1)
        *w = 1;
    if (*h < 1)
        *h = 1;
}

/* Average in seat space before applying the inverse camera transform.
 * This also handles a translated pilot seat and single-view WebXR. */
static Head xr_head(const VrEye *xr, int eyes, const float *view, float scale)
{
    Head head = {.side = view_side(view)};
    for (int e = 0; e < eyes; e++)
        head.px_scale = fmaxf(head.px_scale, xr[e].height / (xr[e].tan_up - xr[e].tan_down));
    for (int j = 0; j < 3; j++) {
        float center = 0.f;
        for (int e = 0; e < eyes; e++)
            center += xr[e].pos[j];
        center = center * FEET_PER_METRE / (eyes * scale) - view[12 + j];
        for (int k = 0; k < 3; k++)
            head.pos[k] += view[k * 4 + j] * center;
    }
    return head;
}

static void xr_view(SceneView *out, const VrEye *xr, const float *view, float scale,
                    const Head *head)
{
    out->head = head;
    StereoEye se;
    memcpy(se.rot, xr->rot, sizeof se.rot);
    for (int k = 0; k < 3; k++)
        se.pos[k] = xr->pos[k] * FEET_PER_METRE / scale;
    out->fov = (Fov){xr->tan_left, xr->tan_right, xr->tan_down, xr->tan_up};
    eye_view(out->view, &se, view);
    out->x = xr->x;
    out->y = xr->y;
    out->w = xr->width;
    out->h = xr->height;
}

/* Use the exact same projection for culling and every pass of each eye. */
static void prepare_views(Gl *gl, const Scene *scene, SceneView *views, int eyes)
{
    Frustum bounds[2];
    for (int e = 0; e < eyes; e++) {
        float proj[16];
        frustum(proj, views[e].fov, 1.f, scene->flat ? 800000.f : INFINITY);
        multiply(views[e].mvp, proj, views[e].view);
        if (views[e].head) {
            /* The sky at infinity follows eye rotation alone. */
            memcpy(views[e].sky_mvp, views[e].mvp, 12 * sizeof(float));
            memcpy(views[e].sky_mvp + 12, proj + 12, 4 * sizeof(float));
        }
        frustum_planes(&bounds[e], views[e].mvp);
    }
    if (scene->island)
        prepare_scenery(gl, scene->eye_w, scene->pixel, bounds, eyes, scene->wire);
}

/* Keep all panel geometry in metres, including the controller hit test. */
enum { PANEL_W = 1024, PANEL_H = 768 };
enum { FILTER_SHARP, FILTER_SOFT, FILTER_PIXEL };
typedef struct {
    float width, distance;
} Panel;

typedef struct {
    Menu menu;
    int width, distance, filter, msaa;
    int scale_button;
    float scale;
    char scale_text[16];
    int samples[MENU_MAX_CHOICES];
    int cockpit, cut, cull, cabin, level;
    Menu experimental, mirror;
    int eyes, crop;
    const char *filename;
    char saved[256];
} VrSettings;

static void scale_label(VrSettings *v)
{
    snprintf(v->scale_text, sizeof v->scale_text, v->scale >= 1.f ? "%.0f%%" : "%.3g%%",
             100.0 * v->scale);
}

/* Store sample counts rather than device-dependent menu indices. */
static void vr_format(const VrSettings *v, char text[256])
{
    snprintf(text, 256, "world=%.9g\nwidth=%d\ndistance=%d\nfilter=%d\nsamples=%d\n"
             "cockpit=%d\ncutout=%d\nculling=%d\ncabin=%d\nlevel=%d\n"
             "eyes=%d\ncrop=%d\n",
             v->scale, v->width, v->distance, v->filter, v->samples[v->msaa],
             v->cockpit, v->cut, v->cull, v->cabin, v->level, v->eyes, v->crop);
}

static void vr_load_settings(VrSettings *v, bool guest)
{
    v->filename = guest ? "vr.conf" : "film-vr.conf";
    int dir = open_config_dir();
    if (dir >= 0) {
        int fd = openat(dir, v->filename, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        close(dir);
        FILE *file = fd >= 0 ? fdopen(fd, "r") : NULL;
        if (file) {
            char line[128];
            while (fgets(line, sizeof line, file)) {
                char *value = strchr(line, '=');
                if (!value)
                    continue;
                *value++ = 0;
                char *end;
                float n = strtof(value, &end);
                if (end == value || end[strspn(end, " \t\r\n")] || !isfinite(n))
                    continue;
                if (!strcmp(line, "world") && n >= 1.f / 1024 && n <= 64)
                    v->scale = n;
                if (n < 0 || n > 4 || n != floorf(n))
                    continue;
                if (!strcmp(line, "samples") && n)
                    for (int i = 1; i < MENU_MAX_CHOICES; ++i)
                        if (v->samples[i] == n)
                            v->msaa = i;
                if (n <= 2) {
                    if (!strcmp(line, "eyes")) v->eyes = n;
                    if (!strcmp(line, "width")) v->width = n;
                    if (!strcmp(line, "distance")) v->distance = n;
                    if (!strcmp(line, "filter")) v->filter = n;
                }
                if (n <= 1) {
                    if (!strcmp(line, "cockpit")) v->cockpit = n;
                    if (!strcmp(line, "cutout")) v->cut = n;
                    if (!strcmp(line, "culling")) v->cull = n;
                    if (!strcmp(line, "cabin")) v->cabin = n;
                    if (!strcmp(line, "crop")) v->crop = n;
                    if (!strcmp(line, "level")) v->level = n;
                }
            }
            fclose(file);
        } else if (fd >= 0) {
            close(fd);
        }
    }
    const char *override = guest ? getenv("STUNT_VR_COCKPIT") : NULL;
    if (override && (!strcmp(override, "0") || !strcmp(override, "1")))
        v->cockpit = *override == '1';
    scale_label(v);
    vr_format(v, v->saved);
}

static void vr_save_settings(VrSettings *v)
{
    if (!v->filename)
        return;
    char text[256];
    vr_format(v, text);
    if (!strcmp(text, v->saved))
        return;
    int dir = open_config_dir();
    if (dir < 0)
        return;
    char tmp[64];
    snprintf(tmp, sizeof tmp, ".%s.%ld", v->filename, (long)getpid());
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = false;
    if (fd >= 0) {
        bool written = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
        ok = close(fd) == 0 && written && renameat(dir, tmp, dir, v->filename) == 0;
        if (!ok)
            unlinkat(dir, tmp, 0);
    }
    if (ok)
        strcpy(v->saved, text);
    else
        fprintf(stderr, "Cannot save %s: %s\n", v->filename, strerror(errno));
    close(dir);
}

static void world_scale(void *context, int direction)
{
    VrSettings *v = context;
    if (direction == 0)
        v->scale = 1.f;
    else if (direction > 0)
        v->scale = fminf(v->scale * 1.25f, 64.f);
    else
        v->scale = fmaxf(v->scale * 0.8f, 1.f / 1024.f);
    scale_label(v);
}

static void vr_menu(Menu *parent, VrSettings *v, const Vr *vr, bool guest)
{
    *v = (VrSettings){.menu.title = "VR", .width = 1, .distance = 1, .scale_button = 1};
    v->cockpit = v->cut = v->cabin = v->level = 1;
    world_scale(v, 0);
    *menu_row(&v->menu) = (MenuRow){.label = "World", .choices = 3,
        .choice = {"-", v->scale_text, "+"}, .value = &v->scale_button,
        .step = world_scale, .context = v};
    *menu_row(&v->menu) = (MenuRow){.label = "Width", .choices = 3,
        .choice = {"2.4m", "3.2m", "4.0m"}, .value = &v->width};
    *menu_row(&v->menu) = (MenuRow){.label = "Distance", .choices = 3,
        .choice = {"2.0m", "2.5m", "3.5m"}, .value = &v->distance};
    if (guest)
        *menu_row(&v->menu) = (MenuRow){.label = "Filter", .choices = 3,
            .choice = {"Sharp", "Soft", "Pixel"}, .value = &v->filter};
    int mask = vr_sample_mask(vr);
    if (mask) {
        MenuRow *row = menu_row(&v->menu);
        *row = (MenuRow){.label = "MSAA", .choices = 1, .choice = {"Off"}, .value = &v->msaa};
        for (int n = 2; n <= 4; n *= 2) {
            if (mask & n) {
                v->samples[row->choices] = n;
                row->choice[row->choices++] = n == 2 ? "2x" : "4x";
            }
        }
    }
    if (guest) {
        menu_option(&v->menu, "3D cockpit", &v->cockpit, "Off", "On");
        v->experimental.title = "COCKPIT";
        menu_option(&v->experimental, "Cutout", &v->cut, "Off", "On");
        menu_option(&v->experimental, "Backface culling", &v->cull, "Off", "On");
        menu_option(&v->experimental, "Cabin", &v->cabin, "Off", "On");
        menu_submenu(&v->menu, "Cockpit options...", &v->experimental);
    }
    v->eyes = vr_simulated(vr) ? VR_BOTH : VR_LEFT;
    v->crop = !vr_simulated(vr);
    v->mirror.title = "DESKTOP MIRROR";
    *menu_row(&v->mirror) = (MenuRow){.label = "Eye", .choices = 3,
        .choice = {"Left", "Right", "Both"}, .value = &v->eyes};
    menu_option(&v->mirror, "Framing", &v->crop, "Fit", "Crop");
    menu_submenu(&v->menu, "Mirror...", &v->mirror);
    vr_load_settings(v, guest);
    menu_submenu(parent, "VR...", &v->menu);
}

static Panel panel_geometry(const VrSettings *v)
{
    static const float widths[] = {2.4f, 3.2f, 4.f};
    static const float distances[] = {2.f, 2.5f, 3.5f};
    return (Panel){widths[v->width], distances[v->distance]};
}

static void panel_mvp(float *out, const VrEye *xr, Panel screen)
{
    StereoEye e;
    memcpy(e.rot, xr->rot, sizeof e.rot);
    memcpy(e.pos, xr->pos, sizeof e.pos);
    e.fov = (Fov){xr->tan_left, xr->tan_right, xr->tan_down, xr->tan_up};
    float seat[16], ident[16], proj[16], pv[16];
    memset(ident, 0, sizeof ident);
    ident[0] = ident[5] = ident[10] = ident[15] = 1.f;
    eye_view(seat, &e, ident);
    frustum(proj, e.fov, 0.05f, 100.f);
    multiply(pv, proj, seat);
    float k = screen.width / (float)PANEL_W;
    float panel[16];
    memset(panel, 0, sizeof panel);
    panel[0] = k;
    panel[5] = k;
    panel[10] = 1.f;
    panel[12] = -0.5f * PANEL_W * k;
    panel[13] = -0.5f * PANEL_H * k;
    panel[14] = -screen.distance;
    panel[15] = 1.f;
    multiply(out, pv, panel);
}

/* Where the ray meets the plane used by panel_mvp, as fractions of the
 * panel from its top left. Returns false if the ray points away. */
static bool panel_point(const VrRay *ray, Panel screen, float *u, float *v)
{
    if (ray->direction[2] >= 0)
        return false;
    float t = (-screen.distance - ray->origin[2]) / ray->direction[2];
    *u = 0.5f + (ray->origin[0] + t * ray->direction[0]) / screen.width;
    *v = 0.5f - (ray->origin[1] + t * ray->direction[1]) * PANEL_W /
                (screen.width * PANEL_H);
    return t > 0;
}

static LivePointer panel_hit(const VrRay *ray, Panel screen)
{
    float u, v;
    if (!panel_point(ray, screen, &u, &v) || !(u >= 0 && u < 1 && v >= 0 && v < 1))
        return (LivePointer){0};
    return (LivePointer){.hit = true, .pressed = ray->pressed, .u = u, .v = v};
}

/* Keep the hand in use until only the other one points at the panel or
 * the other one pulls its trigger. */
static LivePointer panel_pick(const VrRay rays[2], Panel screen, int *hand)
{
    LivePointer current = panel_hit(&rays[*hand], screen);
    LivePointer other = panel_hit(&rays[1 - *hand], screen);
    if (other.hit && (!current.hit || (other.pressed && !current.pressed))) {
        *hand = 1 - *hand;
        return other;
    }
    return current;
}

/* The panel matrix is still bound. Its x/y units are panel pixels,
 * while its z axis is in metres relative to the screen. */
static void draw_laser(const VrRay *ray, LivePointer hit, Panel screen)
{
    float scale = PANEL_W / screen.width;
    float x = hit.u * PANEL_W, y = (1 - hit.v) * PANEL_H;
    if (!ray->gaze) {
        const float line[2 * 6] = {
            PANEL_W / 2 + scale * ray->origin[0], PANEL_H / 2 + scale * ray->origin[1],
            screen.distance + ray->origin[2], 1, 0.15f, 0.1f,
            x, y, 0, 1, 0.15f, 0.1f,
        };
        bind_vertices(line, 2, 3);
        glDrawArrays(GL_LINES, 0, 2);
    }
    float dot[12 * 6];
    int n = push_quad(dot, 0, 12, x - 6, y - 6, 12, 12, 1, 1, 1);
    n = push_quad(dot, n, 12, x - 4, y - 4, 8, 8, 1, hit.pressed ? 0.7f : 0, 0);
    draw_tris(dot, n);
}

/* The film player's use of the controllers. The buttons are those of the
 * previous frame. Only a new press acts. */
typedef struct {
    VrRay ray;
    LivePointer hit;
    int hand;
    bool pressed[2], menu[2], squeeze[2];
    bool scrubbing;
    float hover; /* Fraction of the film under the laser, or negative. */
    int seek, scroll;
    double seek_until, scroll_until;
} VrControls;

/* Panel pixels. The bar is easier to hit than with a mouse, and pointing
 * anywhere near it brings the hidden timeline up. */
enum { VR_TIMELINE_HEIGHT = 64, VR_TIMELINE_REVEAL = 192 };

static void push_key(SDL_Keycode key)
{
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .down = true}};
    SDL_PushEvent(&event);
}

/* The menu and the browser take window coordinates in a 4:3 frame. */
static void push_panel_mouse(SDL_Window *window, LivePointer at, bool click)
{
    int w, h;
    if (!SDL_GetWindowSize(window, &w, &h))
        return;
    float unit = SDL_min(w / 4.f, h / 3.f);
    float x = w / 2.f + (at.u - 0.5f) * 4 * unit;
    float y = h / 2.f + (at.v - 0.5f) * 3 * unit;
    SDL_Event event = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
    SDL_PushEvent(&event);
    if (click) {
        event = (SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN,
                                       .button = SDL_BUTTON_LEFT, .down = true, .x = x, .y = y}};
        SDL_PushEvent(&event);
    }
}

/* Samples both hands for the frame about to be drawn. Menu input goes
 * through the event queue and acts on the next frame. Returns true while
 * the timeline should be visible. */
static bool vr_controls(VrControls *c, Vr *vr, Panel screen, SDL_Window *window,
                        const Film *film, bool menu_open, bool browser_open, double dt,
                        double *film_time, int *paused)
{
    VrRay rays[2];
    c->hit = (LivePointer){0};
    c->hover = -1.f;
    if (!vr_pointers(vr, rays)) {
        /* The press that closes the system menu is not for the film. */
        *c = (VrControls){.hand = c->hand, .hover = -1.f, .pressed = {true, true},
                          .menu = {true, true}, .squeeze = {true, true}};
        return false;
    }
    bool click[2], menu = false, center = false;
    float x = 0.f, y = 0.f;
    for (int i = 0; i < 2; i++) {
        click[i] = rays[i].pressed && !c->pressed[i];
        menu |= rays[i].menu && !c->menu[i];
        center |= rays[i].squeeze && !c->squeeze[i];
        c->pressed[i] = rays[i].pressed;
        c->menu[i] = rays[i].menu;
        c->squeeze[i] = rays[i].squeeze;
        if (fabsf(rays[i].stick[0]) > fabsf(x))
            x = rays[i].stick[0];
        if (fabsf(rays[i].stick[1]) > fabsf(y))
            y = rays[i].stick[1];
    }
    const float threshold = 0.6f;
    int seek = fabsf(x) > threshold && fabsf(x) > fabsf(y) ? (x > 0 ? 1 : -1) : 0;
    int scroll = fabsf(y) > threshold && !seek ? (y > 0 ? 1 : -1) : 0;
    if (center)
        vr_recenter(vr);

    if (menu_open || browser_open || menu)
        c->scrubbing = false;
    if (!c->scrubbing)
        c->hit = panel_pick(rays, screen, &c->hand);
    c->ray = rays[c->hand];
    if (menu) {
        push_key(browser_open ? SDLK_O : SDLK_M);
        return false;
    }
    if (menu_open || browser_open) {
        /* Sideways turns a page of the list. */
        if (hold_repeat(browser_open ? seek : 0, dt, &c->seek, &c->seek_until)) {
            SDL_Event event = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL,
                                         .y = -(float)seek * BROWSE_ROWS / 3}};
            SDL_PushEvent(&event);
        }
        if (c->hit.hit)
            push_panel_mouse(window, c->hit, click[c->hand]);
        if (hold_repeat(scroll, dt, &c->scroll, &c->scroll_until)) {
            SDL_Event event = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .y = (float)scroll}};
            SDL_PushEvent(&event);
        }
        return false;
    }

    if (hold_repeat(seek, dt, &c->seek, &c->seek_until))
        *film_time += seek * TICK_HZ * 2.0;
    float height = (1.f - c->hit.v) * PANEL_H;
    bool on_bar = c->hit.hit && height <= VR_TIMELINE_HEIGHT && film->frames > 0;
    if (c->scrubbing) {
        c->scrubbing = c->ray.pressed;
    } else if (on_bar && click[c->hand]) {
        c->scrubbing = true;
    } else if (click[0] || click[1]) {
        *paused = !*paused;
    }
    if (c->scrubbing) {
        /* The drag may leave the bar and the panel. Without tracking the
         * film stays where it is. */
        float u, v;
        if (!panel_point(&c->ray, screen, &u, &v))
            return true;
        c->hover = timeline_fraction(u * PANEL_W, PANEL_W);
        c->hit = (LivePointer){.hit = true, .pressed = true, .u = SDL_clamp(u, 0.f, 1.f),
                               .v = 1.f - 14.f / PANEL_H};
        *film_time = c->hover * (double)film->frames;
        return true;
    }
    if (on_bar)
        c->hover = timeline_fraction(c->hit.u * PANEL_W, PANEL_W);
    return seek || (c->hit.hit && height <= VR_TIMELINE_REVEAL);
}

static void stereo_label(char *label, size_t size, const View3d *v3d, int vr_live,
                         float vr_scale, int vr_level)
{
    size_t used = strlen(label);
    if (vr_live) {
        snprintf(label + used, size - used, "  VR SCALE %.2f%s", (double)vr_scale,
                 vr_level ? "" : " TILT");
    } else if (v3d->stereo != STEREO_OFF) {
        snprintf(label + used, size - used, "  3D %s %.1f/%.0f", stereo_name[v3d->stereo],
                 (double)v3d->eye_distance, (double)v3d->convergence);
    }
}

/* What the menus ask the caller to do. */
enum {
    ACT_MODELS = 1,
    ACT_OPEN,
    ACT_BACK,
};

/* play and view_models return an exit status, or one of these. */
enum {
    APP_FILM = -1,
    APP_BACK = -2,
};

/* The browser keeps its folder from one film to the next. */
static Browser browser;

/* Loads the browser's pick into next and closes the browser. Called
 * once per frame, since the web player's picks arrive later. Returns
 * 1 when it loaded. A file that is not a film stays listed with a
 * message. */
static int browse_take(Browser *b, Film *next)
{
#ifdef __EMSCRIPTEN__
    if (!b->open)
        return 0;
    int loaded = poll_film(b->chosen, sizeof b->chosen);
    if (loaded < 0) {
        snprintf(b->status, sizeof b->status, "%.79s", b->chosen);
        b->chosen[0] = 0;
    }
#endif
    if (!b->chosen[0])
        return 0;
    char err[PATH_MAX + 64];
    if (open_film(b->chosen, next, NULL, err, sizeof err)) {
#ifndef __EMSCRIPTEN__
        fprintf(stderr, "stunt-film: %s\n", err);
#endif
        snprintf(b->status, sizeof b->status, "Not a film: %s", b->picked);
        b->chosen[0] = 0;
        return 0;
    }
    b->chosen[0] = 0;
    b->open = 0;
#ifdef __EMSCRIPTEN__
    show_film();
#endif
    return 1;
}

static int view_models(const Gl *glp, unsigned start_shape, int start_place,
                       const char *shot_path, const float *start_orbit, int nested, int browse,
                       int start_overview, bool seated, const char *film_path, Film *next);

typedef struct {
    Sample pose;
    unsigned shape, flags, parameter;
    bool camera;
} SceneObject;

/* Shared scratch buffers remain valid until the next scene. Both eyes
 * use the same world geometry and island selection. */
static Scene build_scene(const SceneObject *objects, int count, int eye_slot,
                         MeshRuntime runtime, float world_x, float world_y, float world_z,
                         float pixel, Grade *grade, int wire, int island, GLuint *textures)
{
    static MeshBillboard *billboards = NULL;
    static int billboard_cap = 0;
    static MeshCircle *circles = NULL;
    static int circle_cap = 0;
    static Faces ranks[MESH_PAINTER_RANKS];
    static float *lines;
    static int line_cap;
    int nlines = 0;
    static float *line_tris;
    static int line_tri_cap;
    int nline_tris = 0;
    static Shadows shadows;
    shadows.count = 0;
    static FlatShadows flat;
    flat.count = 0;
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++)
        clear_faces(&ranks[rank]);
    int billboard_count = 0;
    int circle_count = 0;
    for (int i = 0; i < count; i++) {
        bool eye = i == eye_slot;
        Sample pose = objects[i].pose;
        if (!pose.has_pos)
            continue;
        float ox = pose.x - world_x;
        float oy = pose.y - world_y;
        float oz = pose.z - world_z;
        float yaw = pose.has_ang ? pose.yaw * radians_per_turn : 0;
        float pitch = pose.has_ang ? pose.pitch * radians_per_turn : 0;
        float roll = pose.has_ang ? pose.roll * radians_per_turn : 0;
        unsigned shape = objects[i].shape;
        if (objects[i].camera && !show_cameras)
            continue;
        bool game_shape = (shape >> 8) == GAME_RES_BANK;
        unsigned flags = objects[i].flags;
        unsigned active = FILM_HAS_DEFINITION | FILM_HAS_SHAPE;
        if (!active_shape(shape, flags))
            continue;
        ObjectRotation angles;
        const ObjectRotation *rotation = NULL;
        if (yaw || pitch || roll) {
            angles = object_rotation(yaw, pitch, roll);
            rotation = &angles;
        }
        runtime.object_parameter = objects[i].parameter;
        const Mesh *mesh = mesh_shape_at(shape, runtime);
        if (mesh) {
            /* 739c runs the shadow pass 6fc3 only for an object
             * whose flags have bit 2, and it does that for the
             * object the camera sits in too. Cameras, most props,
             * and the bombs leave the bit clear. The Shadows
             * override casts one for every object drawn. */
            bool shadow = !wire && island &&
                (all_shadows || (flags & (active | FILM_SHADOW)) == (active | FILM_SHADOW));
            static float *mesh_lines;
            static int mesh_line_cap;
            int mesh_line_count = place_lines(&mesh_lines, &mesh_line_cap, mesh,
                                              rotation, ox, oy, oz);
            /* A single-pixel tracer easily disappears between frames. */
            float line_pixel = shape == TRACER_SHAPE ? 2.f * pixel : pixel;
            float half = line_half_width(mesh);
            if (!eye)
                append_wide_lines(&line_tris, &nline_tris, &line_tri_cap, mesh_lines,
                                  mesh_line_count, line_pixel, half, false);
            if (shadow && !shadow_volumes) {
                append_flat_shadow(&flat, mesh, rotation, &pose, mesh_lines,
                                   eye ? 0 : mesh_line_count, line_pixel, half,
                                   world_x, world_y, world_z);
            } else if (shadow && sun_light[1] < 0) {
                append_shadows(&shadows, mesh->xyzrgb, mesh->verts, rotation, ox, oy, oz);
                static float *ribbons;
                static int ribbon_cap;
                int n = 0;
                append_wide_lines(&ribbons, &n, &ribbon_cap, mesh_lines,
                                  mesh_line_count, line_pixel, half, true);
                append_shadows(&shadows, ribbons, n, NULL, 0.f, 0.f, 0.f);
            }
            if (eye)
                continue;
            append_surfaces(ranks, wire, mesh, 0, 0, pixel, rotation, ox, oy, oz);
            if (billboard_count + mesh->billboard_count > billboard_cap) {
                int next = billboard_cap * 2 + mesh->billboard_count;
                MeshBillboard *grown = realloc(billboards, (size_t)next * sizeof *grown);
                if (!grown)
                    continue;
                billboards = grown;
                billboard_cap = next;
            }
            for (int p = 0; p < mesh->billboard_count; p++) {
                MeshBillboard sprite = mesh->billboards[p];
                float x, y, z;
                rotate_point(rotation, sprite.x, sprite.y, sprite.z, &x, &y, &z);
                sprite.x = x + ox;
                sprite.y = y + oy;
                sprite.z = z + oz;
                billboards[billboard_count++] = sprite;
            }
            if (circle_count + mesh->circle_count > circle_cap) {
                int next = circle_cap * 2 + mesh->circle_count;
                MeshCircle *grown = realloc(circles, (size_t)next * sizeof *grown);
                if (!grown)
                    continue;
                circles = grown;
                circle_cap = next;
            }
            for (int p = 0; p < mesh->circle_count; p++) {
                MeshCircle circle = mesh->circles[p];
                float x, y, z;
                rotate_point(rotation, circle.x, circle.y, circle.z, &x, &y, &z);
                circle.x = x + ox;
                circle.y = y + oy;
                circle.z = z + oz;
                circles[circle_count++] = circle;
            }
            continue;
        }
        if (game_shape || eye)
            continue;
        float cr = (i * 47 % 255) / 255.f;
        float cg = (i * 91 % 255) / 255.f;
        float cb = (i * 163 % 255) / 255.f;
        const float local[4][3] = {
            {0, 0, 40}, {18, 0, -20}, {-18, 0, -20}, {0, 12, 0},
        };
        float world[4][3];
        for (int p = 0; p < 4; p++) {
            rotate_point(rotation, local[p][0], local[p][1], local[p][2],
                         &world[p][0], &world[p][1], &world[p][2]);
            world[p][0] += ox;
            world[p][1] += oy;
            world[p][2] += oz;
        }
        const int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {0, 3}, {1, 3}, {2, 3}};
        for (int e = 0; e < 6; e++) {
            for (int end = 0; end < 2; end++) {
                if (nlines >= line_cap) {
                    int next = line_cap ? line_cap * 2 : 4096;
                    float *grown = realloc(lines, (size_t)next * 6 * sizeof(float));
                    if (!grown)
                        break;
                    lines = grown;
                    line_cap = next;
                }
                float *v = &lines[nlines * 6];
                int pi = edges[e][end];
                v[0] = world[pi][0];
                v[1] = world[pi][1];
                v[2] = world[pi][2];
                v[3] = cr; v[4] = cg; v[5] = cb;
                nlines++;
            }
        }
    }
    append_wide_lines(&line_tris, &nline_tris, &line_tri_cap, lines, nlines, pixel, 0.f, false);

    Scene scene = {
        .grade = grade,
        .wire = wire,
        .island = island,
        .haze = haze_on ? haze_feet : 0.f,
        .speckles = speckles_on ? speckle_feet : 0.f,
        .eye_w = {world_x, world_y, world_z},
        .pixel = pixel,
        .objects = ranks,
        .line_tris = line_tris,
        .nline_tris = nline_tris,
        .shadows = shadows,
        .flat = shadow_volumes ? NULL : &flat,
        .billboards = billboards,
        .billboard_count = billboard_count,
        .circles = circles,
        .circle_count = circle_count,
        .textures = textures,
    };

    return scene;
}

typedef struct {
    Menu display, effects, debug;
} RenderMenus;

static void render_menus(Menu *menu, RenderMenus *m, int *aspect43, int *game_pixels,
                         int *fullscreen, int *wire, int *full_bright, int *resolution)
{
    *m = (RenderMenus){
        .display.title = "DISPLAY", .effects.title = "EFFECTS", .debug.title = "DEBUG"
    };
    menu_option(&m->display, "Aspect ratio", aspect43, "Full", "4:3");
    menu_option(&m->display, "Pixel shape", game_pixels, "Square", "Game");
    menu_option(&m->display, "Fullscreen", fullscreen, "Off", "On");
    if (resolution)
        *menu_row(&m->display) = (MenuRow){.label = "Resolution", .choices = 3,
            .choice = {"25%", "50%", "100%"}, .value = resolution};
    menu_option(&m->effects, "Haze", &haze_on, "Off", "On");
    menu_option(&m->effects, "Ambient occlusion", &ao_on, "Off", "On");
    menu_option(&m->effects, "Dithering", &dither_on, "Off", "On");
    menu_option(&m->effects, "Speckles", &speckles_on, "Off", "On");
    menu_option(&m->effects, "Shadow style", &shadow_volumes, "Flat", "Volume");
    menu_option(&m->debug, "Wireframe", wire, "Off", "On");
    menu_option(&m->debug, "Brightness", full_bright, resolution ? "Game" : "Film", "Full");
    menu_option(&m->debug, "Camera models", &show_cameras, "Hidden", "Shown");
    menu_option(&m->debug, "Shadows", &all_shadows, "Game", "All");
    menu_submenu(menu, "Display...", &m->display);
    menu_submenu(menu, "Effects...", &m->effects);
    menu_submenu(menu, "Debug...", &m->debug);
}

static void present_window(SDL_Window *window)
{
    SDL_GL_SwapWindow(window);
#ifdef __EMSCRIPTEN__
    webxr_next_frame();
#endif
}

/* Plays film in the window of glp. Returns 0 on quit, 1 on an error,
 * or APP_FILM with the film picked in the browser in next. The 3D
 * settings carry over to the next film. */
static int play(const Gl *glp, Vr *vr, Film *film, const int *capture_frame,
                const char *const *capture_path, int capture_n, View3d *v3d_io, Film *next)
{
    int capturing = capture_n > 0;
    Gl gl = *glp;
    View3d v3d = *v3d_io;
    int result = 0;
    SDL_Window *window = gl.window;
    SDL_SetWindowTitle(window, film->title[0] ? film->title : "stunt-film");
    GLint mvp_loc = gl.mvp;
    GLuint textures[256] = {0};
    glDisable(GL_CULL_FACE);
    SDL_Gamepad *pad = NULL;
    if (!capturing) {
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        open_gamepad(&pad);
    }

    int chase = follow_slot(film, 0, -1, 1);
    ExternalCam external = {.last = CAM_CHASE};
    reset_external(&external);
    double film_time = 0;
    int paused = 0;
    /* A left press that has not become a drag, and how far it moved. */
    bool click = false;
    float click_travel = 0;
    int pad_seek = 0;
    double pad_seek_until = 0;
    int pad_step = 0;
    double pad_step_until = 0;
    int wire = 0;
    int full_bright = 0;
    int fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    Menu menu = {.title = "MENU"};
    RenderMenus settings;
    render_menus(&menu, &settings, &v3d.aspect43, &v3d.game_pixels, &fullscreen,
                 &wire, &full_bright, NULL);
#ifdef __EMSCRIPTEN__
    /* WebXR sessions come and go, and outlast the film. */
    static VrSettings headset = {.scale = 1.f, .level = 1, .width = 1, .distance = 1};
#else
    VrSettings headset = {0};
#endif
    /* The trigger that picked this film may still be held. */
    VrControls controls = {.hand = 1, .hover = -1.f, .pressed = {!capturing, !capturing}};
#ifndef __EMSCRIPTEN__
    if (vr)
        vr_menu(&menu, &headset, vr, false);
#endif
    menu_action(&menu, "Model viewer", ACT_MODELS);
    menu_action(&menu, "Open film...", ACT_OPEN);
    browser.open = 0;
    int want_models = 0;
    int capture_i = 0;
    FreeCam cam = {0};
    cam.zoom = FLIGHT_DEFAULT_ZOOM;
    FilmAudio *audio = NULL;
    if (!capturing)
        audio = film_audio_open(world_pack, world_res_dir, getenv("STUNT_SOUNDFONT"), film->cues,
                                film->cue_count, TICK_HZ);
#ifdef __EMSCRIPTEN__
    /* Loading the music outlasts the callback that lends the headset's
     * framebuffer. Start again in the next one. */
    webxr_next_frame();
    webxr_enable(1);
#endif
    Uint64 last = SDL_GetTicks();
    Uint64 timeline_until = last + TIMELINE_MS;
    int running = 1;
    double dt = 0;
    while (running) {
        if (capturing) {
            film_time = capture_frame[capture_i];
            if (film_time < 0)
                film_time = 0;
            if (film->frames > 0 && film_time > film->frames)
                film_time = film->frames;
        }
#ifdef __EMSCRIPTEN__
        vr = webxr_current();
#endif
        bool seeking = false;
        bool show_timeline = false;
#ifdef __EMSCRIPTEN__
        double seek = film_clock(film_time / TICK_HZ);
        if (seek >= 0) {
            film_time = seek * TICK_HZ;
            seeking = true;
        }
#endif
        SDL_Event event;
        while (!capturing && SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT)
                running = 0;
            if (event.type == SDL_EVENT_KEY_DOWN &&
                stunt_video_fullscreen_key(window, &event.key))
                continue;
            if (event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
                fullscreen = event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
                continue;
            }
            if (menu.open || browser.open) {
                click = false;
                if (event.type == SDL_EVENT_GAMEPAD_REMOVED ||
                    event.type == SDL_EVENT_GAMEPAD_ADDED) {
                    /* Handled below. */
                } else if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
                    continue;
                } else {
                    int ours = !(event.type >= SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                                 event.type <= SDL_EVENT_GAMEPAD_BUTTON_UP) ||
                               (pad && event.gbutton.which == SDL_GetGamepadID(pad));
                    if (browser.open) {
                        if (ours)
                            browse_event(&browser, window, &event);
                        if (!browser.open)
                            menu_close(window, &cam);
                        continue;
                    }
                    int was_fullscreen = fullscreen;
                    if (ours)
                        menu_event(&menu, window, &event);
                    menu_fullscreen(window, was_fullscreen, fullscreen);
                    if (!menu.open) {
                        if (menu.action == ACT_OPEN)
                            browse_open(&browser, window, film->path);
                        else if (menu.action == ACT_MODELS)
                            want_models = 1;
                        else
                            menu_close(window, &cam);
                        menu.action = 0;
                    }
                    continue;
                }
            }
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_M &&
                !event.key.repeat) {
                menu_open(&menu, window);
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_O &&
                !event.key.repeat) {
                browse_open(&browser, window, film->path);
                continue;
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                event.button.button == SDL_BUTTON_RIGHT) {
                menu_open(&menu, window);
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN) {
                if (event.key.key == SDLK_ESCAPE)
                    running = 0;
                if (event.key.key == SDLK_SPACE)
                    paused = !paused;
                if (event.key.key == SDLK_RIGHT || event.key.key == SDLK_LEFT) {
                    film_time += (event.key.key == SDLK_RIGHT ? 2 : -2) * TICK_HZ;
                    seeking = true;
                }
                if (event.key.key == SDLK_PERIOD || event.key.key == SDLK_COMMA) {
                    step_frame(&film_time, event.key.key == SDLK_PERIOD ? 1 : -1, &paused);
                    seeking = true;
                }
                /* W moves the free camera and orbits an external camera. */
                if (event.key.key == SDLK_W && !event.key.repeat && !cam.on &&
                    external.mode == CAM_FILM && !vr)
                    v3d.aspect43 = !v3d.aspect43;
                if (event.key.key == SDLK_F && !event.key.repeat)
                    free_set(window, &cam, !cam.on);
                if (!event.key.repeat) {
                    int mode = -1;
                    switch (event.key.key) {
                    case SDLK_C: mode = external.mode == CAM_FILM ? external.last : CAM_FILM; break;
                    case SDLK_F1: mode = CAM_FILM; break;
                    case SDLK_F2: mode = CAM_CHASE; break;
                    case SDLK_F3: mode = CAM_ORBIT; break;
                    case SDLK_F4: mode = CAM_LOCK; break;
                    case SDLK_F5: mode = CAM_FLYBY; break;
                    case SDLK_0: reset_external(&external); break;
                    case SDLK_TAB:
                        chase = follow_slot(film, film_time, chase,
                                            event.key.mod & SDL_KMOD_SHIFT ? -1 : 1);
                        mode = external.mode ? external.mode : external.last;
                        break;
                    }
                    if (mode >= 0)
                        select_camera(&external, mode, window, &cam);
                }
                if (event.key.key == SDLK_L && !event.key.repeat)
                    wire = !wire;
                if (event.key.key == SDLK_B && !event.key.repeat)
                    full_bright = !full_bright;
                if (event.key.key == SDLK_3 && !event.key.repeat && !vr)
                    v3d.stereo = (v3d.stereo + 1) % STEREO_MODES;
                if (event.key.key == SDLK_PAGEUP || event.key.key == SDLK_PAGEDOWN) {
                    float k = event.key.key == SDLK_PAGEUP ? 1.25f : 0.8f;
                    if (vr) {
                        world_scale(&headset, event.key.key == SDLK_PAGEUP ? 1 : -1);
                    } else {
                        v3d.eye_distance = fminf(fmaxf(v3d.eye_distance * k, 0.01f), 10000.f);
                    }
                }
                if ((event.key.key == SDLK_HOME || event.key.key == SDLK_END) && !vr) {
                    float k = event.key.key == SDLK_END ? 1.25f : 0.8f;
                    v3d.convergence = fminf(fmaxf(v3d.convergence * k, 1.f), 1000000.f);
                }
                if (event.key.key == SDLK_R && !event.key.repeat && vr)
                    vr_recenter(vr);
                if (event.key.key == SDLK_H && !event.key.repeat && vr)
                    headset.level = !headset.level;
            }
            /* A drag orbits the external cameras, so a click counts on
             * release. The free camera looks around without a button. */
            if (event.type == SDL_EVENT_MOUSE_MOTION && click && !cam.on) {
                click_travel += hypotf(event.motion.xrel, event.motion.yrel);
                click = click_travel <= CLICK_TRAVEL;
            }
            if (!cam.on && external.mode != CAM_FILM) {
                if (event.type == SDL_EVENT_MOUSE_MOTION && !click &&
                    (event.motion.state & SDL_BUTTON_LMASK) && external.mode != CAM_FLYBY) {
                    external.orbit.yaw += event.motion.xrel * FREE_MOUSE;
                    external.orbit.pitch -= event.motion.yrel * FREE_MOUSE;
                }
                if (event.type == SDL_EVENT_MOUSE_WHEEL) {
                    float scale = expf(event.wheel.y * 0.15f);
                    if (external.mode == CAM_FLYBY || (SDL_GetModState() & SDL_KMOD_SHIFT))
                        external.zoom *= scale;
                    else
                        external.orbit.distance /= scale;
                }
            }
            if (event.type == SDL_EVENT_MOUSE_MOTION && cam.on && cam.ready && !cam.eat_mouse) {
                cam.mouse_dx += event.motion.xrel;
                cam.mouse_dy += event.motion.yrel;
            }
            if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED && cam.on) {
                SDL_SetWindowRelativeMouseMode(window, true);
                cam.eat_mouse = 2;
                cam.mouse_dx = 0;
                cam.mouse_dy = 0;
            }
            if (event.type == SDL_EVENT_GAMEPAD_REMOVED && pad &&
                event.gdevice.which == SDL_GetGamepadID(pad)) {
                SDL_CloseGamepad(pad);
                pad = NULL;
                open_gamepad(&pad);
            } else if (event.type == SDL_EVENT_GAMEPAD_ADDED && !pad) {
                open_gamepad(&pad);
            } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && pad &&
                       event.gbutton.which == SDL_GetGamepadID(pad)) {
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_START)
                    menu_open(&menu, window);
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_BACK)
                    free_set(window, &cam, !cam.on);
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK)
                    select_camera(&external, (external.mode + 1) % CAM_COUNT, window, &cam);
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
                    chase = follow_slot(film, film_time, chase, 1);
                    select_camera(&external, external.mode ? external.mode : external.last, window, &cam);
                }
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH)
                    paused = !paused;
                if (event.gbutton.button == SDL_GAMEPAD_BUTTON_NORTH && vr)
                    vr_recenter(vr);
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                event.button.button == SDL_BUTTON_LEFT) {
                float t = cam.on || film->frames <= 0 ? -1.f :
                          timeline_position(window, event.button.x, event.button.y);
                if (t >= 0) {
                    film_time = t * (double)film->frames;
                    seeking = true;
                }
                click = t < 0;
                click_travel = 0;
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_UP &&
                event.button.button == SDL_BUTTON_LEFT) {
                if (click)
                    paused = !paused;
                click = false;
            }
        }
        if (running && browse_take(&browser, next)) {
            result = APP_FILM;
            running = 0;
        }
        if (!running)
            break;
        if (want_models) {
            /* The viewer runs in this window and comes back to the
             * film where it was, starting on the followed object. */
            want_models = 0;
            film_audio_update(audio, film_time, false);
            unsigned shape = chase >= 0 ? shape_at(&film->slots[chase], film_time) : 0;
#ifdef __EMSCRIPTEN__
            webxr_enable(0);
#endif
            int r = view_models(&gl, shape, -1, NULL, NULL, 1, 0, 0, false, film->path, next);
            if (r != APP_BACK) {
                result = r;
                break;
            }
#ifdef __EMSCRIPTEN__
            webxr_enable(1);
#endif
            SDL_SetWindowTitle(window, film->title[0] ? film->title : "stunt-film");
            menu_close(window, &cam);
            last = SDL_GetTicks();
            continue;
        }
        if (cam.eat_mouse)
            cam.eat_mouse--;
        if (!capturing) {
            Uint64 now = SDL_GetTicks();
            dt = (double)(now - last) / 1000.0;
            last = now;
            double pad_dt = dt > 0.1 ? 0.1 : dt;
            /* The menu and the browser own the gamepad while open. */
            SDL_Gamepad *play_pad = menu.open || browser.open ? NULL : pad;
            seek_pad(play_pad, &film_time, pad_dt, &pad_seek, &pad_seek_until);
            step_pad(play_pad, &film_time, pad_dt, &pad_step, &pad_step_until, &paused);
            bool hovering = false;
            if (!cam.on && !menu.open && !browser.open && SDL_GetMouseFocus() == window) {
                float x, y;
                SDL_GetMouseState(&x, &y);
                hovering = timeline_position(window, x, y) >= 0;
            }
            if (seeking || pad_seek || pad_step || hovering)
                timeline_until = now + TIMELINE_MS;
            show_timeline = now < timeline_until;
            if (!paused)
                film_time += dt * TICK_HZ;
        }

        VrEye xr[2];
#ifdef __EMSCRIPTEN__
        int view_count = vr ? webxr_views(xr) : 0;
#else
        int vr_state = VR_IDLE;
        if (vr) {
            vr_state = vr_begin_frame(vr, xr);
            if (vr_exit_requested(vr)) {
                vr = NULL; /* The caller closes it. */
                SDL_GL_SetSwapInterval(1);
            } else if (!vr_paced(vr) && !capturing && vr_state != VR_RENDER)
                SDL_Delay(10);
        }
        int view_count = vr_state == VR_RENDER ? 2 : 0;
#endif
        int vr_live = view_count > 0;
        if (!vr_live) {
            /* A trigger held on the way back must be released first. */
            controls = (VrControls){.hand = controls.hand, .hover = -1.f, .pressed = {true, true},
                                    .menu = {true, true}, .squeeze = {true, true}};
        } else if (vr_controls(&controls, vr, panel_geometry(&headset), window, film, menu.open,
                               browser.open, dt, &film_time, &paused)) {
            timeline_until = SDL_GetTicks() + TIMELINE_MS;
            show_timeline = true;
        }
        if (film_time < 0)
            film_time = 0;
        if (film->frames > 0 && film_time > film->frames)
            film_time = film->frames;
        /* The game stops its sound when the film ends. Hold it during a
         * drag instead of restarting it at every position. */
        film_audio_update(audio, film_time, !paused && !controls.scrubbing &&
                          (film->frames <= 0 || film_time < film->frames));

        Shot shot = shot_at(film, film_time);
        if (chase < 0 || !followable(&film->slots[chase], film_time))
            chase = follow_slot(film, film_time, -1, 1);
        int eye_slot = shot.camera >= 0 ? shot.camera : 0;
        Sample hero = pose_at(&film->slots[eye_slot], film_time);
        int use_film = hero.has_pos && (external.mode == CAM_FILM || chase < 0);
        if (!use_film && chase >= 0)
            hero = pose_at(&film->slots[chase], film_time);
        int w = 1, h = 1;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        /* The window rectangle of the first eye sets the aspect and the
         * pixel size. 4:3 draws the scene on the largest 4:3 frame in
         * that rectangle, the shape of the game's screen, with black
         * bars beside it. */
        int stereo = vr ? STEREO_OFF : v3d.stereo;
        int vx, vy, vw, vh;
        stereo_region(stereo, 0, w, h, &vx, &vy, &vw, &vh);
        fit43(v3d.aspect43, &vx, &vy, &vw, &vh);
        int sat = PALETTE_GRADE_UNITY, bri = PALETTE_GRADE_UNITY, sun = 0;
        grade_at(film, film_time, &sat, &bri, &sun);
        /* B holds channel 14 at full. That covers the title plate and
         * every other brightness fade. Saturation and the time of day
         * still follow the film. */
        if (full_bright)
            bri = PALETTE_GRADE_UNITY;
        /* This also points sun_light for the shading below. */
        Grade grade;
        grade_build(&grade, sat, bri, sun);

        float world_x = hero.x, world_y = hero.y, world_z = hero.z;
        /* The projection's aspect. Pixel shape Game shrinks the view
         * vertically so the scene comes out stretched like the game's. */
        float stretch = v3d.game_pixels && !vr_live ? GAME_PIXEL_ASPECT : 1.f;
        float aspect = (float)vw / (float)vh * stretch;
        float view[16];
        float step_dt = dt > 0.1 ? 0.1f : (float)dt;
        float film_zoom = shot_zoom(film, film_time);
        float zoom = film_zoom;
        if (use_film) {
            float yaw = hero.has_ang ? hero.yaw * radians_per_turn : 0;
            float pitch = hero.has_ang ? hero.pitch * radians_per_turn : 0;
            float roll = hero.has_ang ? hero.roll * radians_per_turn : 0;
            object_basis(view, yaw, pitch, roll);
        } else {
            if (!cam.on && !menu.open && !browser.open && external.mode != CAM_FILM)
                external_move(&external, pad, step_dt);
            external_view(&external, hero, view);
            world_x = external.eye[0];
            world_y = external.eye[1];
            world_z = external.eye[2];
            zoom = FLIGHT_DEFAULT_ZOOM * external.zoom;
        }
        float fovy = flight_fovy(zoom, aspect);
        if (cam.on) {
            if (!cam.ready)
                free_seed(&cam, view, world_x, world_y, world_z, zoom);
            if (!menu.open && !browser.open)
                free_move(&cam, pad, step_dt);
            free_view(&cam, aspect, view, &fovy);
            world_x = cam.x;
            world_y = cam.y;
            world_z = cam.z;
        }
        /* The headset sets the field of view, and the head turns the
         * camera. */
        if (vr_live && headset.level)
            level_view(view);
        float pixel = 2.f * tanf(fovy * 0.5f) / (float)vh;
        if (vr_live)
            pixel = (xr[0].tan_up - xr[0].tan_down) / (float)xr[0].height;

        SceneObject objects[MAX_SLOTS];
        int tick = (int)film_time;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            Slot *slot = &film->slots[i];
            objects[i] = (SceneObject){
                .pose = pose_at(slot, film_time),
                .shape = shape_at(slot, film_time),
                .camera = slot->camera,
                .flags = word_at_time(&slot->definitions, film_time),
                .parameter = model_parameter_at(slot, tick),
            };
        }
        Scene scene = build_scene(objects, MAX_SLOTS, use_film && !cam.on ? eye_slot : -1,
                                  mesh_runtime_at(film, tick), world_x, world_y, world_z,
                                  pixel, &grade, wire, hero.has_pos || cam.on, textures);

        int eyes = vr_live ? view_count : (stereo == STEREO_OFF ? 1 : 2);
        SceneView views[2] = {0};
        Head head;
        if (vr_live)
            head = xr_head(xr, eyes, view, headset.scale);
        for (int e = 0; e < eyes; e++) {
            SceneView *v = &views[e];
            if (vr_live) {
                xr_view(v, &xr[e], view, headset.scale, &head);
                continue;
            }
            stereo_region(stereo, e, w, h, &v->x, &v->y, &v->w, &v->h);
            fit43(v3d.aspect43, &v->x, &v->y, &v->w, &v->h);
            v->fov = symmetric_fov(fovy, (float)v->w / (float)v->h * stretch);
            if (eyes == 1) {
                memcpy(v->view, view, sizeof v->view);
            } else {
                /* Shift the frusta so the eyes meet at convergence. */
                StereoEye se = {.rot = {1, 0, 0, 0, 1, 0, 0, 0, 1}};
                se.pos[0] = (e == 0 ? -0.5f : 0.5f) * v3d.eye_distance;
                float shift = se.pos[0] / v3d.convergence;
                v->fov.left -= shift;
                v->fov.right -= shift;
                eye_view(v->view, &se, view);
            }
        }
        prepare_views(&gl, &scene, views, eyes);

        char label[96];
        if (show_timeline) {
            if (cam.on)
                snprintf(label, sizeof label, "FREE");
            else if (external.mode != CAM_FILM && chase < 0)
                snprintf(label, sizeof label, "NO TARGET");
            else if (external.mode == CAM_FILM && shot.camera > 0)
                snprintf(label, sizeof label, "CAM %d", shot.camera);
            else if (external.mode == CAM_FILM)
                snprintf(label, sizeof label, "COCKPIT");
            else
                snprintf(label, sizeof label, "%s %d  %.1fX",
                         camera_names[external.mode], chase, external.zoom);
            if (wire) {
                size_t used = strlen(label);
                snprintf(label + used, sizeof label - used, "  WIRE");
            }
            if (full_bright) {
                size_t used = strlen(label);
                snprintf(label + used, sizeof label - used, "  BRIGHT");
            }
            stereo_label(label, sizeof label, &v3d, vr_live, headset.scale, headset.level);
        }
        enum { HUD_CAP = 16384 };
        static float hud[HUD_CAP * 6];

        if (vr_live) {
#ifndef __EMSCRIPTEN__
            if (!vr_set_samples(vr, headset.samples[headset.msaa]))
                headset.msaa = 0;
#endif
            for (int e = 0; e < view_count; e++) {
                vr_bind_eye(vr, e);
                draw_scene(&gl, &scene, &views[e]);
                /* The titles, and the HUD and the menu while they are
                 * wanted, on a panel ahead of the seat. */
                float pm[16];
                panel_mvp(pm, &xr[e], panel_geometry(&headset));
                glViewport(xr[e].x, xr[e].y, xr[e].width, xr[e].height);
                glUniformMatrix4fv(mvp_loc, 1, GL_FALSE, pm);
                if (!cam.on && external.mode == CAM_FILM)
                    draw_overlay(build_title(film, film_time, PANEL_W, PANEL_H));
                if (show_timeline)
                    draw_tris(hud, build_hud(hud, HUD_CAP, film, film_time, label, PANEL_W,
                                             controls.hover));
                draw_overlay(build_menu(&menu, PANEL_W, PANEL_H));
                draw_overlay(build_browser(&browser, PANEL_W, PANEL_H));
                /* Keep the laser out of the picture while the film plays. */
                if (controls.hit.hit && (menu.open || browser.open || show_timeline))
                    draw_laser(&controls.ray, controls.hit, panel_geometry(&headset));
#ifndef __EMSCRIPTEN__
                vr_finish_eye(vr, e);
#endif
            }
            vr_end_frame(vr);
#ifdef __EMSCRIPTEN__
            present_window(window);
            continue;
#else
            vr_mirror(vr, w, h, headset.eyes, headset.crop, false, NULL);
#endif
        } else {
            if (v3d.aspect43 || stereo == STEREO_SIDE_BY_SIDE || stereo == STEREO_CROSS) {
                glViewport(0, 0, w, h);
                glClearColor(0.f, 0.f, 0.f, 1.f);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            for (int e = 0; e < eyes; e++) {
                if (stereo == STEREO_ANAGLYPH) {
                    if (e == 0)
                        glColorMask(GL_TRUE, GL_FALSE, GL_FALSE, GL_TRUE);
                    else
                        glColorMask(GL_FALSE, GL_TRUE, GL_TRUE, GL_TRUE);
                }
                draw_scene(&gl, &scene, &views[e]);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                if (stereo == STEREO_SIDE_BY_SIDE || stereo == STEREO_CROSS) {
                    int tx, ty, tw, th;
                    stereo_region(stereo, e, w, h, &tx, &ty, &tw, &th);
                    if (!cam.on && external.mode == CAM_FILM)
                        draw_title(&gl, film, film_time, tx, ty, tw, th);
                }
            }
            if (!cam.on && external.mode == CAM_FILM && stereo != STEREO_SIDE_BY_SIDE && stereo != STEREO_CROSS)
                draw_title(&gl, film, film_time, 0, 0, w, h);
        }
        glViewport(0, 0, w, h);

        if (capturing) {
            glFinish();
            if (save_bmp(capture_path[capture_i], w, h)) {
                result = 1;
                break;
            }
            fprintf(stderr, "frame %d camera %d zoom %.0f -> %s\n",
                    tick, shot.camera, film_zoom, capture_path[capture_i]);
            if (++capture_i >= capture_n)
                break;
            continue;
        }

        float hud_m[16];
        ortho(hud_m, (float)w, (float)h);
        glUniformMatrix4fv(mvp_loc, 1, GL_FALSE, hud_m);
        if (show_timeline)
            draw_tris(hud, build_hud(hud, HUD_CAP, film, film_time, label, (float)w, -1.f));
        draw_overlay(build_menu(&menu, w, h));
        draw_overlay(build_browser(&browser, w, h));
        present_window(window);
    }
#ifdef __EMSCRIPTEN__
    /* The session carries on into the next film. */
    if (result != APP_FILM)
        webxr_enable(0);
#else
    vr_save_settings(&headset);
#endif
    film_audio_close(audio);
    if (pad)
        SDL_CloseGamepad(pad);
    glDeleteBuffers(1, &gl.sky_dome);
    glDeleteTextures(2, gl.ao_texture);
    glDeleteRenderbuffers(1, &gl.ao_buffer);
    glDeleteFramebuffers(1, &gl.ao_frame);
    glDeleteTextures(256, textures);
    *v3d_io = v3d;
    return result;
}

/* The model viewer shows one RES shape at a time, either alone on an
 * orbit around its bounds or at one of its island placements with the
 * island around it. Both use the film's draw path. */
typedef struct {
    float cx, cy, cz, radius;
    float lo[3], hi[3];
} Bounds;

static void bounds_grow(Bounds *b, float x, float y, float z, float r)
{
    float p[3] = {x, y, z};
    for (int k = 0; k < 3; k++) {
        if (p[k] - r < b->lo[k])
            b->lo[k] = p[k] - r;
        if (p[k] + r > b->hi[k])
            b->hi[k] = p[k] + r;
    }
}

static void mesh_bounds(const Mesh *mesh, Bounds *b)
{
    for (int k = 0; k < 3; k++) {
        b->lo[k] = 1e30f;
        b->hi[k] = -1e30f;
    }
    for (int i = 0; mesh && i < mesh->verts; i++)
        bounds_grow(b, mesh->xyzrgb[i * 6], mesh->xyzrgb[i * 6 + 1], mesh->xyzrgb[i * 6 + 2], 0);
    for (int i = 0; mesh && i < mesh->line_verts; i++)
        bounds_grow(b, mesh->line_xyzrgb[i * 6], mesh->line_xyzrgb[i * 6 + 1],
                    mesh->line_xyzrgb[i * 6 + 2], 0);
    for (int i = 0; mesh && i < mesh->circle_count; i++)
        bounds_grow(b, mesh->circles[i].x, mesh->circles[i].y, mesh->circles[i].z,
                    mesh->circles[i].radius);
    for (int i = 0; mesh && i < mesh->billboard_count; i++)
        bounds_grow(b, mesh->billboards[i].x, mesh->billboards[i].y, mesh->billboards[i].z,
                    mesh->billboards[i].side * 0.5f);
    if (b->lo[0] > b->hi[0]) {
        for (int k = 0; k < 3; k++)
            b->lo[k] = b->hi[k] = 0;
    }
    b->cx = (b->lo[0] + b->hi[0]) * 0.5f;
    b->cy = (b->lo[1] + b->hi[1]) * 0.5f;
    b->cz = (b->lo[2] + b->hi[2]) * 0.5f;
    float dx = b->hi[0] - b->lo[0], dy = b->hi[1] - b->lo[1], dz = b->hi[2] - b->lo[2];
    b->radius = 0.5f * sqrtf(dx * dx + dy * dy + dz * dz);
    if (b->radius < 1.f)
        b->radius = 1.f;
}

static int push_line(float **buffer, int n, int *cap, const float a[3], const float b[3],
                     float r, float g, float bl)
{
    if (n + 2 > *cap) {
        int next = *cap ? *cap * 2 : 1024;
        float *grown = realloc(*buffer, (size_t)next * 6 * sizeof(float));
        if (!grown)
            return n;
        *buffer = grown;
        *cap = next;
    }
    const float *end[2] = {a, b};
    for (int e = 0; e < 2; e++) {
        float *v = *buffer + (n + e) * 6;
        v[0] = end[e][0];
        v[1] = end[e][1];
        v[2] = end[e][2];
        v[3] = r;
        v[4] = g;
        v[5] = bl;
    }
    return n + 2;
}

/* The twelve edges of lo..hi, moved by -eye. */
static int push_box(float **buffer, int n, int *cap, const float lo[3], const float hi[3],
                    const float eye[3])
{
    for (int edge = 0; edge < 12; edge++) {
        int axis = edge / 4, other = edge % 4;
        float a[3], b[3];
        for (int k = 0, bit = 0; k < 3; k++) {
            if (k == axis) {
                a[k] = lo[k];
                b[k] = hi[k];
            } else {
                a[k] = b[k] = (other >> bit++) & 1 ? hi[k] : lo[k];
            }
            a[k] -= eye[k];
            b[k] -= eye[k];
        }
        n = push_line(buffer, n, cap, a, b, 1.f, 0.9f, 0.2f);
    }
    return n;
}

typedef struct {
    unsigned *ids;
    int count;
    int current;
    int *places;
    int place_count;
    int place_cap;
    int place;
} ModelList;

static void model_places(ModelList *list)
{
    list->place_count = 0;
    unsigned want = list->ids[list->current];
    int total = island_instance_count();
    for (int i = 0; i < total; i++) {
        unsigned shape;
        if (!island_instance(i, &shape, NULL, NULL, NULL) || shape != want)
            continue;
        if (list->place_count >= list->place_cap) {
            int next = list->place_cap ? list->place_cap * 2 : 64;
            int *grown = realloc(list->places, (size_t)next * sizeof *grown);
            if (!grown)
                return;
            list->places = grown;
            list->place_cap = next;
        }
        list->places[list->place_count++] = i;
    }
    if (list->place >= list->place_count)
        list->place = list->place_count ? list->place_count - 1 : -1;
}

static int model_find(const ModelList *list, unsigned shape)
{
    for (int i = 0; i < list->count; i++)
        if (list->ids[i] == shape)
            return i;
    return -1;
}

static int model_list(ModelList *list)
{
    memset(list, 0, sizeof *list);
    list->place = -1;
    int total = mesh_shape_ids(NULL, 0);
    if (total <= 0)
        return 0;
    list->ids = malloc((size_t)total * sizeof *list->ids);
    if (!list->ids)
        return 0;
    mesh_shape_ids(list->ids, total);
    for (int i = 0; i < total; i++)
        if (mesh_shape(list->ids[i]))
            list->ids[list->count++] = list->ids[i];
    return list->count;
}

/* The library title and the model's name, as in "Planes: Pitts
 * Special". Only the title when the table has no name for the model,
 * and empty for the scenery archives, which have no table. */
static void shape_label(unsigned shape, char *out, size_t size)
{
    char group[64], name[64];
    mesh_shape_group(shape, group, sizeof group);
    mesh_shape_name(shape, name, sizeof name);
    if (group[0] && name[0])
        snprintf(out, size, "%s: %s", group, name);
    else
        snprintf(out, size, "%s", group[0] ? group : name);
}

/* --list-models prints one row per drawable shape. */
static int list_models(void)
{
    ModelList list;
    if (!model_list(&list)) {
        fprintf(stderr, "stunt-film: no models found\n");
        return 1;
    }
    for (list.current = 0; list.current < list.count; list.current++) {
        unsigned shape = list.ids[list.current];
        const Mesh *mesh = mesh_shape(shape);
        Bounds b;
        mesh_bounds(mesh, &b);
        model_places(&list);
        char name[160];
        shape_label(shape, name, sizeof name);
        printf("%04x  %-12s %3u  verts %5d  lines %4d  circles %3d  sprites %3d  "
               "size %6.0f  x %.1f..%.1f  y %.1f..%.1f  z %.1f..%.1f  places %4d  %s\n",
               shape, mesh_archive_file(shape), shape & 0xff, mesh->verts,
               mesh->line_verts, mesh->circle_count, mesh->billboard_count,
               2.f * b.radius, b.lo[0], b.hi[0], b.lo[1], b.hi[1], b.lo[2], b.hi[2],
               list.place_count, name);
    }
    free(list.ids);
    free(list.places);
    return 0;
}

/* The buffers that draw_model_alone keeps from one draw to the next. */
typedef struct {
    Faces ranks[MESH_PAINTER_RANKS];
    MeshCircle *circles;
    MeshBillboard *sprites;
} ModelBuffers;

static void model_buffers_free(ModelBuffers *mb)
{
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++)
        for (int side = 0; side < 2; side++)
            free(mb->ranks[rank].verts[side]);
    free(mb->circles);
    free(mb->sprites);
    memset(mb, 0, sizeof *mb);
}

/* Draws mesh at the origin, seen from -rel, with the mvp already
 * set. viewport_h is the height of the viewport in pixels, for the
 * width of lines and circles. */
static void draw_model_alone(const Gl *gl, ModelBuffers *mb, const Mesh *mesh,
                             SpriteView view, const float mvp[16], float fovy,
                             int viewport_h, const float rel[3], int wire, GLuint textures[256])
{
    const int model_steps = island_terrain_ranks();
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++)
        clear_faces(&mb->ranks[rank]);
    const float pixel = 2.f * tanf(fovy * 0.5f) / (float)(viewport_h > 0 ? viewport_h : 1);
    append_surfaces(mb->ranks, wire, mesh, 0, 0, pixel,
                   NULL, rel[0], rel[1], rel[2]);
    for (int rank = 0; rank < MESH_PAINTER_RANKS; rank++)
        draw_layered(&mb->ranks[rank], model_steps + rank,
                     rank == MESH_PAINTER_RANKS - 1, wire, NULL);
    static float *model_line_buf;
    static int model_line_cap;
    int model_lines = place_lines(&model_line_buf, &model_line_cap, mesh,
                                  NULL, rel[0], rel[1], rel[2]);
    static float *model_line_tris;
    static int model_line_tri_cap;
    int model_tris = 0;
    append_wide_lines(&model_line_tris, &model_tris, &model_line_tri_cap, model_line_buf,
                      model_lines, pixel, line_half_width(mesh), false);
    if (model_tris) {
        glUniform1f(gl->bias, (float)(model_steps + 1) * DEPTH_STEP);
        draw_wide_lines(model_line_tris, model_tris);
        glUniform1f(gl->bias, 0.f);
    }
    free(mb->circles);
    free(mb->sprites);
    mb->circles = malloc((size_t)(mesh->circle_count + 1) * sizeof *mb->circles);
    mb->sprites = malloc((size_t)(mesh->billboard_count + 1) * sizeof *mb->sprites);
    if (mb->circles && mb->sprites) {
        for (int i = 0; i < mesh->circle_count; i++) {
            mb->circles[i] = mesh->circles[i];
            mb->circles[i].x += rel[0];
            mb->circles[i].y += rel[1];
            mb->circles[i].z += rel[2];
        }
        for (int i = 0; i < mesh->billboard_count; i++) {
            mb->sprites[i] = mesh->billboards[i];
            mb->sprites[i].x += rel[0];
            mb->sprites[i].y += rel[1];
            mb->sprites[i].z += rel[2];
        }
        if (!wire)
            painter_offset(model_steps);
        const float origin[3] = {0.f, 0.f, 0.f};
        draw_circles(mb->circles, mesh->circle_count, view, mvp, origin, viewport_h, wire);
        glUniform1i(gl->textured, wire ? 0 : 1);
        draw_billboards(mb->sprites, mesh->billboard_count, view, origin, textures, wire);
        glUniform1i(gl->textured, 0);
    }
}

/* Model coordinates in feet. The cut is fixed to the airframe even
 * when the viewer leans out of the seat. */
typedef struct {
    Cockpit panel;
    float height, forward, half_width;
    float cut[3];
    bool open_top;
} PilotSeat;

static const PilotSeat *pilot_seat(unsigned shape)
{
    /* Indexed by the low byte of PLANES.RES. Closed cockpits follow
     * the canopy vertices. Open craft cut away just the pilot's head.
     * A zero cabin width leaves the original unobstructed view. */
    static const PilotSeat seats[] = {
        [0x02] = {COCKPIT_JET, 2.45f, 11, 1.45f, {1.8f, 1.5f, 5}}, /* F86 Sabre */
        [0x03] = {COCKPIT_NONE, -1.2f, -.25f, 0, {.65f, .55f, .7f}}, /* Hang Glider */
        [0x04] = {COCKPIT_BIPLANE, 1.9f, 1.55f, 1.15f, {.85f, .7f, .8f}}, /* Fokker DR.1 */
        [0x05] = {COCKPIT_LIGHT, 2.65f, -2.5f, 1.45f, {1.8f, 1.7f, 2.6f}, true}, /* Pitts Special */
        [0x06] = {COCKPIT_FIGHTER, 3.1f, .2f, 1.35f, {1.65f, 1.8f, 4.7f}}, /* P51D Mustang */
        [0x07] = {COCKPIT_NONE, 2, 14.2f, 0, {.8f, .75f, .85f}}, /* Curtis June Bug */
        [0x08] = {COCKPIT_NONE, 1, .5f, 0, {.7f, .65f, .65f}}, /* Paraglider */
        [0x09] = {COCKPIT_JET, 4, 18.5f, 1.45f, {1.6f, 1.5f, 5.2f}}, /* F16C Falcon */
        [0x0a] = {COCKPIT_JET, 4, 8.5f, 1.5f, {2.7f, 1.6f, 5}}, /* F/A18 Hornet */
        [0x0b] = {COCKPIT_JET, 2.95f, 13, 1.4f, {1.85f, 1.25f, 4}}, /* Mirage 2000 */
        [0x0c] = {COCKPIT_JET, 2.65f, 10, 1.45f, {1.9f, 1.9f, 5.2f}}, /* Red Hawk */
        [0x0d] = {COCKPIT_JET, 3.9f, 7, 1.45f, {3.8f, 2.5f, 7.8f}}, /* MiG 25 Foxbat */
        [0x0e] = {COCKPIT_NONE, .63f, .98f, 0, {.32f, .35f, .32f}}, /* Duck */
        [0x0f] = {COCKPIT_JET, 4, 15.5f, 1.5f, {2.6f, 1.8f, 4.8f}}, /* A10 Thunderbolt */
        [0x10] = {COCKPIT_JET, 4, 11.6f, 1.65f, {4.5f, 2.2f, 4}}, /* A6E Intruder */
        [0x11] = {COCKPIT_LIGHT, .65f, 2, 1.75f, {1.78f, 1.4f, 3.3f}}, /* Cessna 172 */
        [0x12] = {COCKPIT_AIRLINER, .35f, 6.5f, 2.1f, {3.5f, 1.9f, 4}}, /* Learjet 60 */
        [0x13] = {COCKPIT_FIGHTER, 4.25f, 4.4f, 1.3f, {1.3f, 1.4f, 6.4f}}, /* Mitsubishi Zero */
        [0x14] = {COCKPIT_FIGHTER, 3.15f, .2f, 1.25f, {1.2f, 1.1f, 2.4f}}, /* Messer. BF109G */
        [0x15] = {COCKPIT_FIGHTER, 3.2f, 9.5f, 1.35f, {1.4f, 1.4f, 3.8f}}, /* P38 Lightning */
        [0x17] = {COCKPIT_JET, 4.75f, 10, 1.55f, {3.8f, 2.4f, 5}}, /* F15C Eagle */
        [0x18] = {COCKPIT_BIPLANE, 2.55f, -1.5f, 1.3f, {1.1f, 1, 1.6f}}, /* Bristol Bulldog */
        [0x19] = {COCKPIT_BIPLANE, 2.4f, -.9f, 1.3f, {1.05f, .95f, 1.35f}}, /* Sopwith Camel */
        [0x1a] = {COCKPIT_FIGHTER, 4.65f, .9f, 1.4f, {1.45f, 1.5f, 3.3f}}, /* F4U Corsair */
        [0x1b] = {COCKPIT_FIGHTER, 3.15f, .1f, 1.25f, {1.2f, 1.1f, 2.4f}}, /* Spitfire */
        [0x1c] = {COCKPIT_AIRLINER, 5.1f, 19, 2.2f, {6, 2.4f, 5}}, /* B2 Stealth Bomber */
        [0x1d] = {COCKPIT_JET, -.55f, 9.5f, 1.45f, {3, 2.8f, 4.5f}}, /* F117A Stealth */
        [0x1e] = {COCKPIT_JET, 4, 10, 1.5f, {3.8f, 2.4f, 5}}, /* MiG 29 Fulcrum */
        [0x1f] = {COCKPIT_JET, -1.5f, 29, 1.45f, {1.6f, 1.4f, 3}}, /* SR71 Blackbird */
        [0x20] = {COCKPIT_AIRLINER, 5.45f, 34.8f, 2.4f, {5, 2.3f, 4}}, /* Douglas DC10 */
        [0x21] = {COCKPIT_AIRLINER, 5.45f, 34.8f, 2.4f, {5, 2.3f, 4}}, /* Boeing 727 */
        [0x22] = {COCKPIT_AIRLINER, 4.7f, 26.8f, 2.4f, {5, 2.2f, 4}}, /* Boeing 737 */
        [0x23] = {COCKPIT_AIRLINER, 14.5f, 16, 2.5f, {8, 3.4f, 4}}, /* Boeing 747 */
        [0x24] = {COCKPIT_LIGHT, 2.6f, 2, 1.85f, {2.3f, 1.6f, 4.3f}}, /* Piper Cherokee */
        [0x25] = {COCKPIT_FIGHTER, 2.65f, 10, 1.35f, {1.3f, 1.2f, 4}}, /* Messer. BF110 */
        [0x26] = {COCKPIT_FIGHTER, 2.25f, 6.4f, 1.3f, {1.4f, 1.1f, 5}}, /* Junkers 87D Stuka */
        [0x27] = {COCKPIT_LIGHT, 2.8f, 2, 1.85f, {2.4f, 1.8f, 6.6f}}, /* V-35 Bonanza */
        [0x28] = {COCKPIT_JET, 2.5f, 8.4f, 1.4f, {1.5f, 1.2f, 4}}, /* Lockheed Tr1 */
        [0x2a] = {COCKPIT_BIPLANE, 1.75f, -1.9f, 1.25f, {1.1f, .95f, 1.25f}}, /* Curtis Jenny */
        [0x2b] = {COCKPIT_JET, 4, 9, 1.5f, {3, 2.6f, 7.6f}}, /* F4E Phantom */
        [0x2c] = {COCKPIT_AIRLINER, 9.1f, 60, 2.25f, {4.5f, 2.5f, 4}}, /* Tupolev 142 Bear */
        [0x2d] = {COCKPIT_BIPLANE, 1.43f, 1.6f, 1.1f, {.7f, .6f, .8f}}, /* Sopwith Triplane */
        [0x2e] = {COCKPIT_JET, .3f, 5.7f, 1.35f, {1.8f, 1.4f, 4.3f}}, /* MiG 15 Midget */
        [0x2f] = {COCKPIT_FIGHTER, 2.1f, 16.8f, 1.55f, {1.7f, 1.6f, 3.3f}}, /* Junkers JU88A */
        [0x30] = {COCKPIT_AIRLINER, 6, 17.4f, 2.4f, {6, 2, 3.6f}}, /* E3 AWACS */
        [0x31] = {COCKPIT_NONE, .87f, 2.75f, 0, {.5f, .6f, .7f}}, /* Pterodactyl */
        [0x34] = {COCKPIT_AIRLINER, 6, 16.4f, 2.25f, {5.2f, 2.3f, 3.8f}}, /* Space Shuttle */
    };
    if ((shape >> 8) != 0x7f)
        return NULL;
    unsigned id = shape & 0xff;
    /* Alternate liveries and aircraft sharing the same cockpit mesh. */
    switch (id) {
    case 0x16: id = 0x0c; break; /* Hawk */
    case 0x29: id = 0x28; break; /* U2 */
    case 0x32: id = 0x09; break; /* Silver Falcon */
    case 0x33: id = 0x06; break; /* Military P51 */
    case 0x35: id = 0x23; break; /* Shuttle on 747 */
    case 0x36: case 0x37: case 0x38: id = 0x2a; break; /* Jennys */
    }
    return id >= 2 && id < SDL_arraysize(seats) ? &seats[id] : NULL;
}

/* A beam along the line between two cross sections at fixed x. */
static void cabin_beam(float x, float width, float y, float z,
                       float end_y, float end_z, float thickness, float shade)
{
    float p[8][6];
    for (int i = 0; i < 8; ++i) {
        float c = shade * ((i & 2) ? 1.f : 0.62f);
        p[i][0] = x + ((i & 1) ? width : 0);
        p[i][1] = (i & 4) ? end_y : y;
        p[i][2] = ((i & 4) ? end_z : z) + ((i & 2) ? thickness : 0);
        p[i][3] = c;
        p[i][4] = c * 1.08f;
        p[i][5] = c * 1.16f;
    }
    static const GLubyte faces[] = {
        0,1,5, 0,5,4, 2,3,7, 2,7,6, 0,2,6, 0,6,4,
        1,3,7, 1,7,5, 0,1,3, 0,3,2, 4,5,7, 4,7,6
    };
    float triangles[SDL_arraysize(faces)][6];
    for (size_t i = 0; i < SDL_arraysize(faces); i++)
        memcpy(triangles[i], p[faces[i]], sizeof p[0]);
    draw_tris(triangles[0], SDL_arraysize(faces));
}

static void draw_cabin(const PilotSeat *seat)
{
    float w = seat->half_width;
    bool roof = seat->panel == COCKPIT_AIRLINER ||
                (seat->panel == COCKPIT_LIGHT && !seat->open_top);
    cabin_beam(-w, 2*w, -3.9f, -2, -3.8f, -2, 5, .13f);
    cabin_beam(-w, 2*w, -3.8f, -2, -.8f, -2, .12f, .22f);
    cabin_beam(-w, 2*w, -3.8f, 2.4f, -.65f, 2.4f, .45f, .19f);
    cabin_beam(-w, 2*w, -.74f, 2.25f, -.61f, 2.25f, .65f, .31f);
    for (int side = 0; side < 2; ++side) {
        float x = side ? w - .12f : -w;
        cabin_beam(x, .12f, -3.8f, -2, -.83f, -2, 4.85f, .24f);
        cabin_beam(x, .12f, -.83f, -2, -.74f, -2, 4.85f, .39f);
        if (roof) {
            cabin_beam(x, .12f, -.8f, 2.65f, .84f, 1.45f, .13f, .34f);
            cabin_beam(x, .12f, -.8f, -2, .84f, -2, .32f, .32f);
        }
    }
    if (seat->panel == COCKPIT_BIPLANE) {
        /* Bridge the short fuselage between the dashboard and engine. */
        cabin_beam(-.56f*w, 1.12f*w, -.61f, 2.85f, -.39f, 4.f, .08f, .34f);
    }
    if (seat->panel == COCKPIT_FIGHTER) {
        for (int side = -1; side <= 1; side += 2)
            cabin_beam(side * .78f * w - .045f, .09f, -.62f, 2.7f, .8f, 1.9f, .09f, .24f);
        cabin_beam(-.81f*w, 1.62f*w, .76f, 1.9f, .85f, 1.9f, .1f, .29f);
    }
    if (roof) {
        cabin_beam(-w, 2*w, .70f, -2, .84f, -2, 3.6f, .33f);
        /* Connect the windshield sill to the engine cowling. */
        cabin_beam(-1.28f, 2.56f, -.61f, 2.85f, -.74f, 5.4f, .08f, .52f);
    }
}

static void draw_airframe(const Gl *gl, ModelBuffers *mb, const Mesh *mesh,
                          const PilotSeat *seat, SpriteView view, const float *mvp,
                          float fovy, int h, int wire, GLuint *textures,
                          bool cut, bool cull, bool cabin)
{
    float rel[] = {0, -seat->height, -seat->forward};
    if (cut)
        glUniform4f(gl->cut, seat->cut[0], seat->cut[1], seat->cut[2],
                    cabin ? seat->half_width : 0);
    if (cull)
        glEnable(GL_CULL_FACE);
    draw_model_alone(gl, mb, mesh, view, mvp, fovy, h, rel, wire, textures);
    glDisable(GL_CULL_FACE);
    glUniform4f(gl->cut, 0, 0, 0, 0);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glUniform1f(gl->bias, 0);
    if (cabin && seat->panel != COCKPIT_NONE)
        draw_cabin(seat);
}

/* Scancodes, so the layout and Shift do not matter. */
static char hex_digit(SDL_Scancode code)
{
    if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9)
        return (char)('1' + (code - SDL_SCANCODE_1));
    if (code == SDL_SCANCODE_0)
        return '0';
    if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_F)
        return (char)('A' + (code - SDL_SCANCODE_A));
    return 0;
}

/* Steps to the next or previous shape, or with by_archive to the
 * first shape of the next or previous archive. */
static void model_step(ModelList *list, int dir, int by_archive)
{
    int at = list->current;
    unsigned archive = list->ids[at] >> 8;
    if (!by_archive) {
        at = (at + dir + list->count) % list->count;
    } else if (dir > 0) {
        while (at < list->count && list->ids[at] >> 8 == archive)
            at++;
        if (at >= list->count)
            at = 0;
    } else {
        while (at > 0 && list->ids[at - 1] >> 8 == archive)
            at--;
        at = (at - 1 + list->count) % list->count;
        archive = list->ids[at] >> 8;
        while (at > 0 && list->ids[at - 1] >> 8 == archive)
            at--;
    }
    list->current = at;
    list->place = -1;
}

/* A pair of gamepad buttons fires once when pressed, then repeats
 * while held. Returns -1 for minus, 1 for plus, or 0. */
static int pad_repeat(SDL_Gamepad *pad, SDL_GamepadButton minus, SDL_GamepadButton plus,
                      double dt, int *held, double *until)
{
    int dir = 0;
    if (pad) {
        if (SDL_GetGamepadButton(pad, plus))
            dir++;
        if (SDL_GetGamepadButton(pad, minus))
            dir--;
    }
    if (!dir) {
        *held = 0;
        return 0;
    }
    if (dir != *held) {
        *held = dir;
        *until = 0.40;
        return dir;
    }
    *until -= dt;
    if (*until > 0)
        return 0;
    *until = 0.12;
    return dir;
}

static void orbit_reset(Orbit *orbit, const Bounds *b, bool seated)
{
    orbit->yaw = seated ? 0 : 0.6f;
    orbit->pitch = seated ? 0 : 0.35f;
    orbit->distance = b->radius * 2.4f;
    if (orbit->distance < 12.f)
        orbit->distance = 12.f;
}

/* The overview lays the shapes out in a grid like an image gallery,
 * each one spinning in its own cell with its id and name under it.
 * Sizes are in window pixels, y down from the top. */
enum {
    OVERVIEW_HEADER = 52,
    OVERVIEW_LABEL = 22,
    OVERVIEW_CELL = 200,
};

typedef struct {
    int x0, top;
    int cols, rows;
    int cell_w, cell_h;
} Grid;

static Grid overview_grid(int w, int h)
{
    Grid g;
    g.cols = w / OVERVIEW_CELL;
    if (g.cols < 1)
        g.cols = 1;
    g.cell_w = w / g.cols;
    if (g.cell_w < 16)
        g.cell_w = 16;
    g.x0 = (w - g.cell_w * g.cols) / 2;
    g.cell_h = g.cell_w * 3 / 4 + OVERVIEW_LABEL;
    g.top = OVERVIEW_HEADER;
    g.rows = (h - g.top) / g.cell_h;
    if (g.rows < 1)
        g.rows = 1;
    return g;
}

/* Keeps the first row in range, and with follow scrolls the current
 * shape into view. */
static void overview_scroll(const Grid *g, int count, int current, int follow, int *top_row)
{
    int total_rows = (count + g->cols - 1) / g->cols;
    if (follow) {
        int row = current / g->cols;
        if (row < *top_row)
            *top_row = row;
        if (row >= *top_row + g->rows)
            *top_row = row - g->rows + 1;
    }
    if (*top_row > total_rows - g->rows)
        *top_row = total_rows - g->rows;
    if (*top_row < 0)
        *top_row = 0;
}

/* The shape under the pixel px, py, or -1. */
static int overview_hit(const Grid *g, int count, int top_row, float px, float py)
{
    if (px < g->x0 || py < g->top)
        return -1;
    int col = (int)((px - g->x0) / g->cell_w);
    int row = (int)((py - g->top) / g->cell_h);
    if (col >= g->cols)
        return -1;
    int at = (top_row + row) * g->cols + col;
    return at < count ? at : -1;
}

/* The cell's label: the id and the model's name, or its library's
 * title, or the archive, cut to max_chars. */
static void overview_label(unsigned shape, char *out, size_t size, int max_chars)
{
    char name[64];
    mesh_shape_name(shape, name, sizeof name);
    if (!name[0])
        mesh_shape_group(shape, name, sizeof name);
    if (!name[0]) {
        snprintf(name, sizeof name, "%s", mesh_archive_file(shape));
        char *dot = strchr(name, '.');
        if (dot)
            *dot = 0;
    }
    snprintf(out, size, "%04X %s", shape, name);
    if (max_chars >= 0 && (size_t)max_chars < size)
        out[max_chars] = 0;
}

/* Draws every visible cell of the grid with its model spinning at
 * angle spin, then the labels, the frame around the current shape,
 * and the header lines over the whole window. */
static void draw_overview(const Gl *gl, ModelBuffers *mb, const ModelList *list, int top_row,
                          int w, int h, float spin, int wire, GLuint textures[256],
                          const char *header0, const char *header1)
{
    Grid g = overview_grid(w, h);
    float bg[3];
    index_rgb(OCEAN_COLOR, bg);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(bg[0] * 0.35f, bg[1] * 0.35f, bg[2] * 0.35f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(gl->program);
    Grade noon;
    grade_build(&noon, PALETTE_GRADE_UNITY, PALETTE_GRADE_UNITY, 0);
    use_grade(gl, &noon);
    glUniform1f(gl->bias, 0.f);
    glUniform1i(gl->textured, 0);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnable(GL_SCISSOR_TEST);
    int visible_rows = (h - g.top + g.cell_h - 1) / g.cell_h;
    for (int r = 0; r < visible_rows; r++) {
        for (int c = 0; c < g.cols; c++) {
            int at = (top_row + r) * g.cols + c;
            if (at >= list->count)
                break;
            const Mesh *mesh = mesh_shape(list->ids[at]);
            if (!mesh)
                continue;
            int mx = g.x0 + c * g.cell_w + 4;
            int my = g.top + r * g.cell_h + 4;
            int mw = g.cell_w - 8, mh = g.cell_h - OVERVIEW_LABEL - 4;
            if (mw < 1 || mh < 1)
                continue;
            int gy = h - (my + mh);
            glViewport(mx, gy, mw, mh);
            glScissor(mx, gy, mw, mh);
            float aspect = (float)mw / (float)mh;
            float fovy = flight_fovy(FLIGHT_DEFAULT_ZOOM, aspect);
            Bounds b;
            mesh_bounds(mesh, &b);
            /* Far enough that the bounding sphere fits the narrower
             * side of the cell. */
            float half = fovy * 0.5f;
            float half_x = atanf(tanf(half) * aspect);
            if (half_x < half)
                half = half_x;
            float distance = b.radius / sinf(half) * 1.05f;
            float yaw = 0.6f + spin, pitch = 0.35f;
            float eye[3] = {
                b.cx + distance * sinf(yaw) * cosf(pitch),
                b.cy + distance * sinf(pitch),
                b.cz + distance * cosf(yaw) * cosf(pitch),
            };
            float view[16];
            look(view, 0, 0, 0, b.cx - eye[0], b.cy - eye[1], b.cz - eye[2]);
            /* Mirrored like the single view in view_models. */
            view[0] = -view[0];
            view[4] = -view[4];
            view[8] = -view[8];
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_POLYGON_OFFSET_FILL);
            glDepthMask(GL_FALSE);
            float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, ident);
            glUniform3f(gl->eye, 0.f, 0.f, 0.f);
            draw_sky(view, symmetric_fov(fovy, aspect));
            glDepthMask(GL_TRUE);
            glEnable(GL_DEPTH_TEST);
            glClear(GL_DEPTH_BUFFER_BIT);
            glDepthFunc(GL_LEQUAL);
            float proj[16], mvp[16];
            perspective(proj, fovy, aspect, distance > 2000.f ? 4.f : 0.5f, 800000.f);
            multiply(mvp, proj, view);
            glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, mvp);
            float rel[3] = {-eye[0], -eye[1], -eye[2]};
            draw_model_alone(gl, mb, mesh, (SpriteView){view, NULL}, mvp, fovy, mh,
                             rel, wire, textures);
            glDisable(GL_POLYGON_OFFSET_FILL);
            glDisable(GL_DEPTH_TEST);
        }
    }
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, w, h);
    float hud_m[16];
    ortho(hud_m, (float)w, (float)h);
    glUniformMatrix4fv(gl->mvp, 1, GL_FALSE, hud_m);
    static float *hud;
    static int hud_cap;
    int max_chars = (g.cell_w - 8) / 12;
    int cells = visible_rows * g.cols;
    /* At most 35 pixel quads a character. */
    int need = (cells * (max_chars + 1) + 2 * 160) * 35 * 6 + 64;
    if (need > hud_cap) {
        float *grown = realloc(hud, (size_t)need * 6 * sizeof *hud);
        if (!grown)
            return;
        hud = grown;
        hud_cap = need;
    }
    int n = 0;
    for (int r = 0; r < visible_rows; r++) {
        for (int c = 0; c < g.cols; c++) {
            int at = (top_row + r) * g.cols + c;
            if (at >= list->count)
                break;
            int cx = g.x0 + c * g.cell_w, cy = g.top + r * g.cell_h;
            char label[80];
            overview_label(list->ids[at], label, sizeof label, max_chars);
            n = push_text(hud, n, hud_cap, (float)cx + 6.f,
                          (float)(h - (cy + g.cell_h - 4)), label);
            if (at == list->current) {
                float x = (float)cx + 1.f, y = (float)(h - (cy + g.cell_h)) + 1.f;
                float fw = (float)g.cell_w - 2.f, fh = (float)g.cell_h - 2.f;
                n = push_quad(hud, n, hud_cap, x, y, fw, 3.f, 1.f, 0.9f, 0.2f);
                n = push_quad(hud, n, hud_cap, x, y + fh - 3.f, fw, 3.f, 1.f, 0.9f, 0.2f);
                n = push_quad(hud, n, hud_cap, x, y, 3.f, fh, 1.f, 0.9f, 0.2f);
                n = push_quad(hud, n, hud_cap, x + fw - 3.f, y, 3.f, fh, 1.f, 0.9f, 0.2f);
            }
        }
    }
    n = push_text(hud, n, hud_cap, 12, (float)h - 26.f, header0);
    n = push_text(hud, n, hud_cap, 12, (float)h - 46.f, header1);
    if (n) {
        bind_vertices(hud, n, 3);
        glDrawArrays(GL_TRIANGLES, 0, n);
    }
}

/* The model viewer in the window of glp. nested means the film player
 * called it, so Escape, B, and the menu go back to the film with
 * APP_BACK. browse opens the file browser first, and start_overview
 * the overview of all shapes. Returns 0 on quit, an
 * error status, or APP_FILM with the film picked in the browser in
 * next. */
static int view_models(const Gl *glp, unsigned start_shape, int start_place,
                       const char *shot_path, const float *start_orbit, int nested, int browse,
                       int start_overview, bool seated, const char *film_path, Film *next)
{
    ModelList list;
    if (!model_list(&list)) {
        fprintf(stderr, "stunt-film: no models found\n");
        return nested ? APP_BACK : 1;
    }
    if (start_shape) {
        list.current = model_find(&list, start_shape);
        if (list.current < 0 && nested) {
            list.current = 0;
        } else if (list.current < 0) {
            fprintf(stderr, "stunt-film: shape %04x has no mesh\n", start_shape);
            free(list.ids);
            return 2;
        }
    }
    model_places(&list);
    if (start_place >= 0) {
        if (start_place >= list.place_count) {
            fprintf(stderr, "stunt-film: shape %04x has %d island placements\n",
                    list.ids[list.current], list.place_count);
            free(list.ids);
            free(list.places);
            return 2;
        }
        list.place = start_place;
    }
    int capturing = shot_path != NULL;
    Gl gl = *glp;
    SDL_SetWindowTitle(gl.window, "stunt-film models");
    SDL_Gamepad *pad = NULL;
    if (!capturing) {
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        open_gamepad(&pad);
    }
    int result = 0;
    GLuint textures[256] = {0};
    glDisable(GL_CULL_FACE);
    Orbit orbit;
    Bounds bounds;
    mesh_bounds(mesh_shape(list.ids[list.current]), &bounds);
    orbit_reset(&orbit, &bounds, seated);
    if (start_orbit) {
        orbit.yaw = start_orbit[0] * radians_per_turn / 360.f;
        orbit.pitch = start_orbit[1] * radians_per_turn / 360.f;
        if (start_orbit[2] > 0)
            orbit.distance = start_orbit[2];
    }
    FreeCam cam = {0};
    cam.zoom = FLIGHT_DEFAULT_ZOOM;
    int wire = 0, box = !seated, changed = 0;
    int island = 0, free_on = 0;
    /* The overview, its first visible row, and whether it scrolls to
     * the current shape. */
    int overview = start_overview && list.place < 0, overview_top = 0, follow = 1;
    int fullscreen = (SDL_GetWindowFlags(gl.window) & SDL_WINDOW_FULLSCREEN) != 0;
    Menu menu = {.title = "MENU"};
    Menu view_menu = {.title = "VIEW"};
    Menu debug_menu = {.title = "DEBUG"};
    Menu pilot_menu = {.title = "COCKPIT"};
    int pilot = seated, cut = 1, cull = 0, cabin = 1;
    menu_option(&pilot_menu, "Pilot seat", &pilot, "Off", "On");
    menu_option(&pilot_menu, "Cutout", &cut, "Off", "On");
    menu_option(&pilot_menu, "Backface culling", &cull, "Off", "On");
    menu_option(&pilot_menu, "Cabin", &cabin, "Off", "On");
    menu_submenu(&view_menu, "Cockpit...", &pilot_menu);
    menu_option(&view_menu, "View", &island, "Alone", "Island");
    menu_option(&view_menu, "Overview", &overview, "Off", "On");
    menu_option(&view_menu, "Free camera", &free_on, "Off", "On");
    menu_option(&view_menu, "Fullscreen", &fullscreen, "Off", "On");
    menu_option(&debug_menu, "Wireframe", &wire, "Off", "On");
    menu_option(&debug_menu, "Bounding box", &box, "Off", "On");
    menu_option(&debug_menu, "Paint steps", &tint_steps, "Off", "On");
    menu_submenu(&menu, "View...", &view_menu);
    menu_submenu(&menu, "Debug...", &debug_menu);
    menu_action(&menu, "Open film...", ACT_OPEN);
    if (nested)
        menu_action(&menu, "Back to film", ACT_BACK);
    browser.open = 0;
    if (browse)
        browse_open(&browser, gl.window, film_path);
    int pad_shape = 0, pad_archive = 0, pad_place = 0;
    double pad_shape_until = 0, pad_archive_until = 0, pad_place_until = 0;
    int entering = 0;
    char entry[8] = {0};
    char status[64] = {0};
    ModelBuffers mb = {0};
    float *lines = NULL;
    int line_cap = 0;
    Uint64 last = SDL_GetTicks();
    int running = 1;
    while (running) {
        SDL_Event event;
        while (running && !capturing && SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                running = 0;
                result = 0;
                break;
            }
            if (event.type == SDL_EVENT_KEY_DOWN &&
                stunt_video_fullscreen_key(gl.window, &event.key))
                continue;
            if (event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
                fullscreen = event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
                continue;
            }
            if (event.type == SDL_EVENT_GAMEPAD_REMOVED && pad &&
                event.gdevice.which == SDL_GetGamepadID(pad)) {
                SDL_CloseGamepad(pad);
                pad = NULL;
                open_gamepad(&pad);
                continue;
            }
            if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
                open_gamepad(&pad);
                continue;
            }
            int ours = !(event.type >= SDL_EVENT_GAMEPAD_AXIS_MOTION &&
                         event.type <= SDL_EVENT_GAMEPAD_BUTTON_UP) ||
                       (pad && event.gbutton.which == SDL_GetGamepadID(pad));
            if (!ours)
                continue;
            if (browser.open) {
                if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
                    continue;
                browse_event(&browser, gl.window, &event);
                if (!browser.open)
                    menu_close(gl.window, &cam);
                continue;
            }
            if (menu.open) {
                if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
                    continue;
                int was_fullscreen = fullscreen, was_overview = overview;
                pilot = seated;
                menu_event(&menu, gl.window, &event);
                if (pilot != seated && pilot_seat(list.ids[list.current])) {
                    seated = pilot;
                    box = !seated;
                    changed = 1;
                    overview = island = free_on = 0;
                }
                pilot = seated;
                menu_fullscreen(gl.window, was_fullscreen, fullscreen);
                if (island && !list.place_count) {
                    island = 0;
                    snprintf(status, sizeof status, "NO ISLAND PLACEMENTS");
                } else if (island != (list.place >= 0)) {
                    list.place = island ? 0 : -1;
                    changed = 2;
                }
                if (overview && !was_overview) {
                    list.place = -1;
                    free_on = 0;
                    follow = 1;
                } else if (!overview && was_overview) {
                    changed = 1;
                }
                if (menu.open)
                    continue;
                if (menu.action == ACT_OPEN) {
                    browse_open(&browser, gl.window, film_path);
                } else if (menu.action == ACT_BACK) {
                    result = APP_BACK;
                    running = 0;
                    break;
                } else if (free_on != cam.on) {
                    free_set(gl.window, &cam, free_on);
                } else {
                    menu_close(gl.window, &cam);
                }
                menu.action = 0;
                continue;
            }
            int open_menu =
                (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_M && !entering &&
                 !event.key.repeat) ||
                (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                 event.button.button == SDL_BUTTON_RIGHT) ||
                (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                 event.gbutton.button == SDL_GAMEPAD_BUTTON_START);
            if (open_menu) {
                island = list.place >= 0;
                pilot = seated;
                free_on = cam.on;
                menu_open(&menu, gl.window);
                continue;
            }
            /* V and X toggle the overview. In it the arrows, the d-pad,
             * and a click pick a shape, and Enter, A, or a double
             * click show it alone. */
            int toggle_overview =
                (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_V && !entering &&
                 !event.key.repeat) ||
                (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                 event.gbutton.button == SDL_GAMEPAD_BUTTON_WEST);
            if (toggle_overview) {
                overview = !overview;
                if (overview) {
                    free_set(gl.window, &cam, 0);
                    list.place = -1;
                    follow = 1;
                } else {
                    changed = 1;
                }
                continue;
            }
            if (overview && !(entering && event.type == SDL_EVENT_KEY_DOWN)) {
                int w = 1, h = 1, ww = 1, wh = 1;
                SDL_GetWindowSizeInPixels(gl.window, &w, &h);
                SDL_GetWindowSize(gl.window, &ww, &wh);
                Grid g = overview_grid(w, h);
                int move = 0, open = 0;
                if (event.type == SDL_EVENT_KEY_DOWN) {
                    SDL_Keycode key = event.key.key;
                    int shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
                    SDL_Scancode code = event.key.scancode;
                    if (key == SDLK_LEFT)
                        move = -1;
                    else if (key == SDLK_RIGHT)
                        move = 1;
                    else if (key == SDLK_UP)
                        move = -g.cols;
                    else if (key == SDLK_DOWN)
                        move = g.cols;
                    else if (key == SDLK_PAGEUP && !shift)
                        move = -g.cols * g.rows;
                    else if (key == SDLK_PAGEDOWN && !shift)
                        move = g.cols * g.rows;
                    else if (key == SDLK_HOME)
                        move = -list.count;
                    else if (key == SDLK_END)
                        move = list.count;
                    else if (key == SDLK_RETURN || key == SDLK_KP_ENTER)
                        open = 1;
                    else if (key == SDLK_ESCAPE)
                        open = 1;
                    else if (code == SDL_SCANCODE_LEFTBRACKET ||
                             code == SDL_SCANCODE_RIGHTBRACKET ||
                             key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) {
                        /* The arrows step the shapes, so these step
                         * the archives. */
                        int dir = code == SDL_SCANCODE_RIGHTBRACKET || key == SDLK_PAGEDOWN
                                      ? 1 : -1;
                        model_step(&list, dir, 1);
                        follow = 1;
                    } else if (key == SDLK_G && !event.key.repeat) {
                        entering = 1;
                        entry[0] = 0;
                    } else if (key == SDLK_L && !event.key.repeat) {
                        wire = !wire;
                    } else if (key == SDLK_K && !event.key.repeat) {
                        tint_steps = !tint_steps;
                    }
                } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                    if (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
                        event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)
                        open = 1;
                } else if (event.type == SDL_EVENT_MOUSE_WHEEL) {
                    overview_top -= (int)(event.wheel.y > 0 ? ceilf(event.wheel.y)
                                                            : floorf(event.wheel.y));
                    follow = 0;
                } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                           event.button.button == SDL_BUTTON_LEFT) {
                    float px = ww ? event.button.x * (float)w / (float)ww : 0;
                    float py = wh ? event.button.y * (float)h / (float)wh : 0;
                    int at = overview_hit(&g, list.count, overview_top, px, py);
                    if (at >= 0) {
                        list.current = at;
                        open = event.button.clicks >= 2;
                    }
                }
                if (move) {
                    int at = list.current + move;
                    list.current = at < 0 ? 0 : at >= list.count ? list.count - 1 : at;
                    follow = 1;
                }
                if (open) {
                    overview = 0;
                    list.place = -1;
                    changed = 1;
                }
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_O && !entering &&
                !event.key.repeat) {
                browse_open(&browser, gl.window, film_path);
                continue;
            }
            if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                switch (event.gbutton.button) {
                case SDL_GAMEPAD_BUTTON_BACK:
                    free_set(gl.window, &cam, !cam.on);
                    break;
                case SDL_GAMEPAD_BUTTON_SOUTH:
                    orbit_reset(&orbit, &bounds, seated);
                    cam.ready = 0;
                    break;
                case SDL_GAMEPAD_BUTTON_NORTH:
                    list.place = list.place >= 0 || !list.place_count ? -1 : 0;
                    changed = 2;
                    break;
                case SDL_GAMEPAD_BUTTON_EAST:
                    if (nested) {
                        result = APP_BACK;
                        running = 0;
                    }
                    break;
                default:
                    break;
                }
                if (!running)
                    break;
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && entering) {
                SDL_Keycode key = event.key.key;
                size_t used = strlen(entry);
                if (key == SDLK_ESCAPE) {
                    entering = 0;
                } else if (key == SDLK_BACKSPACE && used) {
                    entry[used - 1] = 0;
                } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    entering = 0;
                    unsigned shape = (unsigned)strtoul(entry, NULL, 16);
                    int found = model_find(&list, shape);
                    if (found >= 0) {
                        list.current = found;
                        list.place = -1;
                        changed = 1;
                        follow = 1;
                        status[0] = 0;
                    } else {
                        snprintf(status, sizeof status, "NO MESH %04X", shape);
                    }
                } else if (used < 4 && hex_digit(event.key.scancode)) {
                    entry[used] = hex_digit(event.key.scancode);
                    entry[used + 1] = 0;
                }
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN) {
                SDL_Keycode key = event.key.key;
                int shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
                if (key == SDLK_ESCAPE) {
                    result = nested ? APP_BACK : 0;
                    running = 0;
                    break;
                }
                SDL_Scancode code = event.key.scancode;
                int step_next = key == SDLK_PAGEDOWN || code == SDL_SCANCODE_RIGHTBRACKET;
                int step_prev = key == SDLK_PAGEUP || code == SDL_SCANCODE_LEFTBRACKET;
                if (step_next || step_prev) {
                    model_step(&list, step_next ? 1 : -1, shift);
                    changed = 1;
                }
                if (key == SDLK_HOME) {
                    list.current = 0;
                    list.place = -1;
                    changed = 1;
                }
                if (key == SDLK_G && !event.key.repeat) {
                    entering = 1;
                    entry[0] = 0;
                }
                if (key == SDLK_P && !event.key.repeat) {
                    list.place = list.place >= 0 || !list.place_count ? -1 : 0;
                    changed = 2;
                }
                if (key == SDLK_TAB && list.place_count) {
                    int dir = shift ? -1 : 1;
                    list.place = list.place < 0 ? 0
                                 : (list.place + dir + list.place_count) % list.place_count;
                    changed = 2;
                }
                if (key == SDLK_F && !event.key.repeat)
                    free_set(gl.window, &cam, !cam.on);
                if (key == SDLK_I && !event.key.repeat && pilot_seat(list.ids[list.current])) {
                    seated = !seated;
                    box = !seated;
                    cam.ready = 0;
                    orbit_reset(&orbit, &bounds, seated);
                }
                if (seated && !event.key.repeat) {
                    if (key == SDLK_C) cut = !cut;
                    if (key == SDLK_B) cull = !cull;
                    if (key == SDLK_J) cabin = !cabin;
                }
                if (key == SDLK_L && !event.key.repeat)
                    wire = !wire;
                if (key == SDLK_K && !event.key.repeat)
                    tint_steps = !tint_steps;
                if (key == SDLK_H && !event.key.repeat)
                    box = !box;
                if (key == SDLK_R && !event.key.repeat) {
                    orbit_reset(&orbit, &bounds, seated);
                    cam.ready = 0;
                }
                if (!cam.on) {
                    if (key == SDLK_LEFT)
                        orbit.yaw += 0.1f;
                    if (key == SDLK_RIGHT)
                        orbit.yaw -= 0.1f;
                    if (key == SDLK_UP)
                        orbit.pitch += seated ? -.1f : .1f;
                    if (key == SDLK_DOWN)
                        orbit.pitch -= seated ? -.1f : .1f;
                }
                if (key == SDLK_EQUALS || key == SDLK_PLUS || key == SDLK_KP_PLUS)
                    orbit.distance *= 0.85f;
                if (key == SDLK_MINUS || key == SDLK_KP_MINUS)
                    orbit.distance /= 0.85f;
            }
            if (event.type == SDL_EVENT_MOUSE_WHEEL && !cam.on)
                orbit.distance *= powf(0.88f, event.wheel.y);
            if (event.type == SDL_EVENT_MOUSE_MOTION) {
                if (cam.on && cam.ready && !cam.eat_mouse) {
                    cam.mouse_dx += event.motion.xrel;
                    cam.mouse_dy += event.motion.yrel;
                } else if (!cam.on && (event.motion.state & SDL_BUTTON_LMASK)) {
                    orbit.yaw += event.motion.xrel * 0.008f;
                    orbit.pitch += event.motion.yrel * 0.008f;
                }
            }
            if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED && cam.on) {
                SDL_SetWindowRelativeMouseMode(gl.window, true);
                cam.eat_mouse = 2;
            }
        }
        if (running && browse_take(&browser, next)) {
            result = APP_FILM;
            running = 0;
        }
        if (!running)
            break;
        if (cam.eat_mouse)
            cam.eat_mouse--;
        Uint64 now = SDL_GetTicks();
        float dt = (float)(now - last) / 1000.f;
        if (dt > 0.1f)
            dt = 0.1f;
        last = now;
        /* LB and RB step through the shapes, the d-pad's left and right
         * through the archives, and its up and down through the
         * placements. The right stick orbits, and the left stick and
         * the triggers zoom. The free camera takes the sticks and the
         * triggers. */
        SDL_Gamepad *view_pad = menu.open || browser.open || entering ? NULL : pad;
        int win_w = 1, win_h = 1;
        SDL_GetWindowSizeInPixels(gl.window, &win_w, &win_h);
        Grid grid = overview_grid(win_w, win_h);
        int dir = pad_repeat(view_pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
                             SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, dt, &pad_shape, &pad_shape_until);
        int dx = 0, dy = 0;
        if (dir && overview) {
            dy = dir * grid.rows;
        } else if (dir) {
            model_step(&list, dir, 0);
            changed = 1;
        }
        dir = pad_repeat(view_pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, dt,
                         &pad_archive, &pad_archive_until);
        if (dir && overview) {
            dx = dir;
        } else if (dir) {
            model_step(&list, dir, 1);
            changed = 1;
        }
        dir = pad_repeat(view_pad, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, dt,
                         &pad_place, &pad_place_until);
        if (dir && overview) {
            dy += dir;
        } else if (dir && list.place_count) {
            list.place = list.place < 0 ? 0
                         : (list.place + dir + list.place_count) % list.place_count;
            changed = 2;
        }
        if (dx || dy) {
            int at = list.current + dx + dy * grid.cols;
            list.current = at < 0 ? 0 : at >= list.count ? list.count - 1 : at;
            follow = 1;
        }
        if (view_pad && !cam.on && !overview) {
            float rx = stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_RIGHTX));
            float ry = stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_RIGHTY));
            float lx = stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_LEFTX));
            float ly = stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_LEFTY));
            float in = stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) -
                       stick_unit(SDL_GetGamepadAxis(view_pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) -
                       ly;
            orbit.yaw -= (rx + lx) * FREE_STICK * dt;
            orbit.pitch -= ry * FREE_STICK * dt;
            orbit.distance *= powf(0.25f, in * dt);
        }
        if (orbit.pitch > FREE_PITCH_MAX)
            orbit.pitch = FREE_PITCH_MAX;
        if (orbit.pitch < -FREE_PITCH_MAX)
            orbit.pitch = -FREE_PITCH_MAX;
        if (orbit.distance < 1.f)
            orbit.distance = 1.f;
        unsigned shape = list.ids[list.current];
        const Mesh *mesh = mesh_shape(shape);
        if (changed) {
            if (changed == 1)
                model_places(&list);
            if (!pilot_seat(shape))
                seated = false;
            mesh_bounds(mesh, &bounds);
            orbit_reset(&orbit, &bounds, seated);
            cam.ready = 0;
            changed = 0;
            status[0] = 0;
        }
        if (overview) {
            overview_scroll(&grid, list.count, list.current, follow, &overview_top);
            char header[2][160], name[160];
            shape_label(shape, name, sizeof name);
            snprintf(header[0], sizeof header[0], "%s", name);
            snprintf(header[1], sizeof header[1], "OVERVIEW  SHAPE %04X  %s %u  %d/%d  %s%s%s%s",
                     shape, mesh_archive_file(shape), shape & 0xff, list.current + 1, list.count,
                     wire ? "WIRE  " : "", entering ? "GOTO " : "", entering ? entry : "",
                     status);
            /* A turn every eight seconds; a still one in --shot. */
            float spin = capturing ? 0.f
                                   : (float)fmod(SDL_GetTicks() / 8000.0, 1.0) * radians_per_turn;
            draw_overview(&gl, &mb, &list, overview_top, win_w, win_h, spin, wire, textures,
                          header[0], header[1]);
            if (capturing) {
                glFinish();
                int failed = save_bmp(shot_path, win_w, win_h);
                if (!failed)
                    fprintf(stderr, "%s\n%s -> %s\n", header[0], header[1], shot_path);
                result = failed ? 1 : 0;
                break;
            }
            draw_overlay(build_menu(&menu, win_w, win_h));
            draw_overlay(build_browser(&browser, win_w, win_h));
            present_window(gl.window);
            continue;
        }
        /* The model origin in world feet when placed, else 0. */
        float origin[3] = {0, 0, 0};
        if (list.place >= 0)
            island_instance(list.places[list.place], NULL, &origin[0], &origin[1], &origin[2]);
        float target[3] = {origin[0] + bounds.cx, origin[1] + bounds.cy, origin[2] + bounds.cz};
        int w = 1, h = 1;
        SDL_GetWindowSizeInPixels(gl.window, &w, &h);
        glViewport(0, 0, w, h);
        float aspect = (float)w / (float)(h > 0 ? h : 1);
        float view[16], fovy = flight_fovy(FLIGHT_DEFAULT_ZOOM, aspect);
        float eye[3] = {
            target[0] + orbit.distance * sinf(orbit.yaw) * cosf(orbit.pitch),
            target[1] + orbit.distance * sinf(orbit.pitch),
            target[2] + orbit.distance * cosf(orbit.yaw) * cosf(orbit.pitch),
        };
        const PilotSeat *seat = seated && list.place < 0 ? pilot_seat(shape) : NULL;
        look(view, 0, 0, 0, target[0] - eye[0], target[1] - eye[1], target[2] - eye[2]);
        /* The game's world is left-handed, and the film views see it
         * through a mirrored basis (object_basis). look() makes a
         * proper one, which shows the models mirrored, so flip its
         * right axis. The yaw controls turn the other way to match. */
        view[0] = -view[0];
        view[4] = -view[4];
        view[8] = -view[8];
        if (seat) {
            eye[0] = 0;
            eye[1] = seat->height;
            eye[2] = seat->forward;
            object_basis(view, -orbit.yaw, -orbit.pitch, 0);
            fovy = 1.4f;
        }
        if (cam.on) {
            if (!cam.ready)
                free_seed(&cam, view, eye[0], eye[1], eye[2], FLIGHT_DEFAULT_ZOOM);
            if (!entering && !menu.open && !browser.open)
                free_move(&cam, view_pad, dt);
            free_view(&cam, aspect, view, &fovy);
            eye[0] = cam.x;
            eye[1] = cam.y;
            eye[2] = cam.z;
        }

        glUseProgram(gl.program);
        /* The model viewer shows the shapes at noon. */
        Grade noon;
        grade_build(&noon, PALETTE_GRADE_UNITY, PALETTE_GRADE_UNITY, 0);
        use_grade(&gl, &noon);
        glUniform1f(gl.bias, 0.f);
        glUniform1i(gl.textured, 0);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        float bg[3];
        index_rgb(OCEAN_COLOR, bg);
        glClearColor(bg[0], bg[1], bg[2], 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDepthMask(GL_FALSE);
        float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        glUniformMatrix4fv(gl.mvp, 1, GL_FALSE, ident);
        glUniform3f(gl.eye, 0.f, 0.f, 0.f);
        draw_sky(view, symmetric_fov(fovy, aspect));
        glDepthMask(GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDepthFunc(GL_LEQUAL);
        float proj[16], mvp[16];
        float near = orbit.distance > 2000.f && !cam.on ? 4.f : 0.5f;
        if (seat) {
            float offset[] = {-eye[0], seat->height - eye[1], seat->forward - eye[2]};
            for (int k = 0; k < 3; ++k)
                view[12+k] = view[k]*offset[0] + view[4+k]*offset[1] + view[8+k]*offset[2];
        }
        perspective(proj, fovy, aspect, seat ? .08f : near, seat ? 500.f : 800000.f);
        multiply(mvp, proj, view);
        glUniformMatrix4fv(gl.mvp, 1, GL_FALSE, mvp);
        int nlines = 0;
        float rel[3] = {-eye[0], -eye[1], -eye[2]};
        SpriteView sprites = {view, NULL};
        if (seat) {
            draw_airframe(&gl, &mb, mesh, seat, sprites, mvp, fovy, h, wire, textures,
                          cut, cull, cabin);
        } else if (list.place >= 0) {
            Frustum fr;
            frustum_planes(&fr, mvp);
            prepare_scenery(&gl, eye, 2.f * tanf(fovy * 0.5f) / h, &fr, 1, wire);
            draw_island(&gl, sprites, mvp, h, eye[0], eye[1], eye[2],
                        wire, textures, NULL);
            glUniform3f(gl.eye, 0.f, 0.f, 0.f);
        } else {
            /* A grid on the model's y = 0 plane, ten lines each way. */
            float step = powf(10.f, floorf(log10f(bounds.radius * 0.5f)));
            if (step < 1.f)
                step = 1.f;
            int half = (int)ceilf(bounds.radius * 1.5f / step);
            if (half > 40)
                half = 40;
            for (int i = -half; i <= half; i++) {
                float c = i ? 0.35f : 0.7f;
                float a[3] = {i * step + rel[0], rel[1], -half * step + rel[2]};
                float b[3] = {i * step + rel[0], rel[1], half * step + rel[2]};
                nlines = push_line(&lines, nlines, &line_cap, a, b, c, c, c);
                float d[3] = {-half * step + rel[0], rel[1], i * step + rel[2]};
                float e[3] = {half * step + rel[0], rel[1], i * step + rel[2]};
                nlines = push_line(&lines, nlines, &line_cap, d, e, c, c, c);
            }
            draw_model_alone(&gl, &mb, mesh, sprites, mvp, fovy, h, rel, wire, textures);
        }
        glDisable(GL_POLYGON_OFFSET_FILL);
        if (box) {
            float lo[3], hi[3];
            for (int k = 0; k < 3; k++) {
                lo[k] = bounds.lo[k] + origin[k];
                hi[k] = bounds.hi[k] + origin[k];
            }
            float center[] = {0, seat ? seat->height : 0, seat ? seat->forward : 0};
            nlines = push_box(&lines, nlines, &line_cap, lo, hi, seat ? center : eye);
        }
        if (nlines) {
            bind_vertices(lines, nlines, 3);
            glDrawArrays(GL_LINES, 0, nlines);
        }
        glDisable(GL_DEPTH_TEST);

        char name[160];
        shape_label(shape, name, sizeof name);
        char text[5][160];
        snprintf(text[0], sizeof text[0], "%s", name);
        snprintf(text[1], sizeof text[1], "SHAPE %04X  %s %u  %d/%d", shape,
                 mesh_archive_file(shape), shape & 0xff, list.current + 1, list.count);
        snprintf(text[2], sizeof text[2],
                 "VERTS %d  RANKS %d %d %d %d  LINES %d  CIRCLES %d  SPRITES %d  FACING %d",
                 mesh->verts, mesh->rank_verts[0], mesh->rank_verts[1], mesh->rank_verts[2],
                 mesh->rank_verts[3], mesh->line_verts, mesh->circle_count,
                 mesh->billboard_count, mesh->facing_count);
        if (list.place >= 0)
            snprintf(text[3], sizeof text[3], "PLACE %d/%d  #%d  X %.0f Y %.0f Z %.0f",
                     list.place + 1, list.place_count, list.places[list.place],
                     origin[0], origin[1], origin[2]);
        else
            snprintf(text[3], sizeof text[3], "ALONE  SIZE %.0f  PLACES %d",
                     2.f * bounds.radius, list.place_count);
        if (seat)
            snprintf(text[3], sizeof text[3], "EYE %.2f %.2f %.2f  CUT %d CULL %d CABIN %d",
                     eye[0], eye[1], eye[2], cut, cull, cabin);
        snprintf(text[4], sizeof text[4], "%s%s%s%s%s%s", cam.on ? "FREE  " : "",
                 wire ? "WIRE  " : "", tint_steps ? "STEPS  " : "",
                 entering ? "GOTO " : "", entering ? entry : "", status);
        if (capturing) {
            glFinish();
            int failed = save_bmp(shot_path, w, h);
            if (!failed)
                fprintf(stderr, "%s\n%s\n%s\n%s -> %s\n", text[0], text[1], text[2],
                        text[3], shot_path);
            result = failed ? 1 : 0;
            break;
        }
        float hud_m[16];
        ortho(hud_m, (float)w, (float)h);
        glUniformMatrix4fv(gl.mvp, 1, GL_FALSE, hud_m);
        enum { HUD_CAP = 60000 };
        static float hud[HUD_CAP * 6];
        int nhud = 0;
        for (int row = 0; row < 5; row++)
            nhud = push_text(hud, nhud, HUD_CAP, 12, (float)h - 26.f - 20.f * row, text[row]);
        if (nhud) {
            bind_vertices(hud, nhud, 3);
            glDrawArrays(GL_TRIANGLES, 0, nhud);
        }
        draw_overlay(build_menu(&menu, w, h));
        draw_overlay(build_browser(&browser, w, h));
        present_window(gl.window);
    }
    free_set(gl.window, &cam, 0);
    if (pad)
        SDL_CloseGamepad(pad);
    model_buffers_free(&mb);
    free(lines);
    free(list.ids);
    free(list.places);
    glDeleteTextures(256, textures);
    return result;
}

static void print_help(void)
{
    puts("Play a Stunt Island .FLM or .TKE with SDL3 and OpenGL ES 2.\n"
         "\n"
         "Usage: stunt-film [OPTIONS] FILM [GAME]\n"
         "       stunt-film --model ID [MODEL OPTIONS] [GAME]\n"
         "       stunt-film --overview [--model ID] [--shot FILE] [GAME]\n"
         "       stunt-film --list-models [GAME]\n"
         "       stunt-film [--game] GAME\n"
         "\n"
         "  FILM          A .FLM film or a .TKE take.\n"
         "  GAME          Game directory, or the GOG setup_stunt_island_*.exe\n"
         "                installer. The installer is unpacked with innoextract\n"
         "                into the XDG cache, the same cache stunt-island uses.\n"
         "                A sibling .ALL adds the models GAME lacks.\n"
         "                Without GAME, that .ALL supplies all models.\n"
         "                Put PLAYONE.EXE and PFONT.BIN beside it or one level up.\n"
         "                Otherwise RES is sought above the film.\n"
         "                The island and the sky come from\n"
         "                STUNT.EXE and the SPRITES.RES palette. Title cards\n"
         "                use PFONT.BIN from that tree. GAME alone opens the\n"
         "                model viewer with the film browser.\n"
         "\n"
         "Options:\n"
         "  -h, --help       Show this help and exit.\n"
         "  -v, --version    Show the version and exit.\n"
         "  --config-dir DIR, --state-dir DIR, --cache-dir DIR\n"
         "                   Use these instead of the XDG directories.\n"
         "  --show-paths     Show the directories and exit.\n"
         "  --dump           Print packets, objects, camera cuts, and title\n"
         "                   cards, then exit.\n"
         "  --frame N FILE   Draw frame N into a 640x480 BMP and exit. Repeat\n"
         "                   the option to write several frames from one load.\n"
         "                   With no display, this uses SDL's offscreen driver\n"
         "                   and Mesa llvmpipe, then Xvfb if that has no context.\n"
         "  --game GAME      Same as the GAME argument.\n"
         "  --list-models    Print every shape: id, archive, model index,\n"
         "                   vertices, lines, circles, sprites, size, number\n"
         "                   of island placements, and library and name, such\n"
         "                   as \"Planes: Pitts Special\". Then exit.\n"
         "  --model ID       Open the model viewer at the hex shape ID, such\n"
         "                   as 064a. 0 starts at the first shape.\n"
         "  --overview       Open the model viewer on the overview, a grid of\n"
         "                   all shapes spinning, with ID as the current one.\n"
         "                   --model is optional with it.\n"
         "  --place N        Show the model at its Nth island placement.\n"
         "  --cockpit        Pilot view for model 7f02 through 7f38.\n"
         "  --orbit Y,P,D    Orbit yaw and pitch in degrees, and distance.\n"
         "  --pixels SHAPE   square (default) draws the scene undistorted.\n"
         "                   game stretches it up by 1.2 like the game,\n"
         "                   which projects as if its 320x200 pixels were\n"
         "                   square on a 4:3 screen.\n"
         "  --steps          Tint each painter step in its own hue.\n"
         "  --show-cameras   Draw the camera props as models. The game\n"
         "                   leaves them out of a film.\n"
         "  --all-shadows    Cast a shadow for every object. The game casts\n"
         "                   one only for objects with flag bit 2, such as\n"
         "                   the planes, and none for props or bombs.\n"
         "  --flat-shadows   Drop each shadow flat onto the ground under the\n"
         "                   object like the game, instead of casting shadow\n"
         "                   volumes along the sun onto every surface.\n"
         "  --haze FEET      Atmospheric haze, which the game does not draw:\n"
         "                   the distance at sea level over which it covers\n"
         "                   about two thirds of a color, 20000 by default.\n"
         "                   It thins with height and takes the sky's color\n"
         "                   for the time of day. 0 turns it off.\n"
         "  --ao             Ambient occlusion in film scenes (off by default).\n"
         "  --dither         Ordered dithering in film scenes (off by default).\n"
         "  --speckles FEET  Dots on the ground and the sea near the eye,\n"
         "                   which the game does not draw, to show movement:\n"
         "                   how far they reach, 6000 by default. 0 turns\n"
         "                   them off.\n"
         "  --stereo MODE    Draw the film in 3D: anaglyph (red and cyan\n"
         "                   glasses), sbs (left eye on the left, for 3D\n"
         "                   displays and parallel viewing), cross (left\n"
         "                   eye on the right, for cross-eyed viewing), or\n"
         "                   off.\n"
         "  --eye-distance FEET\n"
         "                   Distance between the eyes in 3D, 5 by default.\n"
         "                   The game's world is large, so a wide base shows\n"
         "                   depth at a few hundred feet.\n"
         "  --convergence FEET\n"
         "                   Distance that lies in the plane of the screen,\n"
         "                   150 by default. Nearer is in front of it.\n"
         "  --vr             Show the film on an OpenXR headset (SteamVR,\n"
         "                   Monado, WiVRn). The window shows the left eye.\n"
         "                   STUNT_VR_SIM=1 uses a simulated headset, which\n"
         "                   also works with --frame. STUNT_VR_SIM_AIM=X,Y,Z[,1]\n"
         "                   aims a controller, and 1 holds its trigger.\n"
         "  --shot FILE      Draw the viewer into a 640x480 BMP, print the\n"
         "                   HUD lines on stderr, and exit.\n"
         "  --               Treat all remaining arguments as paths.\n"
         "  --help-input     List the keyboard, mouse, and gamepad controls.");
}

static void print_help_input(void)
{
    puts("Controls of stunt-film. Alt+Enter toggles fullscreen everywhere.\n"
         "\n"
         "Film\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  Space, click            A                   Pause and resume\n"
         "  Left, Right             D-pad               Seek two seconds\n"
         "  Comma, Period           LB, RB              Step one frame and pause\n"
         "  Hover at bottom                             Show time and frames (also for 1s after seeking)\n"
         "  Click the timeline                          Seek (not with the free camera)\n"
         "  W                                           Toggle 4:3 / full window in film view\n"
         "  C                                           Toggle film / last external view\n"
         "  F1 to F5                Click right stick   Film, chase, orbit, lock, flyby (stick cycles)\n"
         "  Tab, Shift+Tab          Click left stick    Next / previous target (stick advances)\n"
         "  Left drag, WASD         Right stick         Orbit the target except in flyby\n"
         "  Wheel, = / -            RT / LT             Move closer / farther (zoom in flyby)\n"
         "  Shift+wheel, Z / X                          Zoom in / out\n"
         "  0                                           Reset external view\n"
         "  F                       Back                Toggle the free camera\n"
         "  L                                           Toggle the wireframe\n"
         "  B                                           Hold full brightness\n"
         "  O                                           Open a film\n"
         "  M, right button         Start               Menu\n"
         "  Escape                                      Quit\n"
         "\n"
         "Free camera (title cards stay off)\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  Mouse                   Right stick         Look around\n"
         "  W, A, S, D              Left stick          Move\n"
         "                          LT, RT              Lower, raise\n"
         "  Shift                   X                   Move faster\n"
         "\n"
         "3D (--stereo) and VR (--vr)\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  3                                           Cycle the 3D modes\n"
         "  PageUp, PageDown                            Eye distance; in VR, world size\n"
         "  Home, End                                   Convergence nearer, farther\n"
         "  R                       Y                   VR: center where the head looks\n"
         "  H                                           VR: follow camera pitch and roll\n"
         "\n"
         "VR controllers (either hand)\n"
         "  Trigger on the timeline                     Seek, drag to scrub\n"
         "  Trigger elsewhere                           Pause and resume\n"
         "  Stick or clicked trackpad, left or right    Seek two seconds\n"
         "  A, X or menu button                         Open or close the menu\n"
         "  Trigger in the menu or film browser         Pick\n"
         "  Stick or clicked trackpad, up or down       Scroll the film browser\n"
         "  Stick or clicked trackpad, left or right    Page the film browser\n"
         "  Grip                                        Center where the head looks\n"
         "\n"
         "Menu\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  Up, Down, W, S, mouse   D-pad, left stick   Pick a row\n"
         "  Left, Right                                 Pick a choice\n"
         "  Enter, Space, click     A                   Step the choice, open a submenu\n"
         "  Escape, right button    B                   Back (or press OK or Back)\n"
         "  M                       Start               Close\n"
         "\n"
         "Film browser\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  Up, Down, wheel, mouse  D-pad, left stick   Pick a file\n"
         "  PageUp, PageDown        LB, RB              Page\n"
         "  Drag the scroll bar                         Scroll\n"
         "  Enter, Right, click     A                   Open\n"
         "  Backspace, Left         X                   Up a folder\n"
         "  Escape, O, right button B, Start            Cancel\n"
         "  [Game vault] and [Saved takes] jump to the game's VAULT and saved takes.\n"
         "\n"
         "Model viewer\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  PageDown, PageUp, ] [   LB, RB              Next, previous shape\n"
         "  Shift+PageDown/PageUp   D-pad left, right   Next, previous archive\n"
         "  Home                                        First shape\n"
         "  G, hex digits, Enter                        Jump to a shape\n"
         "  P                       Y                   Model alone or in place\n"
         "  Tab, Shift+Tab          D-pad up, down      Pick a placement\n"
         "  Arrows, left drag       Right stick         Orbit\n"
         "  Wheel, +, -             Left stick, LT, RT  Zoom\n"
         "  F                       Back                Toggle the free camera\n"
         "  L                                           Toggle the wireframe\n"
         "  I                                           Toggle pilot seat (7f02 through 7f38)\n"
         "  C, B, J                                     Toggle seat cutout, backface culling, cabin\n"
         "  K                                           Tint the painter steps\n"
         "  H                                           Toggle the bounding box\n"
         "  R                       A                   Reset the view\n"
         "  O                                           Open a film\n"
         "  M, right button         Start               Menu\n"
         "  V                       X                   Overview of all shapes\n"
         "  Escape                  B                   Back to the film, or quit\n"
         "\n"
         "Model overview\n"
         "  Keyboard, mouse         Gamepad             Action\n"
         "  Arrows, click           D-pad               Pick a shape\n"
         "  PageUp, PageDown, wheel LB, RB              Page, scroll\n"
         "  ] [, Shift+PgDn/PgUp                        Next, previous archive\n"
         "  Home, End                                   First, last shape\n"
         "  G, hex digits, Enter                        Jump to a shape\n"
         "  Enter, double click     A                   Show the shape alone\n"
         "  V, Escape               X, B                Back to the single view");
}

#ifndef __EMSCRIPTEN__
static void use_software_mesa(void)
{
    const char *drivers = getenv("STUNT_MESA_DRIVERS");
    const char *egl = getenv("STUNT_MESA_EGL");
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    setenv("GALLIUM_DRIVER", "llvmpipe", 1);
    if (drivers && drivers[0])
        setenv("LIBGL_DRIVERS_PATH", drivers, 1);
    if (egl && egl[0])
        setenv("__EGL_VENDOR_LIBRARY_FILENAMES", egl, 1);
}

/* xvfb-run sets DISPLAY and starts this program again. */
static int relaunch_xvfb(int argc, char **argv)
{
    use_software_mesa();
    setenv("STUNT_FILM_UNDER_XVFB", "1", 1);
    setenv("SDL_VIDEO_DRIVER", "x11", 1);
    char **args = calloc((size_t)argc + 6, sizeof *args);
    if (!args)
        return 1;
    args[0] = "xvfb-run";
    args[1] = "-a";
    args[2] = "-s";
    args[3] = "-screen 0 1280x1024x24";
    args[4] = "--";
    for (int i = 0; i < argc; i++)
        args[5 + i] = argv[i];
    args[5 + argc] = NULL;
    execvp(args[0], args);
    perror("xvfb-run");
    free(args);
    return 1;
}
#endif

int film_main(int argc, char **argv)
{
    const char *path = NULL;
    const char *game = NULL;
    int dump = 0;
    int models = 0;
    int list = 0;
    int overview = 0;
    unsigned model_shape = 0;
    long model_place = -1;
    const char *shot = NULL;
    float orbit[3];
    bool seated = false;
    int has_orbit = 0;
    int capture_n = 0;
    int capture_frame[MAX_CAPTURES];
    const char *capture_path[MAX_CAPTURES];
    View3d v3d = {
        .stereo = STEREO_OFF,
        .aspect43 = 1,
        .eye_distance = EYE_DISTANCE_DEFAULT,
        .convergence = CONVERGENCE_DEFAULT,
    };
    bool options = true, show_paths = false;
    user_dirs_init("stunt-island");
    for (int i = 1; i < argc; i++) {
        const char *argument = argv[i];
        if (options && strcmp(argument, "--") == 0) {
            options = false;
        } else if (options && (strcmp(argument, "--help") == 0 || strcmp(argument, "-h") == 0)) {
            print_help();
            return 0;
        } else if (options && (!strcmp(argument, "--version") || !strcmp(argument, "-v"))) {
            puts("stunt-film " STUNT_VERSION);
            return 0;
        } else if (options && !strcmp(argument, "--show-paths")) {
            show_paths = true;
        } else if (options && i + 1 < argc && user_dirs_option(argument, argv[i + 1])) {
            i++;
        } else if (options && strcmp(argument, "--help-input") == 0) {
            print_help_input();
            return 0;
        } else if (options && strcmp(argument, "--dump") == 0) {
            dump = 1;
        } else if (options && strcmp(argument, "--list-models") == 0) {
            list = 1;
        } else if (options && strcmp(argument, "--model") == 0) {
            char *end = NULL;
            unsigned long shape = i + 1 < argc ? strtoul(argv[i + 1], &end, 16) : 0;
            if (i + 1 >= argc || !argv[i + 1][0] || !end || *end || shape > 0xffff) {
                fprintf(stderr, "stunt-film: --model needs a hex shape id such as 064a, "
                                "or 0. See --help.\n");
                return 2;
            }
            i++;
            models = 1;
            model_shape = (unsigned)shape;
        } else if (options && strcmp(argument, "--overview") == 0) {
            overview = 1;
        } else if (options && strcmp(argument, "--place") == 0) {
            char *end = NULL;
            model_place = i + 1 < argc ? strtol(argv[i + 1], &end, 10) : -1;
            if (i + 1 >= argc || !argv[i + 1][0] || !end || *end || model_place < 1) {
                fprintf(stderr, "stunt-film: --place needs a placement number from 1. "
                                "See --help.\n");
                return 2;
            }
            i++;
            model_place--;
        } else if (options && strcmp(argument, "--pixels") == 0) {
            if (i + 1 < argc && strcmp(argv[i + 1], "square") == 0) {
                v3d.game_pixels = 0;
            } else if (i + 1 < argc && strcmp(argv[i + 1], "game") == 0) {
                v3d.game_pixels = 1;
            } else {
                fprintf(stderr, "stunt-film: --pixels needs square or game. See --help.\n");
                return 2;
            }
            i++;
        } else if (options && strcmp(argument, "--stereo") == 0) {
            int mode = -1;
            for (int m = 0; i + 1 < argc && m < STEREO_MODES; m++)
                if (strcmp(argv[i + 1], stereo_name[m]) == 0)
                    mode = m;
            if (mode < 0) {
                fprintf(stderr, "stunt-film: --stereo needs off, anaglyph, sbs, or cross. "
                                "See --help.\n");
                return 2;
            }
            i++;
            v3d.stereo = mode;
        } else if (options && (strcmp(argument, "--eye-distance") == 0 ||
                               strcmp(argument, "--convergence") == 0)) {
            char *end = NULL;
            float value = i + 1 < argc ? strtof(argv[i + 1], &end) : 0.f;
            if (i + 1 >= argc || !argv[i + 1][0] || !end || *end || !(value > 0.f) ||
                value > 1e6f) {
                fprintf(stderr, "stunt-film: %s needs a distance in feet. See --help.\n",
                        argument);
                return 2;
            }
            i++;
            if (argument[2] == 'e')
                v3d.eye_distance = value;
            else
                v3d.convergence = value;
        } else if (options && strcmp(argument, "--vr") == 0) {
            const char *sim = getenv("STUNT_VR_SIM");
            v3d.vr = sim && sim[0] && strcmp(sim, "0") != 0 ? 2 : 1;
        } else if (options && strcmp(argument, "--steps") == 0) {
            tint_steps = 1;
        } else if (options && strcmp(argument, "--show-cameras") == 0) {
            show_cameras = 1;
        } else if (options && strcmp(argument, "--all-shadows") == 0) {
            all_shadows = 1;
        } else if (options && strcmp(argument, "--flat-shadows") == 0) {
            shadow_volumes = 0;
        } else if (options && strcmp(argument, "--haze") == 0) {
            char *end = NULL;
            float value = i + 1 < argc ? strtof(argv[i + 1], &end) : -1.f;
            if (i + 1 >= argc || !argv[i + 1][0] || !end || *end || !(value >= 0.f) ||
                value > 1e7f) {
                fprintf(stderr, "stunt-film: --haze needs a distance in feet, or 0 "
                                "for none. See --help.\n");
                return 2;
            }
            i++;
            haze_on = value > 0.f;
            if (haze_on)
                haze_feet = value;
        } else if (options && strcmp(argument, "--ao") == 0) {
            ao_on = 1;
        } else if (options && strcmp(argument, "--dither") == 0) {
            dither_on = 1;
        } else if (options && strcmp(argument, "--speckles") == 0) {
            char *end = NULL;
            float value = i + 1 < argc ? strtof(argv[i + 1], &end) : -1.f;
            if (i + 1 >= argc || !argv[i + 1][0] || !end || *end || !(value >= 0.f) ||
                value > 1e6f) {
                fprintf(stderr, "stunt-film: --speckles needs a distance in feet, or 0 "
                                "for none. See --help.\n");
                return 2;
            }
            i++;
            speckles_on = value > 0.f;
            if (speckles_on)
                speckle_feet = value;
        } else if (options && !strcmp(argument, "--cockpit")) {
            seated = true;
        } else if (options && strcmp(argument, "--orbit") == 0) {
            if (i + 1 >= argc ||
                sscanf(argv[i + 1], "%f,%f,%f", &orbit[0], &orbit[1], &orbit[2]) != 3) {
                fprintf(stderr, "stunt-film: --orbit needs YAW,PITCH,DISTANCE. See --help.\n");
                return 2;
            }
            i++;
            has_orbit = 1;
        } else if (options && strcmp(argument, "--shot") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "stunt-film: --shot needs a BMP path. See --help.\n");
                return 2;
            }
            shot = argv[++i];
        } else if (options && strcmp(argument, "--frame") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "stunt-film: --frame needs a frame number and a BMP path. See --help.\n");
                return 2;
            }
            if (capture_n >= MAX_CAPTURES) {
                fprintf(stderr, "stunt-film: at most %d --frame options. See --help.\n", MAX_CAPTURES);
                return 2;
            }
            char *end = NULL;
            long frame = strtol(argv[++i], &end, 10);
            if (!argv[i][0] || !end || *end || frame < 0 || frame > 1000000) {
                fprintf(stderr, "stunt-film: --frame needs a frame number. See --help.\n");
                return 2;
            }
            capture_frame[capture_n] = (int)frame;
            capture_path[capture_n] = argv[++i];
            capture_n++;
        } else if (options && strcmp(argument, "--game") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "stunt-film: --game needs a path. See --help.\n");
                return 2;
            }
            if (game) {
                fprintf(stderr, "stunt-film: game directory given twice. See --help.\n");
                return 2;
            }
            game = argv[++i];
        } else if (options && strncmp(argument, "--game=", 7) == 0) {
            if (game) {
                fprintf(stderr, "stunt-film: game directory given twice. See --help.\n");
                return 2;
            }
            if (argument[7] == 0) {
                fprintf(stderr, "stunt-film: --game needs a path. See --help.\n");
                return 2;
            }
            game = argument + 7;
        } else if (options && argument[0] == '-') {
            fprintf(stderr, "stunt-film: unknown option '%s'. See --help.\n", argument);
            return 2;
        } else if (!path) {
            path = argument;
        } else if (!game) {
            game = argument;
        } else {
            fprintf(stderr, "stunt-film: unexpected argument '%s'. See --help.\n", argument);
            return 2;
        }
    }
    if (show_paths) {
        user_dirs_show(stdout);
        return 0;
    }
    report_program("stunt-film", STUNT_VERSION);
    user_dirs_show(stderr);
    if (v3d.vr && v3d.stereo != STEREO_OFF) {
        fprintf(stderr, "stunt-film: --vr and --stereo cannot be combined. See --help.\n");
        return 2;
    }
    if (v3d.vr == 1 && capture_n) {
        fprintf(stderr, "stunt-film: --frame with --vr needs STUNT_VR_SIM=1. See --help.\n");
        return 2;
    }
    if (dump && capture_n) {
        fprintf(stderr, "stunt-film: --dump and --frame cannot be combined. See --help.\n");
        return 2;
    }
    if (seated && (!models || overview || model_place >= 0 || !pilot_seat(model_shape))) {
        fprintf(stderr, "stunt-film: --cockpit needs --model 7f02 through 7f38 alone.\n");
        return 2;
    }
    if (overview && (model_place >= 0 || has_orbit)) {
        fprintf(stderr, "stunt-film: --overview cannot be combined with --place or --orbit. "
                        "See --help.\n");
        return 2;
    }
    if (overview && !list && !dump && !capture_n)
        models = 1;
    if ((model_place >= 0 || shot || has_orbit || overview) && !models) {
        fprintf(stderr, "stunt-film: --place, --orbit, --overview, and --shot need --model. "
                        "See --help.\n");
        return 2;
    }
    /* A game directory or installer alone opens the file browser over
     * the model viewer. */
    int browse = 0;
    if (!path && game && !models && !list && !dump && !capture_n) {
        models = 1;
        browse = 1;
    } else if (path && !game && !models && !list && !dump && !capture_n) {
        struct stat info;
        bool directory = stat(path, &info) == 0 && S_ISDIR(info.st_mode);
#ifndef __EMSCRIPTEN__
        if (!directory && is_inno_setup(path))
            directory = true;
#endif
        if (directory) {
            game = path;
            path = NULL;
            models = 1;
            browse = 1;
        }
    }
    Film film;
    memset(&film, 0, sizeof film);
    unsigned flags = 0;
    if (models || list) {
        if (dump || capture_n || v3d.vr || v3d.stereo != STEREO_OFF) {
            fprintf(stderr, "stunt-film: --model and --list-models take no film options. "
                            "See --help.\n");
            return 2;
        }
        if (path && game) {
            fprintf(stderr, "stunt-film: --model takes only GAME. See --help.\n");
            return 2;
        }
        if (!game)
            game = path;
        path = NULL;
        if (!game) {
            fprintf(stderr, "stunt-film: --model and --list-models need GAME. See --help.\n");
            return 2;
        }
        char *res_dir = NULL;
        if (resolve_game(game, &res_dir))
            return 1;
        load_world(res_dir);
        world_fixed = true;
        free(res_dir);
        if (list)
            return list_models();
    } else {
        if (!path) {
            fprintf(stderr, "stunt-film: expected a .FLM, a .TKE, or GAME. See --help.\n");
            return 2;
        }
        char *res_dir = NULL;
        if (game && resolve_game(game, &res_dir))
            return 1;
        if (res_dir) {
            load_world(res_dir);
            world_fixed = true;
        }
        free(res_dir);
        char err[PATH_MAX + 64];
        if (open_film(path, &film, &flags, err, sizeof err)) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        if (dump) {
            int status = dump_film(&film, flags);
            free_film(&film);
            return status;
        }
    }
    int capturing = capture_n > 0 || shot;
#ifndef __EMSCRIPTEN__
    int fallback = 0;
    if (capturing && !getenv("STUNT_FILM_UNDER_XVFB")) {
        const char *display = getenv("DISPLAY");
        const char *driver = getenv("SDL_VIDEO_DRIVER");
        if ((!display || !display[0]) && (!driver || !driver[0])) {
            use_software_mesa();
            setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
            fallback = 1;
        }
    }
    if (v3d.vr == 1) {
        vr_preload();
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    }
#endif
    /* One window serves the films and the model viewer. OpenXR
     * runtimes take desktop OpenGL, not GLES. */
    Gl gl;
    int status = gl_open(&gl, "stunt-film", capturing, v3d.vr != 0, false);
    if (status) {
        free_film(&film);
#ifndef __EMSCRIPTEN__
        if (status == 3 && fallback)
            return relaunch_xvfb(argc, argv);
#endif
        return status;
    }
    Vr *vr = NULL;
#ifndef __EMSCRIPTEN__
    if (v3d.vr) {
        vr = vr_open("stunt-film", v3d.vr == 2);
        if (!vr) {
            free_film(&film);
            gl_close(&gl);
            return 1;
        }
        vr_enable_pointer(vr, 1);
        fprintf(stderr, "stunt-film: VR: %s\n", vr_description(vr));
        /* xrWaitFrame paces the frames. */
        if (!capturing)
            SDL_GL_SetSwapInterval(0);
    }
#endif
    int have_film = !models;
    for (;;) {
        Film next;
        memset(&next, 0, sizeof next);
        if (have_film && load_film_world(film.path)) {
            status = 1;
            break;
        }
        if (have_film)
            status = play(&gl, vr, &film, capture_frame, capture_path, capture_n, &v3d, &next);
        else
            status = view_models(&gl, model_shape, (int)model_place, shot,
                                 has_orbit ? orbit : NULL, 0, browse, overview, seated, NULL, &next);
        if (status != APP_FILM)
            break;
        if (have_film)
            free_film(&film);
        film = next;
        have_film = 1;
    }
    if (have_film)
        free_film(&film);
#ifndef __EMSCRIPTEN__
    vr_close(vr);
#endif
    gl_close(&gl);
    return status;
}

/* Host commands are negative. Positive actions are SDL keys for DOS. */
enum {
    GAME_RECENTER = -1, GAME_KEYBOARD = -2, GAME_SAVE = -3, GAME_LOAD = -4,
    GAME_QUIT = -5, GAME_CAMERA1 = -16
};

struct GameMenu {
    Menu root, views, cameras, flight, debug, confirm;
    int fullscreen;
    bool captured, cursor_visible, typing, keyboard_top;
    int selected;
    Vr *vr;
    VrSettings *headset;
};

/* Ten columns keep the digits in a single row. Key presses go straight
 * through the guest keyboard queue so prompts can echo and validate them. */
static const struct {
    const char *label;
    SDL_Keycode code;
} game_keys[] = {
    {"1", SDLK_1}, {"2", SDLK_2}, {"3", SDLK_3}, {"4", SDLK_4}, {"5", SDLK_5},
    {"6", SDLK_6}, {"7", SDLK_7}, {"8", SDLK_8}, {"9", SDLK_9}, {"0", SDLK_0},
    {"Q", SDLK_Q}, {"W", SDLK_W}, {"E", SDLK_E}, {"R", SDLK_R}, {"T", SDLK_T},
    {"Y", SDLK_Y}, {"U", SDLK_U}, {"I", SDLK_I}, {"O", SDLK_O}, {"P", SDLK_P},
    {"A", SDLK_A}, {"S", SDLK_S}, {"D", SDLK_D}, {"F", SDLK_F}, {"G", SDLK_G},
    {"H", SDLK_H}, {"J", SDLK_J}, {"K", SDLK_K}, {"L", SDLK_L}, {"Bk", SDLK_BACKSPACE},
    {"Z", SDLK_Z}, {"X", SDLK_X}, {"C", SDLK_C}, {"V", SDLK_V}, {"B", SDLK_B},
    {"N", SDLK_N}, {"M", SDLK_M}, {".", SDLK_PERIOD}, {"-", SDLK_MINUS}, {"+", SDLK_PLUS},
    {"Tab", SDLK_TAB}, {"Spc", SDLK_SPACE}, {"/", SDLK_SLASH}, {"Del", SDLK_DELETE},
    {"PgU", SDLK_PAGEUP}, {"PgD", SDLK_PAGEDOWN}, {"<", SDLK_LEFT}, {">", SDLK_RIGHT},
    {"Esc", SDLK_ESCAPE}, {"OK", SDLK_RETURN},
    {"Up", SDLK_UP}, {"Dn", SDLK_DOWN}, {"=", SDLK_EQUALS}, {"\\", SDLK_BACKSLASH},
    {"F1", SDLK_F1}, {"F2", SDLK_F2}, {"F3", SDLK_F3}, {"F4", SDLK_F4},
    {"F8", SDLK_F8}, {"F9", SDLK_F9}
};

enum { KEY_COLS = 10, KEY_ROWS = SDL_arraysize(game_keys) / KEY_COLS,
       KEY_X = 20, KEY_W = 28, KEY_H = 18 };

static int keyboard_y(const GameMenu *g)
{
    return g->keyboard_top ? 23 : STUNT_HEIGHT - KEY_ROWS * KEY_H - 6;
}

static void keyboard_event(GameMenu *g, SDL_Window *window, const SDL_Event *event,
                           SDL_KeyboardEvent *key)
{
    int dx = 0, dy = 0;
    bool press = false;
    if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        switch (event->gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: dx = -1; break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: dx = 1; break;
        case SDL_GAMEPAD_BUTTON_DPAD_UP: dy = -1; break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: dy = 1; break;
        case SDL_GAMEPAD_BUTTON_SOUTH: press = true; break;
        case SDL_GAMEPAD_BUTTON_EAST: g->typing = false; break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: g->keyboard_top = !g->keyboard_top; break;
        case SDL_GAMEPAD_BUTTON_WEST: key->key = SDLK_BACKSPACE; break;
        case SDL_GAMEPAD_BUTTON_NORTH: key->key = SDLK_RETURN; break;
        case SDL_GAMEPAD_BUTTON_START: menu_close_all(&g->root); break;
        default: break;
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX)
            dx = stick_step(&g->root.stick_x, event->gaxis.value);
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY)
            dy = stick_step(&g->root.stick_y, event->gaxis.value);
    } else if (event->type == SDL_EVENT_KEY_DOWN) {
        switch (event->key.key) {
        case SDLK_LEFT: dx = -1; break;
        case SDLK_RIGHT: dx = 1; break;
        case SDLK_UP: dy = -1; break;
        case SDLK_DOWN: dy = 1; break;
        case SDLK_TAB: g->keyboard_top = !g->keyboard_top; break;
        case SDLK_ESCAPE: g->typing = false; break;
        case SDLK_F12: menu_close_all(&g->root); break;
        case SDLK_RETURN: case SDLK_SPACE: press = !event->key.repeat; break;
        default: *key = event->key; break;
        }
    } else if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN || event->type == SDL_EVENT_MOUSE_MOTION) {
        bool click = event->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (click && event->button.button == SDL_BUTTON_RIGHT) {
            g->typing = false;
            return;
        }
        float x, y;
        menu_mouse(window, click ? event->button.x : event->motion.x,
                   click ? event->button.y : event->motion.y, &x, &y);
        int top = keyboard_y(g);
        if (click && y >= top - 20 && y < top && x >= KEY_X && x < KEY_X + KEY_COLS * KEY_W)
            g->keyboard_top = !g->keyboard_top;
        if (x >= KEY_X && x < KEY_X + KEY_COLS * KEY_W && y >= top && y < top + KEY_ROWS * KEY_H) {
            g->selected = (int)(y - top) / KEY_H * KEY_COLS + (int)(x - KEY_X) / KEY_W;
            press = click;
        }
    }
    int col = (g->selected % KEY_COLS + dx + KEY_COLS) % KEY_COLS;
    int row = (g->selected / KEY_COLS + dy + KEY_ROWS) % KEY_ROWS;
    g->selected = row * KEY_COLS + col;
    if (press)
        key->key = game_keys[g->selected].code;
    if (key->key == SDLK_RETURN || key->key == SDLK_ESCAPE)
        menu_close_all(&g->root);
}

static void game_debug(GameMenu *g, Menu *debug)
{
    menu_action(debug, "Exit Flight", SDLK_ESCAPE);
    menu_action(debug, "Quicksave", GAME_SAVE);
    menu_action(debug, "Quickload", GAME_LOAD);
    menu_submenu(debug, "Quit game...", &g->confirm);
}

GameMenu *game_menu_create(const char *directory, bool gl)
{
    GameMenu *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    g->root.title = "MENU";
    g->views.title = "VIEWS";
    g->cameras.title = "STUNT CAMERAS";
    g->flight.title = "FLIGHT";
    g->confirm.title = "QUIT GAME?";
    menu_submenu(&g->root, "Views...", &g->views);
    menu_submenu(&g->root, "Flight...", &g->flight);
    menu_action(&g->root, "Keyboard...", GAME_KEYBOARD);
    menu_action(&g->views, "Forward", SDLK_F1);
    menu_action(&g->views, "Look left", SDLK_F2);
    menu_action(&g->views, "Look right", SDLK_F3);
    menu_action(&g->views, "Look back", SDLK_F4);
    menu_action(&g->views, "Spotter", SDLK_F5);
    menu_action(&g->views, "Adjust spotter", SDLK_F6);
    menu_action(&g->views, "Target view", SDLK_F7);
    menu_submenu(&g->views, "Stunt cameras...", &g->cameras);
    static const char *const names[] = {
        "Camera 1", "Camera 2", "Camera 3", "Camera 4",
        "Camera 5", "Camera 6", "Camera 7", "Camera 8"
    };
    for (int i = 0; i < 8; ++i)
        menu_action(&g->cameras, names[i], GAME_CAMERA1 - i);
    menu_action(&g->flight, "Instruments", SDLK_F9);
    menu_action(&g->flight, "Autopilot", SDLK_A);
    menu_action(&g->flight, "Record / end take", SDLK_R);
    menu_action(&g->flight, "Time of day", SDLK_T);
    menu_action(&g->flight, "Cut power", SDLK_BACKSPACE);
    menu_action(&g->flight, "Full power", SDLK_0);
    menu_action(&g->flight, "Eject", SDLK_E);
    menu_action(&g->flight, "Exit Flight", SDLK_ESCAPE);
    menu_action(&g->confirm, "Quit game", GAME_QUIT);
    if (!gl) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/RES", directory);
        load_font(path);
        g->debug.title = "DEBUG";
        game_debug(g, &g->debug);
        menu_option(&g->root, "Fullscreen", &g->fullscreen, "Off", "On");
        menu_submenu(&g->root, "Debug...", &g->debug);
    }
    return g;
}

struct FilmRenderer {
    Gl gl;
    Vr *vr;
    GLuint textures[256];
    GLuint panel;
    uint8_t panel_pixels[STUNT_FRAME_BYTES * 4];
    int pointer_hand, panel_filter;
    ModelBuffers airframe;
    bool msaa_failed;
    VrSettings headset;
    VrTile tiles[2];
    VrEye eyes[2];
    Panel mirror_panel;
    GLuint target, color, depth;
    int target_width, target_height, max_size;
    bool target_depth;
    GameMenu *game;
    RenderMenus settings;
    int aspect43, game_pixels, wire, full_bright, resolution;
    int stepped; /* Show only the steps of the game. */
};

FilmRenderer *film_renderer_open(const char *directory, bool vr, GameMenu *game,
                                 const uint8_t *image, size_t size, uint16_t ss)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/RES", directory) >= (int)sizeof path ||
        mesh_load(path) != 0 ||
        island_load_image(image, size, ss) != 0) {
        fprintf(stderr, "Cannot load island and meshes from %s\n", directory);
        return NULL;
    }
    load_font(path);
    FilmRenderer *r = calloc(1, sizeof *r);
    if (!r)
        return NULL;
    if (vr)
        vr_preload();
    if (gl_open(&r->gl, "Stunt Island 3D", 1, vr, true)) {
        free(r);
        return NULL;
    }
    if (vr) {
        const char *sim = getenv("STUNT_VR_SIM");
        r->vr = vr_open("stunt-island", sim && !strcmp(sim, "1"));
        if (!r->vr) {
            film_renderer_close(r);
            return NULL;
        }
        vr_enable_pointer(r->vr, 0);
        fprintf(stderr, "stunt-island: VR: %s\n", vr_description(r->vr));
    }
    glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &r->max_size);
    r->resolution = 2;
    r->game = game;
    render_menus(&game->root, &r->settings, &r->aspect43, &r->game_pixels, &game->fullscreen,
                 &r->wire, &r->full_bright, &r->resolution);
    menu_option(&r->settings.display, "Motion", &r->stepped, "Smooth", "Game");
    game_debug(game, &r->settings.debug);
    if (vr) {
        game->vr = r->vr;
        game->headset = &r->headset;
        vr_menu(&game->root, &r->headset, r->vr, true);
        menu_action(&game->root, "Recenter VR", GAME_RECENTER);
    }
    SDL_GL_ResetAttributes();
    return r;
}

/* The main thread can paint the desktop menu while the headset draws.
 * Publish allocation failures only after the worker finishes. */
void film_renderer_complete(FilmRenderer *r)
{
    if (r->msaa_failed) {
        r->headset.msaa = 0;
        r->msaa_failed = false;
    }
}

bool game_menu_open(const GameMenu *g)
{
    return g && g->root.open;
}

bool game_menu_event(GameMenu *g, SDL_Window *window, const SDL_Event *event,
                     SDL_KeyboardEvent *key)
{
    if (event->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
        event->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
        g->fullscreen = event->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
        return g->root.open;
    }
    if (!g->root.open) {
        bool start = event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                     event->gbutton.button == SDL_GAMEPAD_BUTTON_START;
        bool shortcut = event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_F12 &&
                        !(event->key.mod & (SDL_KMOD_SHIFT | SDL_KMOD_CTRL | SDL_KMOD_ALT));
        if (!start && !shortcut)
            return false;
        if (shortcut && event->key.repeat)
            return true;
        g->fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
        g->captured = SDL_GetWindowRelativeMouseMode(window);
        g->cursor_visible = SDL_CursorVisible();
        g->typing = false;
        menu_open(&g->root, window);
        SDL_ShowCursor();
        return true;
    }
    if (event->type == SDL_EVENT_WINDOW_FOCUS_LOST)
        g->captured = false;
    if (event->type != SDL_EVENT_KEY_DOWN && event->type != SDL_EVENT_KEY_UP &&
        event->type != SDL_EVENT_MOUSE_BUTTON_DOWN && event->type != SDL_EVENT_MOUSE_BUTTON_UP &&
        event->type != SDL_EVENT_MOUSE_MOTION && event->type != SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
        event->type != SDL_EVENT_GAMEPAD_AXIS_MOTION)
        return false;
    int was = g->fullscreen;
    if (g->typing) {
        keyboard_event(g, window, event, key);
    } else {
        menu_event(&g->root, window, event);
        if (g->headset)
            vr_save_settings(g->headset);
        if (g->root.action == GAME_KEYBOARD) {
            g->root.action = 0;
            g->root.open = 1;
            g->typing = true;
        }
    }
    menu_fullscreen(window, was, g->fullscreen);
    if (!g->root.open) {
        if (g->captured)
            SDL_SetWindowRelativeMouseMode(window, true);
        if (!g->cursor_visible)
            SDL_HideCursor();
        int action = g->root.action;
        if (action == GAME_RECENTER && g->vr) {
            vr_recenter(g->vr);
        } else if (action == GAME_QUIT) {
            SDL_Event quit = {.type = SDL_EVENT_QUIT};
            SDL_PushEvent(&quit);
        } else if (action == GAME_SAVE || action == GAME_LOAD) {
            SDL_Event shortcut = {.key = {.type = SDL_EVENT_KEY_DOWN, .mod = SDL_KMOD_SHIFT,
                .key = action == GAME_SAVE ? SDLK_F5 : SDLK_F8}};
            SDL_PushEvent(&shortcut);
        } else if (action <= GAME_CAMERA1) {
            key->key = SDLK_F1 + (GAME_CAMERA1 - action);
            key->mod = SDL_KMOD_CTRL;
        } else if (action > 0) {
            key->key = action;
        }
    }
    return true;
}

void game_menu_paint(GameMenu *g, uint32_t *pixels)
{
    Frame43 f = {.pixels = pixels};
    if (!g->typing || !g->root.open) {
        paint_menu(&g->root, f);
        return;
    }
    int top = keyboard_y(g);
    vga_panel(0, &f, KEY_X - 6, top - 20, KEY_COLS * KEY_W + 12, KEY_ROWS * KEY_H + 24,
              "A Type   X Erase   Y Enter   B Back   LB Move");
    for (int i = 0; i < (int)SDL_arraysize(game_keys); ++i)
        vga_framed_button(0, &f, KEY_X + 2 + i % KEY_COLS * KEY_W, top + 2 + i / KEY_COLS * KEY_H,
                          KEY_W - 4, game_keys[i].label, i == g->selected);
}

bool film_smooth(const FilmRenderer *r)
{
    return !r->stepped;
}

void film_layout(FilmRenderer *r, SDL_Window *window, LiveView *v)
{
    int w, h;
    if (!SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) {
        w = STUNT_WIDTH;
        h = STUNT_DISPLAY_HEIGHT;
    }
    v->pilot_view = false;
    if (r->headset.cockpit && !v->eye && (v->objects[0][1] & 3) == 3) {
        const PilotSeat *seat = pilot_seat(rd16(v->objects[0] + 2));
        Cockpit family = cockpit_view(v->left, v->top, v->right, v->bottom);
        /* Panel-free scripts request 200 rows. The pilot view can
         * reserve the bottom 30 for the game's flight readouts. */
        bool open_view = !v->left && !v->top && v->right == STUNT_WIDTH - 1 &&
                         (v->bottom == STUNT_HEIGHT - 1 || v->bottom == 169);
        v->pilot_view = seat && seat->panel == family && (family != COCKPIT_NONE || open_view);
    }
    /* Preserve the centered guest frame. A full-width viewport can
       reveal more world on either side while the panel stays 4:3. */
    double width = STUNT_WIDTH;
    if (!r->aspect43 && ((v->left == 0 && v->right == STUNT_WIDTH - 1) ||
                         cockpit_airliner_view(v->left, v->top, v->right, v->bottom)))
        width = fmax(width, (double)w * STUNT_DISPLAY_HEIGHT / h);
    /* Round guest coordinates independently of the physical target. */
    v->side = (int)lround((width - STUNT_WIDTH) / 2);
    double scale = fmin(w / width, (double)h / STUNT_DISPLAY_HEIGHT) / (1 << (2 - r->resolution));
    scale = fmin(scale, r->max_size / width);
    v->width = SDL_max(1, (int)lround(width * scale));
    v->height = SDL_max(1, (int)lround(STUNT_DISPLAY_HEIGHT * scale));
    v->row_start = SDL_min(v->height - 1,
                           (v->top * v->height + STUNT_HEIGHT - 1) / STUNT_HEIGHT);
    v->row_end = SDL_max(v->row_start + 1,
                         ((v->bottom + 1) * v->height + STUNT_HEIGHT - 1) / STUNT_HEIGHT);
}

/* The hidden GL window only supplies a context. Its drawable does not
   follow the SDL presentation window, especially on fullscreen changes. */
static bool bind_desktop(FilmRenderer *r, int w, int h, bool depth)
{
    if (!r->target) {
        glGenFramebuffers(1, &r->target);
        glGenRenderbuffers(1, &r->color);
        glGenRenderbuffers(1, &r->depth);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, r->target);
    if (r->target_width == w && r->target_height == h && r->target_depth == depth)
        return true;
    glBindRenderbuffer(GL_RENDERBUFFER, r->color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, r->color);
    if (depth) {
        glBindRenderbuffer(GL_RENDERBUFFER, r->depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, w, h);
    }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                              depth ? r->depth : 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                              depth ? r->depth : 0);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    r->target_depth = depth;
    r->target_width = w;
    r->target_height = h;
    return true;
}

void film_renderer_close(FilmRenderer *r)
{
    if (!r)
        return;
    SDL_GL_MakeCurrent(r->gl.window, r->gl.context);
    if (r->vr)
        vr_close(r->vr);
    model_buffers_free(&r->airframe);
    SDL_GL_DestroyContext(r->gl.context);
    SDL_DestroyWindow(r->gl.window);
    free(r);
}

/* Tracking refreshes even on a static menu. Keep the mip chain until
 * the image changes and share it between the two eye projections. */
static void update_panel(FilmRenderer *r, const uint8_t *pixels)
{
    bool fresh = !r->panel;
    if (fresh)
        glGenTextures(1, &r->panel);
    glBindTexture(GL_TEXTURE_2D, r->panel);
    if (fresh || r->panel_filter != r->headset.filter) {
        r->panel_filter = r->headset.filter;
        bool pixel = r->panel_filter == FILTER_PIXEL;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        pixel ? GL_NEAREST : GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, pixel ? GL_NEAREST : GL_LINEAR);
    }
    if (fresh) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, STUNT_WIDTH, STUNT_HEIGHT, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    } else {
        if (!memcmp(r->panel_pixels, pixels, sizeof r->panel_pixels))
            return;
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STUNT_WIDTH, STUNT_HEIGHT,
                        GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
    glGenerateMipmap(GL_TEXTURE_2D);
    memcpy(r->panel_pixels, pixels, sizeof r->panel_pixels);
}

static void draw_panel_strip(FilmRenderer *r, const float quad[][5], int count)
{
    /* Panel texels are opaque VGA colors or transparent black. Filtering
     * gives premultiplied coverage at cockpit and glyph edges. Use the
     * sampled RGBA directly, bypassing the scene's cutout and grading. */
    glUniform1i(r->gl.textured, r->panel_filter == FILTER_SHARP ? 3 : 2);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindTexture(GL_TEXTURE_2D, r->panel);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof quad[0], quad[0]);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof quad[0], quad[0] + 3);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, count);
    glDisable(GL_BLEND);
    glUniform1i(r->gl.textured, 0);
}

/* Seat-fixed guest art. The transparent opening reveals the independently
 * projected world, so head movement never moves the instruments. */
static void draw_guest_panel(FilmRenderer *r, const VrEye *eye, Panel screen)
{
    static const float quad[4][5] = {
        {0, PANEL_H, 0, 0, 0}, {0, 0, 0, 0, 1},
        {PANEL_W, PANEL_H, 0, 1, 0}, {PANEL_W, 0, 0, 1, 1}
    };
    float pm[16];
    panel_mvp(pm, eye, screen);
    glUniformMatrix4fv(r->gl.mvp, 1, GL_FALSE, pm);
    draw_panel_strip(r, quad, SDL_arraysize(quad));
}

/* Use the pose and crop of the displayed frame. A desktop click in
 * either eye becomes a seat-space ray, just like a controller aim. */
LivePointer film_mirror_hit(const FilmRenderer *r, float x, float y)
{
    for (int i = 0; i < 2; ++i) {
        const VrTile *t = &r->tiles[i];
        if (x < t->x || x >= t->x + t->w || y < t->y || y >= t->y + t->h)
            continue;
        const VrEye *eye = &r->eyes[i];
        float u = (t->sx + (x - t->x) * t->sw / t->w) / eye->width;
        float v = (t->sy + (y - t->y) * t->sh / t->h) / eye->height;
        float dx = eye->tan_left + u * (eye->tan_right - eye->tan_left);
        float dy = eye->tan_up + v * (eye->tan_down - eye->tan_up);
        VrRay ray = {0};
        for (int k = 0; k < 3; ++k) {
            const float *row = eye->rot + 3*k;
            ray.origin[k] = eye->pos[k];
            ray.direction[k] = row[0]*dx + row[1]*dy - row[2];
        }
        return panel_hit(&ray, r->mirror_panel);
    }
    return (LivePointer){0};
}

typedef struct {
    const PilotSeat *seat;
    const Mesh *mesh;
} FlightDeck;

/* Draw the aircraft in seat coordinates with the same tracked pose as
 * the world. A fresh depth range keeps the nearby fittings precise. */
static void draw_flight_deck(FilmRenderer *r, const VrEye *xr, const FlightDeck *deck)
{
    StereoEye e;
    memcpy(e.rot, xr->rot, sizeof e.rot);
    for (int k = 0; k < 3; ++k)
        e.pos[k] = xr->pos[k] * FEET_PER_METRE / r->headset.scale;
    e.fov = (Fov){xr->tan_left, xr->tan_right, xr->tan_down, xr->tan_up};
    float basis[16], view[16], proj[16], mvp[16];
    object_basis(basis, 0, 0, 0);
    eye_view(view, &e, basis);
    frustum(proj, e.fov, .08f, 500.f);
    multiply(mvp, proj, view);
    glUniformMatrix4fv(r->gl.mvp, 1, GL_FALSE, mvp);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    float fovy = atanf(e.fov.up) - atanf(e.fov.down);
    Head head = xr_head(r->eyes, 2, basis, r->headset.scale);
    draw_airframe(&r->gl, &r->airframe, deck->mesh, deck->seat, (SpriteView){view, &head},
                  mvp, fovy, xr->height, r->wire, r->textures, r->headset.cut,
                  r->headset.cull, r->headset.cabin);

    if (!r->headset.cabin || deck->seat->panel == COCKPIT_NONE) {
        glDisable(GL_DEPTH_TEST);
        return;
    }
    /* Follow the curved top of the instrument art in VGA pixels.
     * A rectangular crop at the viewport edge cuts through the dials.
     * The light aircraft's windshield posts meet the arch near x=64. */
    static const int light[][2] = {
        {0,142}, {40,142}, {52,134}, {75,124}, {108,99}, {122,95},
        {198,95}, {212,99}, {245,124}, {268,134}, {280,142}, {320,142}
    };
    static const int jet[][2] = {
        {0,134}, {40,134}, {65,120}, {110,107}, {160,104},
        {210,107}, {255,120}, {280,134}, {320,134}
    };
    static const int biplane[][2] = {
        {0,154}, {40,120}, {75,101}, {122,90}, {160,88},
        {198,90}, {245,101}, {280,120}, {320,154}
    };
    static const int fighter[][2] = {
        {0,149}, {35,126}, {96,93}, {117,88},
        {203,88}, {224,93}, {285,126}, {320,149}
    };
    static const int airliner[][2] = {
        {0,132}, {38,115}, {90,106}, {140,102}, {320,102}
    };
    static const struct {
        const int (*edge)[2];
        int count, top;
    } profiles[] = {
        [COCKPIT_LIGHT] = {light, SDL_arraysize(light), 95},
        [COCKPIT_JET] = {jet, SDL_arraysize(jet), 104},
        [COCKPIT_BIPLANE] = {biplane, SDL_arraysize(biplane), 88},
        [COCKPIT_FIGHTER] = {fighter, SDL_arraysize(fighter), 88},
        [COCKPIT_AIRLINER] = {airliner, SDL_arraysize(airliner), 102},
    };
    Cockpit panel = deck->seat->panel;
    const int (*edge)[2] = profiles[panel].edge;
    int count = profiles[panel].count;
    float strip[2 * count][5];
    float w = deck->seat->half_width - .13f;
    float scale = 2*w * GAME_PIXEL_ASPECT / STUNT_WIDTH;
    for (int i = 0; i < count; ++i) {
        for (int k = 0; k < 2; ++k) {
            float *p = strip[2*i+k];
            float row = k ? STUNT_HEIGHT : edge[i][1];
            p[3] = (float)edge[i][0] / STUNT_WIDTH;
            p[4] = row / STUNT_HEIGHT;
            p[0] = (2*p[3] - 1) * w;
            p[1] = -.75f - (row - profiles[panel].top) * scale;
            p[2] = 2.38f;
        }
    }
    draw_panel_strip(r, strip, 2 * count);
    glDisable(GL_DEPTH_TEST);
}

static bool draw_headset(FilmRenderer *r, const uint8_t *panel, const FlightDeck *deck,
                         const Scene *scene, const float *view, LivePointer *pointer)
{
    VrEye *xr = r->eyes;
    if (panel && r->vr && vr_begin_frame(r->vr, xr) == VR_RENDER) {
        if (!vr_set_samples(r->vr, r->headset.samples[r->headset.msaa]))
            r->msaa_failed = true;
        Panel screen = panel_geometry(&r->headset);
        VrRay rays[2];
        if (pointer) {
            vr_pointers(r->vr, rays);
            LivePointer current = panel_pick(rays, screen, &r->pointer_hand);
            /* Leaving the screen releases the mouse, but keeping the
             * trigger held must not click again on re-entry. */
            current.pressed = rays[r->pointer_hand].pressed;
            *pointer = current;
        }
        update_panel(r, panel);
        SceneView views[2];
        Head head;
        if (scene) {
            head = xr_head(xr, 2, view, r->headset.scale);
            for (int e = 0; e < 2; ++e)
                xr_view(&views[e], &xr[e], view, r->headset.scale, &head);
            prepare_views(&r->gl, scene, views, 2);
        }
        for (int e = 0; e < 2; ++e) {
            vr_bind_eye(r->vr, e);
            if (scene) {
                draw_scene(&r->gl, scene, &views[e]);
            } else {
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_DEPTH_TEST);
                glClearColor(0, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glUseProgram(r->gl.program);
                ungraded(&r->gl);
                glEnableVertexAttribArray(0);
                glEnableVertexAttribArray(1);
            }
            if (deck)
                draw_flight_deck(r, &xr[e], deck);
            if (!deck || !r->headset.cabin || deck->seat->panel == COCKPIT_NONE)
                draw_guest_panel(r, &xr[e], screen);
            if (pointer && pointer->hit)
                draw_laser(&rays[r->pointer_hand], *pointer, screen);
            vr_finish_eye(r->vr, e);
        }
        vr_end_frame(r->vr);
        r->mirror_panel = screen;
        return true;
    }
    return false;
}

bool film_renderer_screen(FilmRenderer *r, const uint8_t *panel, LivePointer *pointer)
{
    *pointer = (LivePointer){0};
    draw_headset(r, panel, NULL, NULL, NULL, pointer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return glGetError() == GL_NO_ERROR;
}

bool film_renderer_draw(FilmRenderer *r, LiveView *v, const uint8_t *panel,
                        uint8_t *rgba, uint32_t *frame, LivePointer *pointer)
{
    SceneObject objects[LIVE_OBJECTS] = {0};
    for (unsigned i = 0; i < v->count; ++i) {
        const uint8_t *record = v->objects[i];
        size_t pos = 4;
        read_pose(record, sizeof v->objects[i], &pos, FILM_POSITION | FILM_ANGLES,
                  &objects[i].pose);
        objects[i].flags = record[1];
        if ((record[1] & 3) == 3)
            objects[i].shape = rd16(record + 2);
        objects[i].camera = objects[i].shape == CAMERA_PROP_SHAPE;
        objects[i].parameter = rd16(record + 0x16);
    }
    Sample eye = objects[v->eye].pose;
    float view[16];
    object_basis(view, -turns(v->yaw) * radians_per_turn, turns(v->pitch) * radians_per_turn,
                 turns(v->roll) * radians_per_turn);
    Grade grade;
    grade_build(&grade, round_high(v->saturation),
                r->full_bright ? PALETTE_GRADE_UNITY : round_high(v->brightness), v->sun);
    MeshRuntime runtime = {
        .scene_time = v->time << 12, .gear_angle = v->gear,
        .propeller_angle = (v->propeller - v->spin) << 8,
        .propeller_speed = SDL_min(v->spin, 255u) << 8,
    };
    float fy = r->game_pixels ? v->focal : v->focal / GAME_PIXEL_ASPECT;
    int w = v->width, h = v->row_end - v->row_start;
    Scene scene = build_scene(objects, v->count, v->eye, runtime, eye.x, eye.y, eye.z,
                              (v->bottom + 1 - v->top) / (fy * h), &grade, r->wire, 1, r->textures);
    FlightDeck deck = {0};
    float pilot_view[16];
    if (v->pilot_view && !r->game->root.open && panel) {
        deck.seat = pilot_seat(objects[0].shape);
        runtime.object_parameter = objects[0].parameter;
        deck.mesh = mesh_shape_at(objects[0].shape, runtime);
        object_basis(pilot_view, eye.yaw * radians_per_turn, eye.pitch * radians_per_turn,
                     eye.roll * radians_per_turn);
        pilot_view[13] = -deck.seat->height;
        pilot_view[14] = deck.seat->forward;
    }
    v->mirrored = draw_headset(r, panel, deck.mesh ? &deck : NULL, &scene,
                               deck.mesh ? pilot_view : view, r->game->root.open ? pointer : NULL);
    if (v->mirrored) {
        /* The resolved eyes include the entire cockpit and HUD. Blit
         * once into the hidden context's readback target in SDL order. */
        if (!bind_desktop(r, w, v->height, false))
            return false;
        vr_mirror(r->vr, w, v->height, r->headset.eyes, r->headset.crop, true, r->tiles);
        glBindFramebuffer(GL_FRAMEBUFFER, r->target);
        /* VR uses desktop GL, including BGRA packed ARGB8888 readback. */
        glReadPixels(0, 0, w, v->height, GL_BGRA_EXT, GL_UNSIGNED_INT_8_8_8_8_REV, frame);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return glGetError() == GL_NO_ERROR;
    }
    /* Ordinary GL, embedded previews and frames without an active
     * headset still need the guest's asymmetric projection. */
    Fov fov = {(-v->side - v->cx) / v->focal, (STUNT_WIDTH + v->side - v->cx) / v->focal,
               (v->cy - v->bottom - 1) / fy, (v->cy - v->top) / fy};
    if (!bind_desktop(r, w, h, true))
        return false;
    SceneView desktop = {.fov = fov, .w = w, .h = h};
    memcpy(desktop.view, view, sizeof desktop.view);
    prepare_views(&r->gl, &scene, &desktop, 1);
    draw_scene(&r->gl, &scene, &desktop);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return glGetError() == GL_NO_ERROR;
}
