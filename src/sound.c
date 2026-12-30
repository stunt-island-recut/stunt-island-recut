/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "sound.h"

static void queue_dma(StuntSound *sound, uc_engine *cpu, unsigned samples, bool lead)
{
    if (sound->muted)
        return;
    if (!sound->audio_attempted) {
        sound->audio_attempted = true;
        SDL_AudioSpec format = { .format = SDL_AUDIO_U8, .channels = 1,
                                 .freq = (int)sound->rate };
        if (SDL_InitSubSystem(SDL_INIT_AUDIO))
            sound->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                                       &format, NULL, NULL);
        if (sound->stream) {
            /* Two device periods absorb the lateness of the interrupt that
               starts the next block. */
            SDL_AudioSpec device;
            int frames;
            if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(sound->stream),
                                         &device, &frames) && device.freq > 0)
                sound->lead = 2 * (uint64_t)frames * SDL_NS_PER_SECOND / (uint64_t)device.freq;
            sound->lead = SDL_clamp(sound->lead, 20 * SDL_NS_PER_MS, 100 * SDL_NS_PER_MS);
            SDL_ResumeAudioStreamDevice(sound->stream);
        } else
            SDL_LogWarn(SDL_LOG_CATEGORY_AUDIO, "Sound Blaster output unavailable: %s",
                        SDL_GetError());
    }
    if (!sound->stream)
        return;

    SDL_AudioSpec format = { .format = SDL_AUDIO_U8, .channels = 1,
                             .freq = (int)sound->rate };
    if (!SDL_SetAudioStreamFormat(sound->stream, &format, NULL))
        return;

    unsigned remaining = SDL_min(samples, (unsigned)sound->dma_count + 1);
    if (lead) {
        uint8_t silence[4096];
        unsigned padding = (unsigned)(sound->lead * sound->rate / SDL_NS_PER_SECOND);
        SDL_memset(silence, 0x80, sizeof(silence));
        for (unsigned count; padding; padding -= count) {
            count = SDL_min(padding, (unsigned)sizeof(silence));
            if (!SDL_PutAudioStreamData(sound->stream, silence, (int)count))
                return;
        }
    }
    uint16_t offset = sound->dma_address;
    uint32_t page = (uint32_t)sound->dma_page << 16;
    uint8_t buffer[4096];
    while (remaining) {
        unsigned count = SDL_min(remaining, (unsigned)sizeof(buffer));
        count = SDL_min(count, 0x10000u - offset);
        if (uc_mem_read(cpu, page | offset, buffer, count) != UC_ERR_OK ||
            !SDL_PutAudioStreamData(sound->stream, buffer, (int)count))
            return;
        offset = (uint16_t)(offset + count);
        remaining -= count;
    }
}

static void start_dma(StuntSound *sound, uc_engine *cpu, unsigned samples, uint64_t now)
{
    /* The game starts the next block from the interrupt for the previous
       one, which the host delivers slightly late, and a block can be shorter
       than a device period. A new sound therefore starts after a lead of
       silence, and a block that continues the previous one counts from the
       end of the queued audio, so playback stays that far ahead of the
       device instead of falling behind on every block. */
    bool continues = sound->end && now - SDL_min(now, sound->end) < sound->lead;
    uint64_t start = continues ? sound->end : now;
    queue_dma(sound, cpu, samples, !continues);
    sound->end = start + samples * SDL_NS_PER_SECOND / sound->rate;
    sound->deadline = sound->end;
}

void stunt_sound_repeat(StuntSound *sound, uc_engine *cpu, uint64_t now)
{
    if (sound->repeat && !sound->paused && !sound->deadline)
        start_dma(sound, cpu, sound->block_samples, now);
}

static void dsp_write(StuntSound *sound, uc_engine *cpu, uint8_t value, uint64_t now)
{
    if (!sound->arguments) {
        sound->command = value;
        switch (value) {
        case 0x14:
        case 0x48:
            sound->arguments = 2;
            break;
        case 0x1c:
            sound->repeat = true;
            sound->paused = false;
            start_dma(sound, cpu, sound->block_samples, now);
            break;
        case 0x40:
            sound->arguments = 1;
            break;
        case 0xd0:
            sound->paused = true;
            sound->deadline = 0;
            sound->end = 0;
            if (sound->stream)
                SDL_ClearAudioStream(sound->stream);
            break;
        case 0xd4:
            sound->paused = false;
            stunt_sound_repeat(sound, cpu, now);
            break;
        case 0xda:
            sound->repeat = false;
            break;
        case 0xe1:
            sound->response[0] = 1;
            sound->response[1] = 2;
            sound->responses = 2;
            break;
        case 0xf2:
            sound->deadline = now;
            break;
        }
        return;
    }

    if (sound->command == 0x40) {
        sound->rate = 1000000 / (256 - value);
    } else if (sound->arguments == 2) {
        sound->length = value;
    } else {
        unsigned samples = 1 + sound->length + ((unsigned)value << 8);
        if (sound->command == 0x48) {
            sound->block_samples = samples;
        } else {
            sound->repeat = false;
            sound->paused = false;
            start_dma(sound, cpu, samples, now);
        }
    }
    --sound->arguments;
}

unsigned stunt_sound_in(StuntSound *sound, unsigned port)
{
    if (port == 0x22e)
        return sound->responses ? 0x80 : 0;
    if (port == 0x22a && sound->responses)
        return sound->response[--sound->responses];
    return 0;
}

void stunt_sound_out(StuntSound *sound, uc_engine *cpu, unsigned port, uint8_t value, uint64_t now)
{
    switch (port) {
    case 0x02:
    case 0x03: {
        uint16_t *word = port == 0x02 ? &sound->dma_address : &sound->dma_count;
        if (sound->dma_high)
            *word = (uint16_t)((*word & 0xff) | (value << 8));
        else
            *word = (uint16_t)((*word & 0xff00) | value);
        sound->dma_high = !sound->dma_high;
        break;
    }
    case 0x0c:
        sound->dma_high = false;
        break;
    case 0x83:
        sound->dma_page = value;
        break;
    case 0x226:
        if (value & 1) {
            sound->reset = true;
            sound->arguments = 0;
            sound->repeat = false;
            sound->paused = false;
            sound->responses = 0;
            sound->deadline = 0;
            sound->end = 0;
            if (sound->stream)
                SDL_ClearAudioStream(sound->stream);
        } else if (sound->reset) {
            sound->reset = false;
            sound->response[0] = 0xaa;
            sound->responses = 1;
        }
        break;
    case 0x22c:
        dsp_write(sound, cpu, value, now);
        break;
    }
}

void stunt_sound_destroy(StuntSound *sound)
{
    if (sound->stream)
        SDL_DestroyAudioStream(sound->stream);
}
