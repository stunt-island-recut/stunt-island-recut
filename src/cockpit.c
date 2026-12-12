/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */

#include "cockpit.h"

bool cockpit_light(const uint8_t *vga, int scale, const uint16_t *hud)
{
    /* Sample alternate columns on opposite ends of the mirrored rim. */
    static const uint8_t rim[] = {8, 5, 3, 2, 2, 2, 2, 2, 3, 3, 4, 4};
    for (int i = 0; i < 12; ++i) {
        int x = i & 1 ? 319 - i : i;
        int color = hud ? hud[141 * 320 + x] - 1
                        : vga[(141 * 320 * scale + x) * scale];
        if (color != 240 + rim[i])
            return false;
    }
    return true;
}

uint8_t cockpit_light_pixel(int d, int y)
{
    /* The two upper corners of the windshield taper into the glass. */
    if (y < 4) {
        static const uint8_t corner[] = {11, 8, 6, 4};
        return d + y <= 4 ? 240 + corner[y] : 0;
    }
    /* A padded sill curves away from the dash, then rises towards
       the outside. Keep it opaque below the last row of scenery. */
    if (y < 141 - d / 4)
        return 0;
    static const uint8_t leather[] = {8, 4, 3, 2, 2, 2, 2, 2, 2, 3, 4, 3, 2, 2, 1, 1};
    int depth = y - 141 + d / 4;
    if (depth < 16)
        return 240 + leather[depth];

    /* Diagonal brace disappearing behind the sill. */
    int brace = y + 2 * d - 175;
    if (brace < 0)
        return 240;
    if (brace < 28) {
        static const uint8_t tube[] = {1, 1, 2, 2, 2, 3, 3, 3, 4, 5, 7, 6, 4, 3};
        return 240 + tube[brace / 2];
    }

    /* Recessed metal side panel with a rolled lip and flush fasteners. */
    int t = depth - 16;
    static const uint8_t lip[] = {0, 0, 1, 2, 5, 4, 3, 3, 2, 1, 1, 2};
    if (t < 12)
        return 240 + lip[t];
    int x = d % 32 - 24;
    int r = x * x + (t - 17) * (t - 17);
    if (r <= 5)
        return 240 + (r <= 1 ? 3 : t < 17 ? 1 : 7);
    return 240 + (t < 31 ? 4 : t == 31 ? 2 : t == 32 ? 5 : 3);
}
