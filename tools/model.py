# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Assemble 3D models in Stunt Island's bytecode, for custom films.

A model script (see films/pelican-models.py) builds Model objects and
returns their bytes. make-film.py stores them in the film's .ALL pack.
The bytecode is described in docs/formats/res.txt.

Coordinates are feet: x to the right, y up, and z toward the nose. The
header's scale shift limits a model to 10 * 32767 / 2^shift feet from
its origin: 10 ft at shift 15, 20 ft at 14, 40 ft at 13.

A COLOR is a palette index for an unlit polygon, or a pair (BASE,
STEPS) for one that the sun lights: BASE is the shaded end of a ramp
and STEPS, at most 31, how far up the ramp full sunlight reaches.
"""

import math
import struct

# Runtime words a model can read while it is drawn.
PARAM = 0x16            # the object's own "param" track
CHANNEL = 0x18          # the film's "gear" track
CHANNEL_NEGATED = 0x1a

# Opcodes. The file stores a word as opcode * 9.
TRANSLATE_PUSH, TRANSLATE_POP, TRANSLATE = 14, 15, 16
POINTS, PROJECT, LINE_START, LINE_COLOR, LINE_TO = 13, 17, 18, 20, 21
POLYGON, DISC, COLOR, FLAT, NORMALS, SMOOTH = 27, 30, 33, 36, 38, 40
RETURN = 45
MATRIX_PUSH, MATRIX_POP = 54, 55
BRANCH_LE, BRANCH_GE = 84, 85
ROTATE = {"y": 53, "x": 82, "z": 83}


def add(a, b):
    return tuple(p + q for p, q in zip(a, b))


def sub(a, b):
    return tuple(p - q for p, q in zip(a, b))


def mul(a, s):
    return tuple(p * s for p in a)


def dot(a, b):
    return sum(p * q for p, q in zip(a, b))


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def unit(a):
    length = math.sqrt(dot(a, a))
    return mul(a, 1 / length) if length > 1e-9 else (0.0, 1.0, 0.0)


def face_normal(points):
    """Newell's normal of a polygon, which tolerates repeated corners."""
    n = (0.0, 0.0, 0.0)
    for a, b in zip(points, points[1:] + points[:1]):
        n = add(n, cross(a, b))
    return unit(n)


