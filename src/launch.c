/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "launch.h"
#include "signature.h"

#include <stdlib.h>
#include <string.h>

/* The offsets in the comments are in the original release, where the main
   code segment is 1000h and the main data segment is 2486h. */

/* 2e9e: plays the intro. When VAULT\INTRO.FLM does not open, it jumps
   straight to the island menu setup at 2f2c. */
static const Signature intro = SIGNATURE(
    0xba, ANY, ANY,                           /* mov dx,intro film */
    0xe8, ANY, ANY,                           /* call open */
    0x73, 0x03,                               /* jnc play */
    0xe9, ANY, ANY,                           /* jmp island menu setup */
    0xbf, ANY, ANY,                           /* mov di,scene record */
    0xe8, ANY, ANY,
    0xc6, 0x06, ANY, ANY, 0xff,
    0xc6, 0x06, ANY, ANY, 0xff,
    0xc6, 0x06, ANY, ANY, 0x00);
enum { INTRO_SKIP = 9 };

/* 2f70: the island menu asks whether to enter the competition. "No" jumps
   to the free-play setup at 3175. */
static const Signature contest = SIGNATURE(
    0xc6, 0x06, ANY, ANY, 0x00,               /* mov byte [contest],0 */
    0xbe, ANY, ANY,                           /* mov si,question */
    0xe8, ANY, ANY,                           /* call yes/no box */
    0x73, 0x03,                               /* jnc contest */
    0xe9, ANY, ANY,                           /* jmp free play */
    0xc6, 0x06, ANY, ANY, 0xff,               /* mov byte [contest],0ffh */
    0xb8, 0x00, 0x90);                        /* mov ax,9000h (pilot list) */
enum { CONTEST_FLAG = 2, CONTEST_FREE_PLAY = 14, CONTEST_FLAG_AGAIN = 18 };

/* 3175: free play asks whether the player edits the takes, then sets up
   the island menu and returns to the main loop. */
static const Signature free_play = SIGNATURE(
    0xe8, ANY, ANY,                           /* call */
    0xbe, ANY, ANY,                           /* mov si,question */
    0xe8, ANY, ANY,                           /* call yes/no box */
    0x1a, 0xc0, 0xf6, 0xd0,                   /* sbb al,al; not al */
    0xa2, ANY, ANY);                          /* mov [own editing],al */
enum { FREE_PLAY_EDITING = 14, FREE_PLAY_RESUME = 16 };

/* c035: the set designer's Shoot button saves the scene to SETS\TEMP.$$$
   and jumps to the take setup at 3eac. */
static const Signature shoot = SIGNATURE(
    0xe8, ANY, ANY,                           /* call check props */
    0x72, 0x11,                               /* jc done */
    0xba, ANY, ANY,                           /* mov dx,SETS\TEMP.$$$ */
    0xe8, ANY, ANY,                           /* call save scene */
    0x73, 0x06,                               /* jnc saved */
    0xe8, ANY, ANY,
    0xe9, ANY, ANY,                           /* jmp shutdown */
    0xe9, ANY, ANY);                          /* jmp take setup */
enum { SHOOT_TAKE_SETUP = 20 };

/* 3eac: the take setup. Without a contest stunt it loads the scene from
   SETS\TEMP.$$$, shows the director's take screen, and returns. */
static const Signature take_setup = SIGNATURE(
    0xc6, 0x06, ANY, ANY, 0x00,               /* mov byte [take],0 */
    0xc6, 0x06, ANY, ANY, 0x00,               /* mov byte [take result],0 */
    0xe8, ANY, ANY,
    0x80, 0x3e, ANY, ANY, 0x00,               /* cmp byte [contest stunt],0 */
    0x74);
enum { TAKE_SETUP_TAKE = 2, TAKE_SETUP_STUNT = 15 };

/* 4599: the take screen's Action button. It starts the stunt flight,
   runs its first frame, and returns. */
static const Signature action = SIGNATURE(
    0x80, 0x3e, ANY, ANY, 0x00,               /* cmp byte [take],0 */
    0x74, 0x09,
    0xb8, ANY, ANY,                           /* mov ax,voice clip */
    0xe8, ANY, ANY,
    0xe8, ANY, ANY,
    0x83, 0x3e, ANY, ANY, 0x00,               /* cmp word [last take],0 */
    0x74, 0x08,
    0xe8, ANY, ANY,
    0x73, 0x03,
    0xe9, ANY, ANY,
    0xb8, ANY, ANY, 0xbb, ANY, ANY, 0xb9, ANY, ANY, 0xe8);
