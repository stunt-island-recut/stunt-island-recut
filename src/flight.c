/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "flight.h"
#include "signature.h"

enum { RATE_UNIT = 65536, INTEGRATION_OFFSET = 60 };

/* Roll and pitch limiters, followed by the start of attitude integration. */
static const Signature limiter = SIGNATURE(
    0xa1, 0x00, 0x34, 0xf7, 0x26, 0x2a, 0x92, 0xf7, 0x64, 0x3a,
    0x2b, 0x1e, 0xd6, 0x33, 0x3b, 0xda, 0x7c, 0x02, 0x8b, 0xda,
    0x03, 0xd3, 0x7f, 0x02, 0x2b, 0xda, 0x01, 0x1e, 0xd6, 0x33,
    0xa1, 0x02, 0x34, 0xf7, 0x26, 0x2a, 0x92, 0xf7, 0x64, 0x3a,
    0x2b, 0x0e, 0xd8, 0x33, 0x3b, 0xca, 0x7c, 0x02, 0x8b, 0xca,
    0x03, 0xd1, 0x7f, 0x02, 0x2b, 0xca, 0x01, 0x0e, 0xd8, 0x33,
    0xa1, 0xd8, 0x33, 0xf7, 0x2e, 0x2a, 0x92);

static const Signature take_reset = SIGNATURE(
    0xbf, 0xca, 0x33, 0xb9, 0x16, 0x00, 0xd1, 0xe9,
    0x33, 0xc0, 0xf3, 0xab, 0xa1, 0xf8, 0x33);

static const Signature landing_reset = SIGNATURE(
    0x33, 0xc0, 0xa3, 0xdc, 0x33, 0xa3, 0xd6, 0x33,
    0xa3, 0xd8, 0x33, 0x8b, 0x44, 0x12);

static uint16_t word(const uint8_t *bytes)
{
    return bytes[0] | ((uint16_t)bytes[1] << 8);
}

static void update_rate(uint8_t *rate, int16_t target, int64_t limit,
                        int32_t *fraction)
{
    int64_t current = (int64_t)(int16_t)word(rate) * RATE_UNIT + *fraction;
    int64_t change = (int64_t)target * RATE_UNIT - current;
    if (change > limit)
        change = limit;
    if (change < -limit)
        change = -limit;
    current += change;

    /* Keep the same whole-word rate for the guest's attitude routine and
       carry the sub-unit part in the host, with symmetric rounding. */
    uint16_t whole = (uint16_t)(current / RATE_UNIT);
    rate[0] = (uint8_t)whole;
    rate[1] = (uint8_t)(whole >> 8);
    *fraction = (int32_t)(current % RATE_UNIT);
}

static void apply_limiter(uc_engine *cpu, uint64_t address, uint32_t size,
                          void *user)
{
    (void)address;
    (void)size;
    FlightPhysics *physics = user;
    uint16_t ds, si, roll_target, pitch_target;
    int registers[] = { UC_X86_REG_DS, UC_X86_REG_SI, UC_X86_REG_BX, UC_X86_REG_CX };
    void *values[] = { &ds, &si, &roll_target, &pitch_target };
    uint8_t rates[4], coefficients[4], ticks[2], speed[2];
    uc_err error = uc_reg_read_batch(cpu, registers, values, 4);
    if (error == UC_ERR_OK) {
        uint32_t base = (uint32_t)ds << 4;
        error = uc_mem_read(cpu, base + 0x33d6, rates, sizeof(rates));
        if (error == UC_ERR_OK)
            error = uc_mem_read(cpu, base + 0x3400, coefficients, sizeof(coefficients));
        if (error == UC_ERR_OK)
            error = uc_mem_read(cpu, base + 0x922a, ticks, sizeof(ticks));
        if (error == UC_ERR_OK)
            error = uc_mem_read(cpu, base + (uint16_t)(si + 0x3a), speed, sizeof(speed));
        if (error == UC_ERR_OK) {
            int64_t speed_ticks = (int64_t)word(speed) * word(ticks);
            update_rate(rates, (int16_t)roll_target, speed_ticks * word(coefficients),
                        &physics->roll_fraction);
            update_rate(rates + 2, (int16_t)pitch_target,
                        speed_ticks * word(coefficients + 2), &physics->pitch_fraction);
            error = uc_mem_write(cpu, base + 0x33d6, rates, sizeof(rates));
        }
    }
    if (error != UC_ERR_OK) {
        physics->error = error;
        uc_emu_stop(cpu);
    }
}

static void reset_rates(uc_engine *cpu, uint64_t address, uint32_t size, void *user)
{
    (void)cpu;
    (void)address;
    (void)size;
    FlightPhysics *physics = user;
    physics->roll_fraction = physics->pitch_fraction = 0;
}

uc_err flight_patch(uc_engine *cpu, uint8_t *image, size_t size,
                    uint32_t image_address, FlightPhysics *physics)
{
    size_t site, take, landing;
    if (!signature_find_unique(image, size, &limiter, &site) ||
        !signature_find_unique(image, size, &take_reset, &take) ||
        !signature_find_unique(image, size, &landing_reset, &landing))
        return UC_ERR_ARG;

    uint64_t limiter_address = image_address + site;
    uint64_t take_address = image_address + take;
    uint64_t landing_address = image_address + landing;
    uc_hook hook;
    uc_err error = uc_hook_add(cpu, &hook, UC_HOOK_CODE, apply_limiter, physics,
                               limiter_address, limiter_address);
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &hook, UC_HOOK_CODE, reset_rates, physics,
                            take_address, take_address);
    if (error == UC_ERR_OK)
        error = uc_hook_add(cpu, &hook, UC_HOOK_CODE, reset_rates, physics,
                            landing_address, landing_address);
    if (error == UC_ERR_OK) {
        /* The hook replaces both limiters. Jump to the original integration. */
        image[site] = 0xeb;
        image[site + 1] = INTEGRATION_OFFSET - 2;
    }
    return error;
}
