/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "cockpit.h"

/* PLANES.RES viewport opcode 18 gives each panel family its own
   window. F9 and external cameras switch back to a full-height view. */
Cockpit cockpit_view(int left, int top, int right, int bottom)
{
    if (cockpit_airliner_view(left, top, right, bottom))
        return COCKPIT_AIRLINER;
    if (left || top || right != 319)
        return COCKPIT_NONE;
    switch (bottom) {
    case 140: return COCKPIT_LIGHT;
    case 133: return COCKPIT_JET;
    case 124: return COCKPIT_BIPLANE;
    case 108: return COCKPIT_FIGHTER;
    default: return COCKPIT_NONE;
    }
}

/* Cross sections in cockpit palette order, from the glass down.
   Slots 12..14 follow the aircraft paint, including the WWI liveries. */
static int shade(char c)
{
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

static int screw(int x, int y)
{
    static const char *const head[] = {"01110", "16420", "14310", "02106", "00660"};
    return shade(head[y][x]);
}

/* A recessed fitting with a raised handle or a bank of cooling slots.
   The hinge pins and specular edge stay on the original pixel grid. */
static int fitting(int x, int y, bool handle)
{
    if (x == 0 || y == 0)
        return 1;
    if (x == 29 || y == 15)
        return 7;
    if (x == 1 || y == 1 || x == 28 || y == 14)
        return 0;
    if (x < 4 || x > 25)
        return y == 7 ? 6 : 3;
    if (!handle)
        return shade("23001423001423"[y - 1]);
    if (x < 7 || x > 22)
        return shade("22224565321012"[y - 1]);
    if (y < 4 || y > 11)
        return 1;
    if (x < 9 || x > 20)
        return 0;
    return shade("57965420"[y - 4]);
}

static int metal(int x, int y, int base)
{
    if (x >= 4 && x < 9 && y >= 4 && y < 9)
        return screw(x - 4, y - 4);
    if (x < 3)
        return shade("206"[x]);
    return base;
}

static int light(int d, int y)
{
    if (y < 4 && d + y <= 4)
        return shade("b864"[y]);
    if (y < 141)
        return -1;
    int t = y - 141;
    /* Round off the end of the deep dash pad into a slimmer door cap. */
    if (t < 16) {
        if (d < 8 && t < 16 - d)
            return shade("8432222223432211"[t]);
        return shade("7643334321001345"[t]);
    }
    int x = (d + 40) % 46;
    if (d < 6)
        return shade("001235"[d - 1 + (t > 39)]);
    if (x >= 10 && x < 40 && t >= 23 && t < 39)
        return fitting(x - 10, t - 23, true);
    if (t >= 43)
        return shade("3210123333333333"[t - 43]);
    return metal(x, t - 16, 5);
}

/* Knurled dial on a graduated black bezel. */
static int dial(int x, int y)
{
    int r = x * x + y * y;
    if (r > 100)
        return 3;
    if (r > 81)
        return x + y < 0 ? 7 : 1;
    if (r > 45)
        return y < 4 && (!x || !y || x == y || x == -y) ? 10 : 0;
    if (r > 25)
        return (x + y) & 1 ? 2 : 5;
    if (x == 0 && y <= 0)
        return 10;
    return x + y < -4 ? 6 : x + y > 3 ? 1 : 3;
}

static int jet(bool right, int d, int y)
{
    if (y < 134)
        return -1;
    int t = y - 134;
    if (t < 14)
        return shade("11222211000123"[t]);
    if (d < 4)
        return shade("320"[d - 1]);
    int x = (d - 4) % 48;
    if (t < 21)
        return shade("4558544"[t - 14]);
    if (x >= 10 && x < 40 && t >= 26 && t < 42) {
        if (right || d > 52)
            return fitting(x - 10, t - 26, false);
        /* Striped guard with a red release catch. */
        if (t < 29 || t >= 39)
            return (x + t) % 8 < 4 ? 9 : 0;
        if (x < 15 || x >= 35)
            return 1;
        return shade("000cdddde0"[t - 29]);
    }
    if (x >= 10 && x < 40 && (t == 24 || t == 43))
        return 2;
    if (t >= 48) {
        if (t < 55)
            return shade("3100254"[t - 48]);
        /* Ribbed trim below the avionics rack. */
        return shade("122432"[x % 6]);
    }
    return metal(x, t - 21, 4);
}

static int airliner(bool right, int d, int y)
{
    /* Overhead rail, then the two unequal windshield mullions. */
    if (y < 9) {
        static const char *const rail[] = {"33233", "35863", "36093", "34573", "44b44"};
        if (y < 5 && d % 35 < 30)
            return shade(rail[y][d % 5]);
        return shade("333345036"[y]);
    }
    if (right && d <= 5 && y < 102)
        return shade("33216"[d - 1]);
    if (!right && y >= 15 + d * 3 / 2 && y < 32 + d * 3 / 2 && y < 132)
        return shade("65433543333333456"[y - 15 - d * 3 / 2]);
    int t = y - (right ? 102 : 132);
    if (t < 0)
        return -1;
    if (right && t < 30) {
        if (t >= 17 && t < 29 && d % 48 >= 8 && d % 48 <= 39) {
            int u = d % 48 - 8;
            if (u == 0 || u == 31 || t == 17 || t == 28)
                return 3;
            return t == 19 || t == 26 ? 6 : u % 3 ? 1 : 3;
        }
        return shade("2229ab522200003a76666555666666"[t]);
    }
    t = y - 132;
    if (t < 17)
        return shade((right ? "66666655541023456" : "22223332200023456")[t]);
    int x = (d + 47) % 50;
    if (x >= 11 && x < 41 && t >= 25 && t < 41)
        return fitting(x - 11, t - 25, !right);
    if (t >= 48)
        return shade("43210012565444444444"[t - 48]);
    return metal(x, t - 17, 6);
}

static int biplane(int d, int y)
{
    /* The two rigging wires cross beyond the edge of the windshield. */
    int wire = y - 37 - d;
    int stay = y - 129 + d;
    if (wire >= 0 && wire < 2 && y < 125)
        return 6 - wire * 6;
    if (stay >= 0 && stay < 2)
        return 6 - stay * 6;
    if (y < 125)
        return -1;
    int t = y - 125;
    if (t < 12)
        return shade("cccdddddddee"[t]);
    if (t < 45) {
        /* Spun metal inspection cover in the painted fabric. */
        int x = d % 64 - 28, v = t - 26;
        int r = x * x + v * v;
        if (r < 16)
            return x == v ? 0 : 4;
        if (r <= 25)
            return v < 0 ? 7 : 1;
        if (r <= 100)
            return r > 80 ? (v < 0 ? 12 : 0) : 13;
        if (t == 28 || t == 29)
            return t == 28 ? 0 : 13;
        if (t == 15 && d % 5 < 3)
            return 13;
        return 14;
    }
    if (t < 61)
        return shade("05aa542222333332"[t - 45]);
    return metal(d % 39, t - 61, 3);
}

static int fighter(int d, int y)
{
    /* Curved canopy bow. Its outer edge steepens towards the sill. */
    if (y < 109) {
        int arc = y - 31 - d - d * d / 64;
        if (arc < 0 || arc >= 21)
            return -1;
        /* Place the rivets in screen space to keep their heads round. */
        int cx = 9 + d / 18 * 18;
        int cy = 40 + cx + cx * cx / 64;
        if (d >= cx - 2 && d <= cx + 2 && y >= cy - 2 && y <= cy + 2)
            return screw(d - cx + 2, y - cy + 2);
        return shade("9a5532232222222222100"[arc]);
    }
    int t = y - 109;
    if (t < 13)
        return shade("b952222222100"[t]);
    int x = (d + 46) % 50;
    if (t < 34) {
        if (t < 18)
            return (t + d) & 1;
        if (t == 21 && d % 5 < 3)
            return 3;
        return t == 33 ? 8 : 1;
    }
    if (t < 51)
        return shade("41133211000123455"[t - 34]);
    if (x >= 11 && x < 42 && t >= 55 && t < 86) {
        if (x == 11 || t == 55)
            return 6;
        if (x == 41 || t == 85)
            return 1;
        return dial(x - 26, t - 70);
    }
    return metal(x, t - 51, 4);
}

uint8_t cockpit_pixel(Cockpit panel, bool right, int d, int y)
{
    int ink;
    switch (panel) {
    case COCKPIT_LIGHT: ink = light(d, y); break;
    case COCKPIT_JET: ink = jet(right, d, y); break;
    case COCKPIT_AIRLINER: ink = airliner(right, d, y); break;
    case COCKPIT_BIPLANE: ink = biplane(d, y); break;
    case COCKPIT_FIGHTER: ink = fighter(d, y); break;
    default: return 0;
    }
    return ink < 0 ? 0 : 240 + ink;
}