enum { ACTION_TAKE = 2 };

enum {
    SET_HEADER_SIZE = 0x54,
    SET_EVENT_COUNT = 0x53,
    SET_EVENT_SIZE = 67,
    SET_PROP_SIZE = 64,
    SEGMENT_SIZE = 0x10000
};

typedef enum { STEP_NONE, STEP_INTRO, STEP_CONTEST } Step;

struct Launch {
    uc_engine *cpu;
    uc_hook intro_hook, contest_hook;
    uint32_t image_address;
    /* Offsets in the image. */
    uint32_t intro, island_setup, contest, free_play_resume, take_setup, action;
    /* Offsets in the main data segment. */
    uint16_t contest_flag, own_editing, contest_stunt;
    Step pending;
    bool done;
};

static uint16_t image_word(const uint8_t *image, size_t offset)
{
    return (uint16_t)(image[offset] | image[offset + 1] << 8);
}

/* The target of the rel16 jump whose displacement is at offset. */
static size_t jump_target(const uint8_t *image, size_t offset)
{
    return (offset + 2 + image_word(image, offset)) & 0xffff;
}

static uint16_t reg16(uc_engine *cpu, int reg)
{
    uint32_t value = 0;
    uc_reg_read(cpu, reg, &value);
    return (uint16_t)value;
}

static uc_err put_byte(uc_engine *cpu, uint16_t segment, uint16_t offset, uint8_t value)
{
    return uc_mem_write(cpu, (uint32_t)segment * 16 + offset, &value, 1);
}

static void on_intro(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Launch *launch = user;
    if (launch->done)
        return;
    launch->pending = STEP_INTRO;
    uc_emu_stop(cpu);
}

static void on_contest(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)address;
    (void)size;
    Launch *launch = user;
    if (launch->done)
        return;
    launch->pending = STEP_CONTEST;
    uc_emu_stop(cpu);
}

bool launch_valid_set(const uint8_t *data, size_t size)
{
    if (size < SET_HEADER_SIZE || size >= SEGMENT_SIZE - 4)
        return false;
    size_t props = SET_HEADER_SIZE + (size_t)data[SET_EVENT_COUNT] * SET_EVENT_SIZE;
    return props <= size && (size - props) % SET_PROP_SIZE == 0;
}

void launch_disable_failures(uint8_t *data)
{
    enum { ACTION_OFFSET = 11, ACTION_SIZE = 7, FINISH = 5, VALUE_OFFSET = 3 };
    for (size_t i = 0; i < data[SET_EVENT_COUNT]; ++i) {
        uint8_t *event = data + SET_HEADER_SIZE + i * SET_EVENT_SIZE;
        for (size_t offset = ACTION_OFFSET; offset < SET_EVENT_SIZE; offset += ACTION_SIZE) {
            const uint8_t *action = event + offset;
            if (action[0] == FINISH &&
                (action[VALUE_OFFSET] || action[VALUE_OFFSET + 1] ||
                 action[VALUE_OFFSET + 2] || action[VALUE_OFFSET + 3])) {
                /* Disable the whole event, including any fade or camera cut
                   before Finish. Keep its slot for event-number references. */
                memset(event, 0, SET_EVENT_SIZE);
                break;
            }
        }
    }
}