class Model:
    def __init__(self, shift: int = 15):
        self.shift = shift
        self.code = bytearray()
        self.reach = 0.0

    # --- bytecode -----------------------------------------------------

    def op(self, opcode: int, *words: int) -> None:
        self.code += struct.pack("<H", opcode * 9)
        for word in words:
            self.code += struct.pack("<H", word & 0xFFFF)

    def coordinate(self, feet: float) -> int:
        value = round(feet * 2 ** self.shift / 10)
        if not -32768 <= value <= 32767:
            raise ValueError(f"{feet:.2f} ft is out of reach at shift {self.shift}")
        return value

    def points(self, points) -> dict:
        """Load points into slots from 0 up and return their slot words."""
        slots = {}
        for p in points:
            key = tuple(self.coordinate(v) for v in (p[0], -p[1], p[2]))
            slots.setdefault(key, 12 * len(slots))
            self.reach = max(self.reach, math.sqrt(dot(p, p)))
        if len(slots) > 400:
            raise ValueError("more than 400 points in one part")
        self.op(POINTS, len(slots), 0)
        for key in slots:
            self.code += struct.pack("<hhh", *key)
        # The original draws from the screen positions this stores in the
        # slots. Without it, polygons take those of the previous model.
        self.op(PROJECT, len(slots), 0)
        return {p: slots[tuple(self.coordinate(v) for v in (p[0], -p[1], p[2]))]
                for p in points}

    def normals(self, normals) -> dict:
        offsets = {}
        for n in normals:
            offsets.setdefault(n, 2 * len(offsets))
        self.op(NORMALS, 0, len(offsets))
        for x, y, z in offsets:
            self.code += struct.pack("<hhh", *(round(v * 32767) for v in (x, -y, z)))
        return offsets

    def data(self) -> bytes:
        size = min(round(self.reach * 2 ** self.shift / 10), 32767)
        head = struct.pack("<HHHBBH", 0x0C, size, 0, self.shift, 0, 0)
        data = head + bytes(self.code) + struct.pack("<H", RETURN * 9)
        if len(data) > 0xFFF0:
            raise ValueError(f"{len(data)} bytes do not fit a 64 KiB segment")
        return data

    # --- geometry -----------------------------------------------------

    def faces(self, faces, color, normals=None) -> None:
        """Polygons, each a list of corners in clockwise order seen from
        the front. normals holds a normal per corner to shade smoothly."""
        faces = [[tuple(p) for p in face] for face in faces]
        slots = self.points([p for face in faces for p in face])
        if isinstance(color, int):
            self.op(COLOR, color)
            for face in faces:
                self.op(POLYGON, len(face), *(slots[p] for p in face))
            return
        base, steps = color
        # Full sun adds 31 to the base, so a shorter ramp needs shorter
        # normals.
        scale = steps / 31
        if normals:
            normals = [[mul(n, scale) for n in face] for face in normals]
            table = self.normals([n for face in normals for n in face])
            for face, ns in zip(faces, normals):
                self.op(SMOOTH, len(face), *(slots[p] for p in face),
                        base << 8 | len(face), *(table[n] for n in ns))
            return
        flat = [mul(face_normal(face), scale) for face in faces]
        table = self.normals(flat)
        for face, n in zip(faces, flat):
            self.op(FLAT, table[n], base)
            self.op(POLYGON, len(face), *(slots[p] for p in face))

    def sheet(self, face, color) -> None:
        """A polygon seen from both sides."""
        self.faces([face, face[::-1]], color)

    def box(self, center, size, color) -> None:
        x, y, z = (s / 2 for s in size)
        corner = [add(center, (sx * x, sy * y, sz * z))
                  for sx in (-1, 1) for sy in (-1, 1) for sz in (-1, 1)]
        self.solid(corner, [(0, 1, 3, 2), (4, 5, 7, 6), (0, 1, 5, 4),
                            (2, 3, 7, 6), (0, 2, 6, 4), (1, 3, 7, 5)], color)

    def solid(self, corners, faces, color) -> None:
        """A convex solid. The order of each face's corners is fixed up."""
        middle = mul([sum(c) for c in zip(*corners)], 1 / len(corners))
        out = []
        for face in faces:
            points = [corners[i] for i in face]
            if dot(face_normal(points), sub(points[0], middle)) < 0:
                points.reverse()
            out.append(points)
        self.faces(out, color)

    def tube(self, path, radii, color, sides=6, up=(0, 1, 0), caps=True) -> None:
        """A smooth skin around a path. radii holds a radius per point,
        or a pair (across, up) for a flattened section."""
        path = [tuple(map(float, p)) for p in path]
        if isinstance(radii, (int, float)):
            radii = [radii] * len(path)
        rings, normals = [], []
        for i, center in enumerate(path):
            along = unit(sub(path[min(i + 1, len(path) - 1)], path[max(i - 1, 0)]))
            side = cross(up, along)
            if dot(side, side) < 1e-6:
                side = cross((0, 0, 1), along)
            side = unit(side)
            # Keep the frame from flipping where the path passes up.
            if i and dot(side, last) < 0:
                side = mul(side, -1)
            last = side
            top = cross(along, side)
            across, high = radii[i] if isinstance(radii[i], tuple) else (radii[i],) * 2
            # How fast the skin narrows here tilts its normals.
            before, after = (radii[j] if isinstance(radii[j], tuple) else (radii[j],) * 2
                             for j in (max(i - 1, 0), min(i + 1, len(path) - 1)))
            span = math.sqrt(sum(v * v for v in sub(path[min(i + 1, len(path) - 1)],
                                                    path[max(i - 1, 0)]))) or 1
            slope = (sum(before) - sum(after)) / 2 / span
            ring, ns = [], []
            for k in range(sides):
                a = 2 * math.pi * (k + 0.5) / sides
                c, s = math.cos(a), math.sin(a)
                ring.append(add(center, add(mul(side, across * c), mul(top, high * s))))
                n = add(mul(side, c * high), mul(top, s * across))
                ns.append(unit(add(unit(n), mul(along, slope))))
            rings.append(ring)
            normals.append(ns)
        faces, shade = [], []
        for i in range(len(path) - 1):
            for k in range(sides):
                m = (k + 1) % sides
                faces.append([rings[i][k], rings[i][m], rings[i + 1][m], rings[i + 1][k]])
                shade.append([normals[i][k], normals[i][m], normals[i + 1][m],
                              normals[i + 1][k]])
        if caps and sides <= 15:
            for ring, order, i, j in ((rings[0], -1, 0, 1), (rings[-1], 1, -1, -2)):
                n = unit(sub(path[i], path[j]))
                faces.append(ring[::order])
                shade.append([n] * sides)
        self.faces(faces, color, shade)

    def ellipsoid(self, center, axis, length, width, height, color,
                  sides=10, rings=7) -> None:
        """An egg whose long axis points along axis; sizes are radii."""
        axis = unit(axis)
        path, radii = [], []
        for i in range(rings):
            a = math.pi * (0.04 + 0.92 * i / (rings - 1))
            path.append(add(center, mul(axis, -length * math.cos(a))))
            radii.append((width * math.sin(a), height * math.sin(a)))
        self.tube(path, radii, color, sides)

    def ring(self, center, outer, inner, width, color, sides=20) -> None:
        """A tire around the x axis."""
        def at(k, r, x):
            a = 2 * math.pi * k / sides
            return add(center, (x, r * math.cos(a), r * math.sin(a)))
        w = width / 2
        for r0, x0, r1, x1 in ((outer, -w, outer, w), (inner, w, inner, -w),
                               (outer, w, inner, w), (inner, -w, outer, -w)):
            self.faces([[at(k, r0, x0), at(k, r1, x1), at(k + 1, r1, x1), at(k + 1, r0, x0)]
                        for k in range(sides)], color)

    def disc(self, center, axis, radius, color) -> None:
        """A flat round disc, seen from both sides."""
        axis = unit(axis)
        side = cross(axis, (0, 1, 0) if abs(axis[1]) < 0.9 else (1, 0, 0))
        side = unit(side)
        top = cross(axis, side)
        self.sheet([add(center, add(mul(side, radius * math.cos(math.pi * k / 6)),
                                    mul(top, radius * math.sin(math.pi * k / 6))))
                    for k in range(12)], color)

    def lines(self, segments, color: int) -> None:
        segments = [(tuple(a), tuple(b)) for a, b in segments]
        slots = self.points([p for segment in segments for p in segment])
        self.op(LINE_COLOR, color)
        for a, b in segments:
            self.op(LINE_START, slots[a])
            self.op(LINE_TO, slots[b])

    # --- animation ----------------------------------------------------

    def turned(self, pivot, rotations, draw) -> None:
        """Run draw() with the origin at pivot, turned around it by each
        (AXIS, SELECTOR) of rotations. Positive turns about x carry the
        top backward, and about z carry the right side down."""
        self.op(TRANSLATE_PUSH)
        self.op(TRANSLATE, self.points([tuple(pivot)])[tuple(pivot)])
        self.op(MATRIX_PUSH)
        for axis, selector in rotations:
            self.op(ROTATE[axis], selector)
        draw()
        self.op(MATRIX_POP)
        self.op(TRANSLATE_POP)

    def carried(self, pivot, arm, rotations, draw) -> None:
        """Run draw() with the origin at the end of an arm that turns
        around pivot, without turning what it draws, like a pedal."""
        self.op(TRANSLATE_PUSH)
        self.op(TRANSLATE, self.points([tuple(pivot)])[tuple(pivot)])
        self.op(MATRIX_PUSH)
        for axis, selector in rotations:
            self.op(ROTATE[axis], selector)
        self.op(TRANSLATE, self.points([tuple(arm)])[tuple(arm)])
        self.op(MATRIX_POP)
        draw()
        self.op(TRANSLATE_POP)

    def poses(self, count: int, draw, selector: int = PARAM) -> None:
        """Draw only draw(i), where i is the selector's fraction of a
        full turn in count steps."""
        for i in range(count):
            # Two tests skip the pose while the word is outside its range.
            low, high = (-(-k * 65536 // count) for k in (i, i + 1))
            skips = []
            for opcode, needed, limit in ((BRANCH_LE, i > 0, low - 1),
                                          (BRANCH_GE, i + 1 < count, high)):
                if needed:
                    self.op(opcode, selector, limit, 0)
                    skips.append(len(self.code) - 2)
            draw(i)
            for at in skips:
                self.patch(at)

    def patch(self, at: int) -> None:
        distance = len(self.code) - at
        if distance > 32767:
            raise ValueError("a branch reaches too far")
        struct.pack_into("<h", self.code, at, distance)
