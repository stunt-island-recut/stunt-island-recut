# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""The custom shapes of PELICAN.json, see tools/model.py.

Every rider stands on the ground at y = 0 with z toward the front. One
turn of a rider's "param" is a turn of the cranks and two of the wheels.
"""

import math

from model import CHANNEL, CHANNEL_NEGATED, PARAM, Model, add

WHITE, GREY, BLACK = (0x2F, 16), (0x24, 14), (0x02, 7)
RED, BLUE, WOOD, SAND = (0x16, 7), (0x89, 6), (0x82, 5), (0x4C, 19)
BILL, POUCH, LEG = (0xC9, 2), (0xCA, 1), (0xC8, 2)
STEEL, GREEN = (0x28, 18), (0xC1, 6)

WHEEL = 1.1
REAR, FRONT, CRANK = (0, 1.1, -1.65), (0, 1.1, 1.75), (0, 0.95, -0.2)
SEAT, HEAD, FORK = (0, 2.7, -0.75), (0, 2.75, 1.2), (0, 2.25, 1.36)
BARS = (0, 3.1, 1.12)
POSES = 24


# --- bicycle -------------------------------------------------------------

def wheel(m, radius=WHEEL):
    m.ring((0, 0, 0), radius, radius - 0.12, 0.13, BLACK)
    m.ring((0, 0, 0), radius - 0.12, radius - 0.19, 0.08, STEEL)
    m.tube([(-0.12, 0, 0), (0.12, 0, 0)], 0.07, STEEL)
    ends = [2 * math.pi * k / 12 for k in range(12)]
    m.lines([((0.05 * (-1) ** k, 0, 0),
              (0, (radius - 0.15) * math.cos(a), (radius - 0.15) * math.sin(a)))
             for k, a in enumerate(ends)], 0x38)
    # A reflector makes the turning visible.
    m.disc((0.03, radius * 0.55, 0), (1, 0, 0), 0.12, 0xCA)


def rolling(m, center, radius=WHEEL):
    m.turned(center, [("x", PARAM)] * 2, lambda: wheel(m, radius))


def frame(m, color=RED):
    for a, b, r in ((CRANK, (0, 2.45, -0.67), 0.065), ((0, 2.4, -0.65), HEAD, 0.06),
                    (CRANK, FORK, 0.075), (FORK, add(HEAD, (0, 0.12, -0.04)), 0.08)):
        m.tube([a, b], r, color)
    for x in (-0.13, 0.13):
        m.tube([(x, 2.4, -0.65), add(REAR, (x, 0, 0))], 0.035, color)
        m.tube([add(CRANK, (x, 0, 0)), add(REAR, (x, 0, 0))], 0.04, color)
        m.tube([(x * 0.8, 2.25, 1.36), add(FRONT, (x, 0, 0))], 0.045, color)
    m.tube([(0, 2.4, -0.65), SEAT], 0.04, STEEL)
    m.tube([(0, 2.78, -1.1), (0, 2.8, -0.8), (0, 2.76, -0.35)],
           [(0.26, 0.07), (0.2, 0.08), (0.05, 0.05)], BLACK, 8)
    m.tube([HEAD, BARS], 0.04, STEEL)
    for s in (-1, 1):
        m.tube([BARS, (0.45 * s, 3.18, 1.12), (0.72 * s, 3.12, 0.95)], 0.04, STEEL)
        m.tube([(0.72 * s, 3.12, 0.95), (0.8 * s, 3.08, 0.66)], 0.06, BLACK)


def basket(m):
    """A wicker basket with the catch of the day."""
    z = 1.75
    for a, b in (((-.4, 2.5, z - .3), (.4, 2.5, z - .3)), ((-.4, 2.5, z + .3), (.4, 2.5, z + .3)),
                 ((-.4, 2.5, z - .3), (-.4, 2.5, z + .3)), ((.4, 2.5, z - .3), (.4, 2.5, z + .3))):
        top = [(p[0] * 1.2, 3.05, z + (p[2] - z) * 1.2) for p in (b, a)]
        m.sheet([a, b] + top, WOOD)
    m.sheet([(-.4, 2.5, z - .3), (.4, 2.5, z - .3), (.4, 2.5, z + .3), (-.4, 2.5, z + .3)], WOOD)
    for x, lean, color in ((-0.2, 0.2, BLUE), (0.15, -0.15, GREY)):
        m.tube([(x, 2.6, z), (x + lean * .6, 3.05, z), (x + lean, 3.3, z), (x + lean, 3.42, z)],
               [(.05, .1), (.07, .16), (.03, .06), (.02, .2)], color, 6, up=(0, 0, 1))


def crank_angle(i):
    return 2 * math.pi * i / POSES


def pedal_at(i, side):
    # The top of the crank moves forward as the word falls.
    a = -crank_angle(i) + (0 if side > 0 else math.pi)
    return (0.42 * side, CRANK[1] + 0.5 * math.cos(a), CRANK[2] + 0.5 * math.sin(a))


def cranks(m):
    def arms():
        for side in (-1, 1):
            m.tube([(0.2 * side, 0, 0), (0.24 * side, 0.5 * side, 0)], 0.045, STEEL)
    m.turned(CRANK, [("x", PARAM)], arms)
    for side in (-1, 1):
        def pedal(side=side):
            m.box((0, 0, 0), (0.32, 0.07, 0.26), BLACK)
            foot(m)
        m.carried(CRANK, (0.42 * side, 0.5 * side, 0), [("x", PARAM)], pedal)


def chainring(m):
    m.disc((0.16, CRANK[1], CRANK[2]), (1, 0, 0), 0.3, 0x30)
    m.disc((0.12, REAR[1], REAR[2]), (1, 0, 0), 0.13, 0x30)
    for sign in (-1, 1):
        m.tube([(0.16, CRANK[1] + 0.3 * sign, CRANK[2]), (0.13, REAR[1] + 0.13 * sign, REAR[2])],
               0.02, BLACK, 4)


# --- pelican -------------------------------------------------------------

def body(m):
    m.ellipsoid((0, 3.6, -0.45), (0, 0.55, 1), 1.3, 0.68, 0.72, WHITE, 12, 9)
    # Tail.
    m.tube([(0, 3.15, -1.35), (0, 2.95, -1.8), (0, 2.88, -2.15)],
           [(0.3, 0.16), (0.42, 0.08), (0.46, 0.02)], WHITE, 8)
    # An S-shaped neck.
    m.tube([(0, 3.95, 0.2), (0, 4.3, 0.6), (0, 4.7, 0.72), (0, 5.1, 0.58),
            (0, 5.45, 0.5), (0, 5.72, 0.62)],
           [0.5, 0.37, 0.27, 0.22, 0.21, 0.22], WHITE, 10)
    m.ellipsoid((0, 5.8, 0.75), (0, -0.12, 1), 0.42, 0.27, 0.29, WHITE, 10, 7)
    # The crest.
    m.tube([(0, 5.95, 0.5), (0, 5.95, 0.2), (0, 5.82, -0.02)],
           [(0.1, 0.1), (0.07, 0.07), (0.01, 0.02)], SAND, 6)
    # The bill: a flat upper half with a hook, and the pouch.
    m.tube([(0, 5.8, 1.02), (0, 5.62, 1.8), (0, 5.4, 2.65), (0, 5.36, 2.85), (0, 5.24, 2.88)],
           [(0.17, 0.11), (0.13, 0.06), (0.12, 0.05), (0.08, 0.05), (0.03, 0.03)], BILL, 8)
    m.tube([(0, 5.58, 0.92), (0, 5.36, 1.2), (0, 5.24, 1.6), (0, 5.27, 2.1), (0, 5.36, 2.7)],
           [(0.12, 0.12), (0.17, 0.26), (0.16, 0.28), (0.11, 0.16), (0.04, 0.03)], POUCH, 10)
    for s in (-1, 1):
        m.disc((0.272 * s, 5.86, 0.86), (1, 0, -0.35 * s), 0.13, 0xDA)
        m.disc((0.288 * s, 5.87, 0.875), (1, 0, -0.35 * s), 0.07, 0x00)


def legs(m, i):
    for side in (-1, 1):
        px, py, pz = pedal_at(i, side)
        ankle = (px, py + 0.16, pz - 0.05)
        hip = (0.36 * side, 2.95, -0.4)
        dy, dz = ankle[1] - hip[1], ankle[2] - hip[2]
        d = math.hypot(dy, dz)
        # Two equal bones, bent forward at the joint.
        length = 1.28
        bend = math.sqrt(max(length ** 2 - (d / 2) ** 2, 0))
        knee = ((px + hip[0]) / 2, hip[1] + dy / 2 + bend * dz / d,
                hip[2] + dz / 2 - bend * dy / d)
        m.tube([hip, knee], [0.17, 0.08], LEG, 5, caps=False)
        m.tube([knee, ankle], [0.08, 0.06], LEG, 5, caps=False)


def foot(m):
    """A webbed foot on top of a pedal at the origin."""
    toes = [(-0.25, 0.05, 0.42), (0, 0.05, 0.5), (0.25, 0.05, 0.42)]
    m.sheet([(-0.07, 0.05, -0.12)] + toes + [(0.07, 0.05, -0.12)], 0xC8)
    for a, b in zip(toes, toes[1:]):
        m.sheet([(0, 0.16, -0.1), a, b], 0xC9)


def arms(m):
    """Folded wings that reach for the handlebars."""
    for s in (-1, 1):
        m.tube([(0.5 * s, 4.0, -0.35), (0.72 * s, 3.85, 0.0), (0.8 * s, 3.5, 0.4),
                (0.8 * s, 3.2, 0.78)],
               [(0.12, 0.3), (0.13, 0.36), (0.1, 0.24), (0.08, 0.13)], WHITE, 8)
        for k in range(3):
            m.tube([(0.78 * s, 3.62 - 0.12 * k, 0.05 - 0.1 * k),
                    (0.83 * s, 3.3 - 0.1 * k, -0.35 - 0.22 * k)],
                   [(0.05, 0.12), (0.02, 0.05)], BLACK, 5)


def wing(m, s, selector):
    """A spread wing. The channel's angle swings both joints down from
    where they point almost straight up."""
    def slab(x0, x1, rise, c0, c1, color, drop=0.0):
        """A tapering slab from x0 to x1, z from front to back."""
        c, n = math.cos(rise), math.sin(rise)

        def at(x, z, h):
            return ((x * c - h * n) * s, x * n + h * c, z)
        corners = [at(x, z, h) for x, (z0, z1), t in ((x0, c0, 0.07), (x1, c1, 0.035))
                   for z, h in ((z0, -t), (z0, t), (z1, -t / 3 - drop), (z1, t / 3 - drop))]
        m.solid(corners, [(0, 1, 3, 2), (4, 5, 7, 6), (0, 1, 5, 4), (2, 3, 7, 6),
                          (0, 2, 6, 4), (1, 3, 7, 5)], color)

    rise = math.radians(55)
    joint = (2.1 * math.cos(rise) * s, 2.1 * math.sin(rise), 0)

    def outer():
        slab(-0.05, 1.7, rise, (0.42, -0.5), (0.2, -0.45), WHITE)
        for k in range(5):
            slab(1.55 - 0.32 * k, 3.0 - 0.36 * k, rise, (0.2 - 0.16 * k, 0.02 - 0.16 * k),
                 (-0.05 - 0.2 * k, -0.17 - 0.2 * k), BLACK)

    def inner():
        slab(0, 2.15, rise, (0.5, -0.55), (0.42, -0.5), WHITE)
        slab(0.1, 2.15, rise, (-0.5, -1.0), (-0.45, -0.95), BLACK, 0.03)
        m.turned(joint, [("z", selector)], outer)

    m.turned((0.45 * s, 4.05, -0.25), [("z", selector)], inner)


def rider(fly=False):
    m = Model(15)
    rolling(m, REAR)
    rolling(m, FRONT)
    frame(m)
    chainring(m)
    basket(m)
    body(m)
    if fly:
        wing(m, 1, CHANNEL)
        wing(m, -1, CHANNEL_NEGATED)
    else:
        arms(m)
    cranks(m)
    m.poses(POSES, lambda i: legs(m, i))
    return m.data()


# --- the other entries ---------------------------------------------------

def boxes():
    """Entry one: every part is a box, the wheels too. The bicycle climbs
    over the corners of its wheels, a quarter turn per turn of param."""
    m = Model(15)
    half = 0.85
    count = 16

    def pose(i):
        a = math.pi / 2 * i / count
        lift = half * (math.cos(a) + math.sin(a))

        def square(z):
            def at(x, r, q):
                b = -a + math.pi / 4 + q * math.pi / 2
                return (x, lift + r * math.sin(b), z - r * math.cos(b))
            w, r = 0.14, half * math.sqrt(2)
            corners = [at(x, r, q) for x in (-w, w) for q in range(4)]
            m.solid(corners, [(0, 1, 2, 3), (4, 5, 6, 7), (0, 1, 5, 4), (1, 2, 6, 5),
                              (2, 3, 7, 6), (3, 0, 4, 7)], BLACK)
        square(-1.7)
        square(1.7)
        y = lift
        m.box((0, y + 0.55, 0), (0.18, 0.18, 3.4), BLUE)
        m.box((0, y + 1.0, -0.6), (0.18, 0.9, 0.18), BLUE)
        m.box((0, y + 1.1, 1.3), (0.18, 1.2, 0.18), BLUE)
        m.box((0, y + 1.7, 1.3), (1.4, 0.16, 0.16), BLUE)
        m.box((0, y + 2.15, -0.5), (1.1, 1.3, 1.9), WHITE)
        m.box((0, y + 3.3, 0.2), (0.4, 1.4, 0.4), WHITE)
        m.box((0, y + 4.15, 0.35), (0.6, 0.6, 0.7), WHITE)
        m.box((0, y + 4.0, 1.5), (0.35, 0.35, 1.6), BILL)
        for s in (-1, 1):
            m.box((0.31 * s, y + 4.25, 0.45), (0.04, 0.16, 0.16), 0x00)
            m.box((0.3 * s, y + 1.1, -0.1), (0.14, 1.0, 0.14), LEG)
            m.box((0.3 * s, y + 0.6, 0.1), (0.3, 0.1, 0.5), LEG)
    m.poses(count, pose)
    return m.data()


def muddle(front=True):
    """Entry two: a fine pelican, the wrong way round, above a bicycle
    that has never been one."""
    m = Model(15)
    rolling(m, (0, 1.45, -1.7), 1.45)
    if front:
        rolling(m, (0, 0.7, 1.9), 0.7)
    for a, b in (((0, 1.45, -1.7), (0, 2.6, 0.3)), ((0, 2.6, 0.3), (0, 0.9, 0.2)),
                 ((0, 1.9, 1.0), (0, 0.7, 1.9)), ((0, 1.2, -0.5), (0, 3.2, -0.9)),
                 ((0, 3.0, 1.3), (0, 2.0, 0.6))):
        m.tube([a, b], 0.07, GREEN)
    m.tube([(-0.9, 2.9, 1.1), (0.3, 3.2, 1.4)], 0.05, STEEL)
    m.box((0.5, 0.9, 0.2), (0.3, 0.07, 0.26), BLACK)
    m.box((0.1, 1.9, -0.4), (0.3, 0.07, 0.26), BLACK)
    return m.data()


def bird():
    """The passenger of entry two, a separate object."""
    m = Model(15)
    body(m)
    arms(m)
    for s in (-1, 1):
        m.tube([(0.36 * s, 2.95, -0.4), (0.4 * s, 2.2, 0.0), (0.4 * s, 1.75, -0.3)],
               [0.17, 0.08, 0.06], LEG)
        m.sheet([(0.4 * s, 1.75, -0.35), (0.15 * s, 1.68, 0.15), (0.4 * s, 1.68, 0.22),
                 (0.65 * s, 1.68, 0.15)], 0xC9)
    return m.data()


def loose_wheel():
    m = Model(15)
    rolling(m, (0, 0.7, 0), 0.7)
    return m.data()


# --- the course ----------------------------------------------------------

GLYPHS = {
    "A": "01110 10001 10001 11111 10001 10001 10001",
    "B": "11110 10001 10001 11110 10001 10001 11110",
    "C": "01111 10000 10000 10000 10000 10000 01111",
    "E": "11111 10000 10000 11110 10000 10000 11111",
    "H": "10001 10001 10001 11111 10001 10001 10001",
    "I": "111 010 010 010 010 010 111",
    "L": "10000 10000 10000 10000 10000 10000 11111",
    "N": "10001 11001 11001 10101 10011 10011 10001",
    "P": "11110 10001 10001 11110 10000 10000 10000",
    "0": "01110 10001 10001 10001 10001 10001 01110",
    "1": "00100 01100 00100 00100 00100 00100 01110",
    "2": "01110 10001 00001 00110 01000 10000 11111",
    "3": "11110 00001 00001 01110 00001 00001 11110",
    "4": "10010 10010 10010 11111 00010 00010 00010",
}


def text(m, words, center, size, color, facing):
    """Block letters in the x/y plane, read by an eye on the facing side
    of z. The front view of +z has x to the left."""
    rows = [GLYPHS[c].split() for c in words]
    width = sum(len(r[0]) + 1 for r in rows) - 1
    x = -width / 2
    faces = []
    for glyph in rows:
        for j, row in enumerate(glyph):
            k = 0
            while k < len(row):
                if row[k] == "0":
                    k += 1
                    continue
                end = k
                while end < len(row) and row[end] == "1":
                    end += 1
                corners = [(x + k, 3.5 - j), (x + end, 3.5 - j),
                           (x + end, 2.5 - j), (x + k, 2.5 - j)]
                faces.append([add(center, (-facing * px * size, py * size, 0))
                              for px, py in corners])
                k = end
        x += len(glyph[0]) + 1
    # Runs of a row become a polygon each; a part holds 400 points.
    for i in range(0, len(faces), 60):
        m.faces(faces[i:i + 60], color)


def arch():
    m = Model(13)
    for s in (-1, 1):
        for y in range(8):
            m.box((17 * s, 1 + 2 * y, 0), (1.6, 2, 1.6), RED if y % 2 else WHITE)
    m.box((0, 18.5, 0), (36, 5, 1.2), BLUE)
    for facing in (-1, 1):
        text(m, "PELICANBENCH", (0, 18.5, 0.61 * facing), 0.47, 0x3F, facing)
    return m.data()


def ramp():
    """A kicker ramp, its low end at the origin."""
    m = Model(13)
    steps = 8
    curve = [(20 * k / steps, 7 * (k / steps) ** 1.7) for k in range(steps + 1)]
    for (z0, y0), (z1, y1) in zip(curve, curve[1:]):
        m.sheet([(-4, y0, z0), (4, y0, z0), (4, y1, z1), (-4, y1, z1)], SAND)
        for x in (-4, 4):
            m.sheet([(x, 0, z0), (x, y0, z0), (x, y1, z1), (x, 0, z1)], WOOD)
        for x in (-2, 0, 2):
            m.sheet([(x - 0.5, y0 + 0.05, z0 + 1.2), (x, (y0 + y1) / 2 + 0.05, z0 + 2.1),
                     (x + 0.5, y0 + 0.05, z0 + 1.2), (x, (y0 + y1) / 2 + 0.05, z0 + 1.7)], 0xD7)
    m.sheet([(-4, 0, 20), (4, 0, 20), (4, 7, 20), (-4, 7, 20)], WOOD)
    return m.data()


def table():
    m = Model(14)
    m.box((0, 2.9, 0), (11, 0.25, 3), WOOD)
    m.sheet([(-5.5, 0.3, 1.4), (5.5, 0.3, 1.4), (5.5, 2.8, 1.4), (-5.5, 2.8, 1.4)], BLUE)
    for x in (-5, 5):
        for z in (-1.2, 1.2):
            m.box((x, 1.4, z), (0.25, 2.8, 0.25), WOOD)
    return m.data()


def card(score):
    m = Model(15)
    m.box((0, 0.9, 0), (0.1, 1.8, 0.08), WOOD)
    m.box((0, 2.4, 0), (1.9, 1.7, 0.08), WHITE)
    text(m, score, (0, 2.4, 0.045), 0.19 if len(score) == 1 else 0.15,
         0xD7 if len(score) == 1 else 0xC2, 1)
    return m.data()


def models():
    shapes = {
        "Pelican": rider(), "Flying Pelican": rider(fly=True),
        "Boxes": boxes(), "Muddle": muddle(), "Muddle, no wheel": muddle(False),
        "Bird": bird(), "Wheel": loose_wheel(),
        "Arch": arch(), "Ramp": ramp(), "Table": table(),
    }
    for score in ("0", "1", "2", "3", "4", "10"):
        shapes[f"Card {score}"] = card(score)
    return shapes