Launch *launch_create(uc_engine *cpu, const uint8_t *image, size_t size,
                      uint32_t image_address)
{
    size_t intro_at, contest_at, shoot_at, action_at;
    if (!signature_find_unique(image, size, &intro, &intro_at) ||
        !signature_find_unique(image, size, &contest, &contest_at) ||
        !signature_find_unique(image, size, &shoot, &shoot_at) ||
        !signature_find_unique(image, size, &action, &action_at))
        return NULL;
    /* The near jumps and the return chain stay in the main code segment. */
    if (intro_at >= SEGMENT_SIZE || contest_at >= SEGMENT_SIZE ||
        shoot_at >= SEGMENT_SIZE || action_at >= SEGMENT_SIZE)
        return NULL;
    size_t island_setup = jump_target(image, intro_at + INTRO_SKIP);
    size_t free_play_at = jump_target(image, contest_at + CONTEST_FREE_PLAY);
    size_t take_setup_at = jump_target(image, shoot_at + SHOOT_TAKE_SETUP);
    if (!signature_matches(image, size, free_play_at, &free_play) ||
        !signature_matches(image, size, take_setup_at, &take_setup) ||
        image_word(image, contest_at + CONTEST_FLAG) !=
            image_word(image, contest_at + CONTEST_FLAG_AGAIN) ||
        image_word(image, take_setup_at + TAKE_SETUP_TAKE) !=
            image_word(image, action_at + ACTION_TAKE))
        return NULL;

    Launch *launch = calloc(1, sizeof(*launch));
    if (!launch)
        return NULL;
    launch->cpu = cpu;
    launch->image_address = image_address;
    launch->intro = (uint32_t)intro_at;
    launch->island_setup = (uint32_t)island_setup;
    launch->contest = (uint32_t)contest_at;
    launch->free_play_resume = (uint32_t)(free_play_at + FREE_PLAY_RESUME);
    launch->take_setup = (uint32_t)take_setup_at;
    launch->action = (uint32_t)action_at;
    launch->contest_flag = image_word(image, contest_at + CONTEST_FLAG);
    launch->own_editing = image_word(image, free_play_at + FREE_PLAY_EDITING);
    launch->contest_stunt = image_word(image, take_setup_at + TAKE_SETUP_STUNT);

    uint64_t intro_address = image_address + launch->intro;
    uint64_t contest_address = image_address + launch->contest;
    if (uc_hook_add(cpu, &launch->intro_hook, UC_HOOK_CODE, on_intro, launch,
                    intro_address, intro_address) != UC_ERR_OK) {
        free(launch);
        return NULL;
    }
    if (uc_hook_add(cpu, &launch->contest_hook, UC_HOOK_CODE, on_contest, launch,
                    contest_address, contest_address) != UC_ERR_OK) {
        uc_hook_del(cpu, launch->intro_hook);
        free(launch);
        return NULL;
    }
    return launch;
}

void launch_destroy(Launch *launch)
{
    if (!launch)
        return;
    uc_hook_del(launch->cpu, launch->intro_hook);
    uc_hook_del(launch->cpu, launch->contest_hook);
    free(launch);
}

bool launch_pending(const Launch *launch)
{
    return launch && launch->pending != STEP_NONE;
}

void launch_cancel_pending(Launch *launch)
{
    if (launch)
        launch->pending = STEP_NONE;
}

uc_err launch_run(Launch *launch, uc_engine *cpu, uint64_t *resume)
{
    Step step = launch->pending;
    launch->pending = STEP_NONE;
    if (step == STEP_INTRO) {
        *resume = launch->image_address + launch->island_setup;
        return UC_ERR_OK;
    }

    /* Answer the two free-play questions with "no", make sure no contest
       stunt is selected, and return from the free-play setup into the take
       setup and then the Action button. The button returns to the main
       loop, where the island menu setup would have returned. */
    uint16_t ds = reg16(cpu, UC_X86_REG_DS);
    uint16_t ss = reg16(cpu, UC_X86_REG_SS);
    uint16_t sp = (uint16_t)(reg16(cpu, UC_X86_REG_SP) - 4);
    uint8_t chain[4] = {
        (uint8_t)launch->take_setup, (uint8_t)(launch->take_setup >> 8),
        (uint8_t)launch->action, (uint8_t)(launch->action >> 8)
    };
    uc_err error = put_byte(cpu, ds, launch->contest_flag, 0);
    if (error == UC_ERR_OK)
        error = put_byte(cpu, ds, launch->own_editing, 0);
    if (error == UC_ERR_OK)
        error = put_byte(cpu, ds, launch->contest_stunt, 0);
    if (error == UC_ERR_OK)
        error = uc_mem_write(cpu, (uint32_t)ss * 16 + sp, chain, sizeof(chain));
    if (error == UC_ERR_OK)
        error = uc_reg_write(cpu, UC_X86_REG_SP, &(uint32_t){sp});
    if (error != UC_ERR_OK)
        return error;
    *resume = launch->image_address + launch->free_play_resume;
    launch->done = true;
    return UC_ERR_OK;
}
