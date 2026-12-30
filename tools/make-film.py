#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a Stunt Island .FLM film from a JSON description.

    make-film.py GAME_DIR FILM.json -o OUTPUT.FLM

GAME_DIR is the game directory. The model bounds come from
`stunt-film --list-models`: stunt-film from PATH, the one given with
--film-player, or else `nix run` of this flake's film-player. Shape names such as "ACTORS:Person #1"
and sound names such as "SNDFX2:Machine Gun #1" are looked up in the
name tables of its RES files. The film format is in
docs/formats/film.txt.

A film with "models" also gets a pack, OUTPUT.ALL, which holds just
its own shapes. stunt-film reads the pack beside the film and takes all
other shapes from the game. The original PLAYONE.EXE needs every
resource in the pack and garbles its screen without them; make-pack.py
builds such a pack.

Times are seconds. Positions are [x, y, alt]: feet east and north of
"origin" ([WE, SN] island feet) and feet above sea level. The
altitude is that of the model's lowest point: the models are built
around their center, so the film lifts each one by the depth of its
bounding box below the origin at the current roll and pitch. Headings are
compass degrees (0 north, 90 east), pitch is degrees nose up, and roll
is degrees right wing down.

The description:

    {
      "title": "Window title",       the first title card's top line
      "origin": [WE, SN],
      "north": DEG,                  y points to this compass heading,
                                     and headings count from it
      "time": "15:30",               time of day
      "models": "SCRIPT.py",         custom shapes, next to this file
      "length": SECONDS,             the film ends here
      "step": 0.16,                  seconds between pose packets
      "steps": [[T, STEP], ...],     a different step from T on
      "fade": [[T, LEVEL], ...],     brightness 0..1, interpolated
      "propeller": [ID, ...],        objects whose propellers turn
      "gear": [[T, DEG], ...],       the landing gear angle, which custom
                                     shapes can use for any part, or
                                     {"low", "high", "period"} to swing
      "objects": { ID: OBJECT, ... },
      "cuts": [[T, CAMERA_ID], ...],
      "titles": [[T, TOP, BOTTOM], [T, null], ...],
      "sounds": [[T, "BANK:Name", {"channel": 1, "volume": 15,
                                   "loop": false}], ...],
      "explosions": [EXPLOSION, ...],
      "bursts": [BURST, ...],
      "trails": [TRAIL, ...]
    }

An OBJECT:

    "shape"      "LIBRARY:Member name", a hex id, or [[T, SHAPE], ...]
                 to change it; a null shape hides the object
                 CUSTOM:NAME is a shape of the "models" script
    "param"      turns of the shape's own animation, as keys or as
                 {"travel": FEET} for a turn per so many feet moved;
                 negative feet turn the other way
    "slot"       film slot; cameras get 2..7, others 8 and up
    "camera"     true for a camera; it is never drawn
    "shadow"     true to cast a shadow (planes in flight)
    "ground"     false to place the model's origin, not its lowest
                 point, at the altitude
    "show"       [[T0, T1], ...] when the object exists; T1 may be null
    "at"         [x, y, alt] for an object that does not move
    "path"       [[T, x, y, alt], ...] keys of a smooth path; the
                 object waits at a key that repeats the position
    "relative"   ID: "path" and "at" are offsets from that object,
                 [right, forward, up] along its heading
    "heading", "pitch", "roll"
                 a number, [[T, DEG], ...] keys, or "path" to follow
                 the direction of motion (heading and pitch)
    "bank"       factor for the roll of a coordinated turn
    "look"       a camera aims at this object ID or [x, y, alt], or
                 [[T, TARGET], ...] with "blend" seconds between them
    "aim"        [x, y, alt] added to the look target
    "zoom"       a camera's zoom, 1 is the flight default, or keys

An EXPLOSION is {"t", "at" or "object" (+ "offset"), "shape",
"duration"}; its shape plays its frames once. A BURST of gunfire is
{"from", "t0", "t1", "every", "target", "spread", "speed", "impact",
"impact_life", "impact_frames"}: tracers leave the object's nose and
fly to points around the target, where a small explosion marks the
hit. "impact_frames" is the fraction of that explosion's animation to
play; its first frames are a small flash. A TRAIL drops smoke columns
behind an object: {"from", "t0", "t1", "every", "life", "offset",
"shape", "pitch"}.
"""

import argparse
import importlib.util
import json
import math
import random
import re
import shutil
import subprocess
import struct
import sys
from pathlib import Path

FEET = 6553.6
TICKS = 50
SNAPSHOT = 0x80
CAMERA_ZOOM = 0x2000
# An archive id that neither the game nor the known fan films use.
CUSTOM_BANK = 0x50

spec = importlib.util.spec_from_file_location(
    "make_set", Path(__file__).with_name("make-set.py"))
make_set = importlib.util.module_from_spec(spec)
spec.loader.exec_module(make_set)


def fail(message: str) -> None:
    sys.exit(f"make-film: {message}")


def custom_models(path: Path) -> dict[str, bytes]:
    """The shapes of a model script: its models() returns bytes by name."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    script_spec = importlib.util.spec_from_file_location("film_models", path)
    script = importlib.util.module_from_spec(script_spec)
    script_spec.loader.exec_module(script)
    models = script.models()
    if len(models) > 254:
        fail("more than 254 custom models")
    return models


def pack_bytes(members: dict[int, bytes]) -> bytes:
    """A MAKEONE pack, see docs/formats/all.txt."""
    keys = sorted(members)
    offsets = [6 + 6 * len(keys)]
    for key in keys:
        offsets.append(offsets[-1] + len(members[key]))
    return (struct.pack(f"<H{len(keys)}H{len(offsets)}I", len(keys), *keys, *offsets)
            + b"".join(members[key] for key in keys))


def model_bounds(game: Path, film_player: str | None) -> dict[int, tuple]:
    """Each shape's bounding box: (x0, x1), (y0, y1), (z0, z1) in feet,
    x right, y up, and z toward the nose, from stunt-film --list-models."""
    if film_player:
        command = [film_player]
    elif shutil.which("stunt-film"):
        command = ["stunt-film"]
    else:
        flake = Path(__file__).resolve().parent.parent
        command = ["nix", "run", f"{flake}#film-player", "--"]
    try:
        result = subprocess.run(command + ["--list-models", str(game)],
                                capture_output=True, text=True, check=True)
    except (OSError, subprocess.CalledProcessError) as error:
        fail(f"cannot list the model bounds with {' '.join(command)}: {error}")
    number = r"(-?[0-9.]+)\.\.(-?[0-9.]+)"
    pattern = re.compile(rf"^([0-9a-f]{{4}}) .* x {number}  y {number}  z {number} ")
    bounds = {}
    for line in result.stdout.splitlines():
        match = pattern.match(line)
        if match:
            v = [float(g) for g in match.groups()[1:]]
            bounds[int(match.group(1), 16)] = ((v[0], v[1]), (v[2], v[3]), (v[4], v[5]))
    if not bounds:
        fail(f"{' '.join(command)} --list-models printed no model bounds")
    return bounds


def film_limits(data: bytes) -> list[str]:
    """What in a .FLM exceeds the fixed buffers of PLAYONE.EXE and STUNT.EXE.
    Neither checks them. See "Limits of the original" in film.txt."""
    flags: dict[int, int] = {}
    slots, wide, title, packet = 0, set(), 0, 0
    at = 6
    while at < len(data) and not data[at] & 0x80:
        start = at
        at += 1
        while (op := data[at]) != 0xFF:
            at += 1
            if op < 0x40:
                slots = max(slots, op + 1)
                flags[op] = f = data[at]
                at += 1
                if f & 1:
                    at += 2 * bool(f & 2) + 12 * (not f & 8) + 6 * (not f & 16)
            elif op < 0x80:
                f = flags.get(op & 0x3F, 0)
                at += 12 * bool(f & 8) + 6 * bool(f & 16) + 2 * bool(f & 32)
                if f & 0x38 == 0x38:
                    wide.add(op & 0x3F)
            elif op < 0x90 or 0xA0 <= op < 0xB0:
                at += 2
            elif op == 0x99:
                end = data.index(0, data.index(0, at) + 1) + 1
                title = max(title, end - at)
                at = end
            elif op == 0x9B:
                at += 1
            elif op == 0x9C:
                at += 3
            elif op > 0x98:
                raise ValueError(f"unknown film command {op:#04x} at {at - 1:#x}")
        at += 3
        packet = max(packet, at - start)
    limits = []
    if slots > 40:
        limits.append(f"it uses {slots} slots of at most 40")
    if wide:
        limits.append("the keyframes of slots " + ", ".join(map(str, sorted(wide)))
                      + " hold a position, angles and a param, but only two of these fit")
    if title > 64:
        limits.append(f"a title takes {title} bytes of at most 64")
    if packet > 2048:
        limits.append(f"a packet takes {packet} bytes of at most 2048")
    return limits


def warn_limits(film: Path, data: bytes) -> None:
    for limit in film_limits(data):
        print(f"{film}: warning: PLAYONE.EXE and STUNT.EXE will corrupt their memory "
              f"or hang: {limit}", file=sys.stderr)


def tick(seconds: float) -> int:
    return round(seconds * TICKS)


def sound_table(game: Path) -> dict[str, int]:
    sounds = {}
    for path in sorted((game / "RES").iterdir()):
        if path.suffix.upper() not in (".SMP", ".XMM"):
            continue
        data = path.read_bytes()
        if data[:2] != b"RS":
            continue
        archive = data[2]
        name_at = struct.unpack_from("<I", data, 4)[0]
        first = struct.unpack_from("<I", data, 8)[0]
        names = data[name_at:first].split(b"\0")
        for index, name in enumerate(names):
            if name:
                key = f"{path.stem}:{name.decode('latin-1')}".lower()
                sounds.setdefault(key, (archive << 8) | (index + 1))
    return sounds


def angle_word(degrees: float) -> int:
    return round(degrees * 65536 / 360) & 0xFFFF


def wrap(degrees: float) -> float:
    return (degrees + 180) % 360 - 180


# --- tracks ------------------------------------------------------------

class Keys:
    """Scalar keys, linear between keys, held outside them."""

    def __init__(self, value, angular=False):
        if isinstance(value, (int, float)):
            self.keys = [(0.0, float(value))]
        else:
            self.keys = [(float(t), float(v)) for t, v in value]
        self.angular = angular

    def __call__(self, t: float) -> float:
        keys = self.keys
        if t <= keys[0][0]:
            return keys[0][1]
        for (t0, v0), (t1, v1) in zip(keys, keys[1:]):
            if t <= t1:
                f = (t - t0) / (t1 - t0) if t1 > t0 else 1.0
                d = wrap(v1 - v0) if self.angular else v1 - v0
                return v0 + d * f
        return keys[-1][1]


class Path3:
    """A cubic Hermite path through [t, x, y, alt] keys. Catmull-Rom
    tangents, one-sided at the ends, and zero next to a key that
    repeats, so that the object waits there."""

    def __init__(self, keys):
        self.keys = [(float(k[0]), tuple(float(v) for v in k[1:4])) for k in keys]
        for (a, _), (b, _) in zip(self.keys, self.keys[1:]):
            if b <= a:
                fail(f"path keys must increase in time ({a} then {b})")
        n = len(self.keys)
        self.tangents = []
        for i in range(n):
            (t0, p0) = self.keys[max(i - 1, 0)]
            (t1, p1) = self.keys[i]
            (t2, p2) = self.keys[min(i + 1, n - 1)]
            if n == 1 or (i > 0 and p0 == p1) or (i < n - 1 and p1 == p2):
                self.tangents.append((0.0, 0.0, 0.0))
                continue
            self.tangents.append(tuple((c - a) / (t2 - t0) for a, c in zip(p0, p2)))

    def __call__(self, t: float) -> tuple[float, float, float]:
        keys = self.keys
        if t <= keys[0][0]:
            return keys[0][1]
        if t >= keys[-1][0]:
            return keys[-1][1]
        for i in range(len(keys) - 1):
            t0, p0 = keys[i]
            t1, p1 = keys[i + 1]
            if t <= t1:
                h = t1 - t0
                s = (t - t0) / h
                h00 = 2 * s**3 - 3 * s**2 + 1
                h10 = s**3 - 2 * s**2 + s
                h01 = -2 * s**3 + 3 * s**2
                h11 = s**3 - s**2
                m0, m1 = self.tangents[i], self.tangents[i + 1]
                return tuple(h00 * a + h10 * h * ma + h01 * b + h11 * h * mb
                             for a, b, ma, mb in zip(p0, p1, m0, m1))
        return keys[-1][1]


class Object:
    def __init__(self, film, name: str, desc: dict):
        self.film = film
        self.name = name
        self.desc = desc
        self.camera = desc.get("camera", False)
        self.shadow = desc.get("shadow", False)
        self.ground = desc.get("ground", True) and not self.camera
        self.slot = desc.get("slot")
        shape = desc.get("shape")
        if self.camera:
            self.shapes = [(0.0, 0)]
        elif isinstance(shape, list):
            self.shapes = [(float(t), film.shape(s)) for t, s in shape]
        else:
            self.shapes = [(0.0, film.shape(shape))]
        show = desc.get("show", [[0, None]])
        self.show = [(float(a), float(b) if b is not None else film.length + 1)
                     for a, b in show]
        if "path" in desc:
            self.path = Path3(desc["path"])
        else:
            at = desc.get("at", [0, 0, 0])
            self.path = Path3([[0] + list(at)])
        self.relative = desc.get("relative")
        self.heading = self.angle_track("heading")
        self.pitch = self.angle_track("pitch")
        self.roll = self.angle_track("roll")
        self.bank = desc.get("bank", 0)
        look = desc.get("look")
        if look is None:
            self.look = None
        elif isinstance(look, list) and look and isinstance(look[0], list) \
                and len(look[0]) == 2:
            self.look = [(float(t), target) for t, target in look]
        else:
            self.look = [(0.0, look)]
        self.blend = desc.get("blend", 1.0)
        self.aim = desc.get("aim", [0, 0, 0])
        self.zoom = Keys(desc.get("zoom", 1))
        param = desc.get("param")
        self.travel = param["travel"] if isinstance(param, dict) else None
        self.param = Keys(param) if param is not None and self.travel is None else None
        self._distance = [0.0]
        self._heading_cache = {}

    def angle_track(self, key: str):
        value = self.desc.get(key, 0)
        if value == "path":
            return "path"
        return Keys(value, angular=True)

    def shape_at(self, t: float) -> int:
        shape = 0
        for start, value in self.shapes:
            if t >= start:
                shape = value
        return shape

    def visible(self, t: float) -> bool:
        return any(a <= t < b for a, b in self.show)

    def moves(self) -> bool:
        if self.camera or self.relative or len(self.path.keys) > 1:
            return True
        for track in (self.heading, self.pitch, self.roll):
            if track == "path" or len(track.keys) > 1:
                return True
        return False

    def raw_position(self, t: float):
        return self.path(t)

    def position(self, t: float):
        x, y, alt = self.raw_position(t)
        if not self.relative:
            return (x, y, alt)
        leader = self.film.objects[self.relative]
        lx, ly, lalt = leader.position(t)
        h = math.radians(leader.heading_at(t))
        right = (math.cos(h), -math.sin(h))
        forward = (math.sin(h), math.cos(h))
        return (lx + x * right[0] + y * forward[0],
                ly + x * right[1] + y * forward[1],
                lalt + alt)

    def velocity(self, t: float, dt: float = 0.1):
        a = self.position(t - dt)
        b = self.position(t + dt)
        return tuple((q - p) / (2 * dt) for p, q in zip(a, b))

    def turns(self, t: float) -> float:
        """Turns of the shape's own animation since the film's start."""
        if self.param:
            return self.param(t)
        # Add up the distance once per tick.
        while len(self._distance) <= t * TICKS + 1:
            i = len(self._distance)
            self._distance.append(self._distance[-1] + math.dist(
                self.position((i - 1) / TICKS), self.position(i / TICKS)))
        i = int(t * TICKS)
        a, b = self._distance[i:i + 2]
        return (a + (b - a) * (t * TICKS - i)) / self.travel

    def animated(self) -> bool:
        return self.param is not None or self.travel is not None

    def heading_at(self, t: float) -> float:
        if self.heading != "path":
            return self.heading(t)
        key = round(t * TICKS)
        if key in self._heading_cache:
            return self._heading_cache[key]
        # Follow the direction of travel; hold it while stopped.
        value = None
        probe = t
        for _ in range(400):
            vx, vy, _ = self.velocity(probe)
            if math.hypot(vx, vy) > 0.5:
                value = math.degrees(math.atan2(vx, vy))
                break
            probe -= 0.25
            if probe < 0:
                break
        if value is None:
            probe = t
            for _ in range(400):
                probe += 0.25
                vx, vy, _ = self.velocity(probe)
                if math.hypot(vx, vy) > 0.5:
                    value = math.degrees(math.atan2(vx, vy))
                    break
        if value is None:
            value = 0.0
        self._heading_cache[key] = value
        return value

    def pitch_at(self, t: float) -> float:
        if self.pitch != "path":
            return self.pitch(t)
        vx, vy, valt = self.velocity(t)
        speed = math.hypot(vx, vy)
        if speed < 0.5:
            return 0.0
        return math.degrees(math.atan2(valt, speed))

    def roll_at(self, t: float) -> float:
        roll = self.roll(t)
        if self.bank:
            # Coordinated turn: tan(roll) = v * turn rate / g.
            h0 = self.heading_at(t - 0.2)
            h1 = self.heading_at(t + 0.2)
            rate = math.radians(wrap(h1 - h0)) / 0.4
            vx, vy, _ = self.velocity(t)
            speed = math.hypot(vx, vy)
            roll += self.bank * math.degrees(math.atan2(speed * rate, 32.2))
        return roll

    def target_point(self, target, t: float):
        if isinstance(target, str):
            return self.film.objects[target].position(t)
        return tuple(float(v) for v in target)

    def angles(self, t: float):
        """Roll, pitch, and compass heading in degrees."""
        if self.camera and self.look:
            current = 0
            for i, (start, _) in enumerate(self.look):
                if t >= start:
                    current = i
            point = self.target_point(self.look[current][1], t)
            start = self.look[current][0]
            if current > 0 and t < start + self.blend:
                f = (t - start) / self.blend
                f = f * f * (3 - 2 * f)
                before = self.target_point(self.look[current - 1][1], t)
                point = tuple(a + (b - a) * f for a, b in zip(before, point))
            point = tuple(p + a for p, a in zip(point, self.aim))
            ex, ey, ealt = self.position(t)
            dx, dy, dalt = (point[0] - ex, point[1] - ey, point[2] - ealt)
            heading = math.degrees(math.atan2(dx, dy))
            pitch = math.degrees(math.atan2(dalt, math.hypot(dx, dy)))
            return (self.roll(t), pitch, heading)
        return (self.roll_at(t), self.pitch_at(t), self.heading_at(t))


# --- transient effects ---------------------------------------------------

def effect(film, name, shape, show, **desc):
    obj = Object(film, name, dict(desc, shape=shape, show=[show], ground=False))
    film.objects[name] = obj
    return obj


class Film:
    def __init__(self, desc: dict, shapes: dict[str, int], sounds: dict[str, int],
                 bounds: dict[int, tuple]):
        self.desc = desc
        self.bounds = bounds
        self.shape_names = shapes
        self.sound_names = sounds
        self.origin = desc.get("origin", [100000, 100000])
        self.north = float(desc.get("north", 0))
        self.length = float(desc["length"])
        self.objects: dict[str, Object] = {}
        self.params: dict[str, list] = {}
        self._steady: dict[str, bool] = {}
        for name, obj in desc["objects"].items():
            self.objects[name] = Object(self, name, obj)
        self.add_effects()
        self.assign_slots()

    def shape(self, name) -> int:
        if name is None:
            return 0
        if isinstance(name, int):
            return name
        if name.lower().startswith("0x"):
            return int(name, 16)
        key = name.lower()
        if key not in self.shape_names:
            fail(f"unknown shape {name!r}")
        return self.shape_names[key]

    def sound(self, name) -> int:
        if isinstance(name, int):
            return name
        if name.lower().startswith("0x"):
            return int(name, 16)
        key = name.lower()
        if key not in self.sound_names:
            fail(f"unknown sound {name!r}")
        return self.sound_names[key]

    def point(self, spec, t: float):
        if isinstance(spec, dict):
            obj = self.objects[spec["object"]]
            x, y, alt = obj.position(t)
            ox, oy, oalt = spec.get("offset", [0, 0, 0])
            return (x + ox, y + oy, alt + oalt)
        if isinstance(spec, str):
            return self.objects[spec].position(t)
        return tuple(float(v) for v in spec)

    def add_effects(self) -> None:
        count = 0
        for n, ex in enumerate(self.desc.get("explosions", [])):
            t = float(ex["t"])
            spec = ex.get("at", {"object": ex.get("object"), "offset": ex.get("offset", [0, 0, 0])})
            at = self.point(spec, t)
            duration = float(ex.get("duration", 0.7))
            name = f"_explosion{n}"
            effect(self, name, ex.get("shape", "0x0107"), [t, t + duration], at=list(at))
            self.params[name] = [t, duration]
            count += 1
        rng = random.Random(1959)
        for b, burst in enumerate(self.desc.get("bursts", [])):
            source = self.objects[burst["from"]]
            t = float(burst["t0"])
            n = 0
            while t < float(burst["t1"]):
                x, y, alt = source.position(t)
                roll, pitch, heading = source.angles(t)
                h, p = math.radians(heading), math.radians(pitch)
                nose = 12
                start = (x + math.sin(h) * math.cos(p) * nose,
                         y + math.cos(h) * math.cos(p) * nose,
                         alt + math.sin(p) * nose)
                tx, ty, talt = self.point(burst["target"], t)
                spread = burst.get("spread", 15)
                end = (tx + rng.uniform(-spread, spread),
                       ty + rng.uniform(-spread, spread), talt)
                dist = math.dist(start, end)
                flight = max(dist / burst.get("speed", 1200), 0.1)
                dx, dy, dalt = (e - s for s, e in zip(start, end))
                th = math.degrees(math.atan2(dx, dy))
                tp = math.degrees(math.atan2(dalt, math.hypot(dx, dy)))
                effect(self, f"_tracer{b}_{n}", "0x0101", [t, t + flight], shadow=True,
                       path=[[t] + list(start), [t + flight] + list(end)],
                       heading=th, pitch=tp)
                impact = burst.get("impact", "0x0105")
                if impact:
                    name = f"_impact{b}_{n}"
                    life = burst.get("impact_life", 0.5)
                    effect(self, name, impact, [t + flight, t + flight + life], at=list(end))
                    self.params[name] = [t + flight, life,
                                         burst.get("impact_frames", 1.0)]
                t += float(burst.get("every", 0.12))
                n += 1
        for b, trail in enumerate(self.desc.get("trails", [])):
            source = self.objects[trail["from"]]
            t = float(trail["t0"])
            n = 0
            while t < float(trail["t1"]):
                x, y, alt = source.position(t)
                heading = source.heading_at(t)
                ox, oy, oalt = trail.get("offset", [0, 0, 0])
                h = math.radians(heading)
                at = [x + ox * math.cos(h) + oy * math.sin(h),
                      y - ox * math.sin(h) + oy * math.cos(h),
                      max(alt + oalt, trail.get("floor", 0))]
                effect(self, f"_trail{b}_{n}", trail.get("shape", "PRODTOOL:Smoke"),
                       [t, t + float(trail.get("life", 3))], at=at,
                       heading=heading, pitch=trail.get("pitch", 90))
                t += float(trail.get("every", 0.3))
                n += 1

    def assign_slots(self) -> None:
        def span(obj):
            return (min(a for a, _ in obj.show), max(b for _, b in obj.show))

        fixed = {}
        for obj in self.objects.values():
            if obj.slot is not None:
                if obj.slot in fixed:
                    fail(f"slot {obj.slot} given twice")
                fixed[obj.slot] = obj
        # Cameras take slots 2..7. Two cameras share a slot when they
        # are not on screen at the same time.
        live = self.live = self.camera_live()
        cams = [o for o in self.objects.values() if o.camera and o.slot is None]
        cams.sort(key=lambda o: live.get(o.name, [(1e9, 1e9)])[0][0])
        used = {s: [] for s in range(2, 8) if s not in fixed}
        for cam in cams:
            ranges = live.get(cam.name)
            if not ranges:
                fail(f"camera {cam.name} is never cut to")
            for slot, taken in used.items():
                # A gap is needed: the outgoing camera and the incoming
                # one are both keyed in the packet of the cut.
                if all(b < a0 or b0 < a for a, b in ranges for a0, b0 in taken):
                    taken.extend(ranges)
                    cam.slot = slot
                    break
            else:
                fail("more than six cameras on screen at once")
        others = [o for o in self.objects.values() if not o.camera and o.slot is None]
        others.sort(key=lambda o: span(o)[0])
        ends: dict[int, float] = {}
        for obj in others:
            start, end = span(obj)
            slot = 8
            while slot in fixed or (slot in ends and ends[slot] >= start):
                slot += 1
            if slot > 0x3F:
                fail("more than 64 slots")
            ends[slot] = end + 1 / TICKS
            obj.slot = slot
        self.count = 1 + max(o.slot for o in self.objects.values())
        self.slots: dict[int, list[Object]] = {}
        for obj in self.objects.values():
            self.slots.setdefault(obj.slot, []).append(obj)

    def camera_live(self) -> dict[str, list]:
        cuts = [(float(t), c) for t, c in self.desc["cuts"]]
        live = {}
        for (t, cam), nxt in zip(cuts, cuts[1:] + [(self.length, None)]):
            live.setdefault(cam, []).append((t, nxt[0]))
        return live

    # --- packets --------------------------------------------------------

    def step_at(self, t: float) -> float:
        step = float(self.desc.get("step", 0.16))
        for start, value in self.desc.get("steps", []):
            if t >= start:
                step = float(value)
        return step

    def owner(self, slot: int, t: float):
        cams = [o for o in self.slots.get(slot, []) if o.camera]
        if cams:
            # The camera that was cut to last owns the slot.
            best, start = cams[0], -1.0
            for cam in cams:
                for a, _ in self.live[cam.name]:
                    if start < a <= t:
                        best, start = cam, a
            return best
        for obj in self.slots.get(slot, []):
            if obj.visible(t) and (obj.camera or obj.shape_at(t)):
                return obj
        return None

    def flags(self, obj: Object | None, t: float) -> int:
        if obj is None:
            return 0x00
        if obj.camera:
            return 0x19
        flags = 0x03
        if obj.shadow:
            flags |= 0x04
        if obj.moves():
            flags |= 0x18
        if obj.name in self.params or obj.animated():
            flags |= 0x20
            # All three parts overflow the game's keyframe, see film_limits.
            if flags & 0x18 == 0x18 and self.steady(obj):
                flags &= ~0x10
        return flags

    def steady(self, obj: Object) -> bool:
        """Whether the object never turns while it is visible."""
        if obj.name not in self._steady:
            ticks = [t for t in range(tick(self.length) + 1) if obj.visible(t / TICKS)]
            self._steady[obj.name] = len(
                {self.angle_bytes(obj, t / TICKS) for t in ticks}) <= 1
        return self._steady[obj.name]

    def definition(self, slot: int, t: float) -> bytes:
        obj = self.owner(slot, t)
        flags = self.flags(obj, t)
        if obj is None:
            # Shape 0 hides the slot. The game also skips a definition
            # without bits 0 and 1, but stunt-film still draws a mesh
            # shape defined that way, as shipped films define cameras.
            return bytes([slot, 0x1B, 0, 0])
        out = bytearray([slot, flags])
        if obj.camera:
            return bytes(out)
        out += struct.pack("<H", obj.shape_at(t))
        if not flags & 0x08:
            out += self.position_bytes(obj, t)
        if not flags & 0x10:
            out += self.angle_bytes(obj, t)
        return bytes(out)

    def state(self, t: float):
        """The discrete state at tick time t: definitions per slot."""
        return {slot: self.definition(slot, t) for slot in range(self.count)}

    def lift(self, obj: Object, t: float) -> float:
        """How far the origin sits above the model's lowest point."""
        box = self.bounds.get(obj.shape_at(t)) if obj.ground else None
        if not box:
            return 0.0
        roll, pitch, _ = obj.angles(t)
        r, p = math.radians(roll), math.radians(pitch)
        lowest = min(
            # Roll lowers +x, the right wing; pitch raises +z, the nose.
            (y * math.cos(r) - x * math.sin(r)) * math.cos(p) + z * math.sin(p)
            for x in box[0] for y in box[1] for z in box[2])
        return -lowest

    def position_bytes(self, obj: Object, t: float) -> bytes:
        x, y, alt = obj.position(t)
        alt += self.lift(obj, t)
        n = math.radians(self.north)
        we = self.origin[0] + x * math.cos(n) + y * math.sin(n)
        sn = self.origin[1] - x * math.sin(n) + y * math.cos(n)
        return struct.pack("<iii", round((we - 100000) * FEET),
                           round(-alt * FEET), round((sn - 100000) * FEET))

    def angle_bytes(self, obj: Object, t: float) -> bytes:
        roll, pitch, heading = obj.angles(t)
        return struct.pack("<HHH", angle_word(roll), angle_word(pitch),
                           angle_word(-heading - self.north))

    def param(self, obj: Object, t: float, before: bool = False) -> int:
        """The extra keyframe word. before gives the value just before a
        turn completes at t."""
        if obj.animated():
            if before and self.turned(obj, t):
                return 0xFFFF if obj.turns(t) > obj.turns(t - 1 / TICKS) else 0
            return int(obj.turns(t) % 1 * 65536) & 0xFFFF
        start, duration, *frames = self.params[obj.name]
        f = min(max((t - start) / duration, 0.0), 0.999) * (frames[0] if frames else 1.0)
        return int(f * 65536) & 0xFFFF

    @staticmethod
    def turned(obj: Object | None, t: float) -> bool:
        """Whether the object's animation completes a turn in the tick up
        to t. Players interpolate the word without wrapping it, so such a
        tick needs a key at the end of the turn and one at its start."""
        return (obj is not None and obj.animated() and t >= 1 / TICKS
                and math.floor(obj.turns(t)) != math.floor(obj.turns(t - 1 / TICKS)))

    def keyframe(self, slot: int, t: float, before: bool = False) -> bytes | None:
        obj = self.owner(slot, t)
        if obj is None:
            return None
        flags = self.flags(obj, t)
        if not flags & 0x38:
            return None
        if obj.camera and not any(a <= t <= b for a, b in self.live[obj.name]):
            return None
        out = bytearray([0x40 | slot])
        if flags & 0x08:
            out += self.position_bytes(obj, t)
        if flags & 0x10:
            out += self.angle_bytes(obj, t)
        if flags & 0x20:
            out += struct.pack("<H", self.param(obj, t, before))
        return bytes(out)

    def camera_at(self, t: float) -> str:
        current = None
        for start, cam in self.desc["cuts"]:
            if t >= float(start):
                current = cam
        return current

    def title_at(self, t: float):
        current = None
        for entry in self.desc.get("titles", []):
            if t >= float(entry[0]):
                current = entry[1:] if entry[1] is not None else None
        return current

    def title_bytes(self, title) -> bytes:
        if title is None:
            return b"\x98"
        top = title[0].encode("ascii")
        bottom = (title[1] if len(title) > 1 and title[1] else "").encode("ascii")
        return b"\x99" + top + b"\0" + bottom + b"\0"

    def zoom_word(self, camera: str, t: float) -> int:
        return min(round(self.objects[camera].zoom(t) * CAMERA_ZOOM), 0xFFFF)

    def channels(self, t: float) -> dict[int, int]:
        values = {}
        camera = self.camera_at(t)
        values[self.objects[camera].slot] = self.zoom_word(camera, t)
        if self.desc.get("propeller"):
            values[10] = round(t * TICKS * 24) & 0xFFFF
        gear = self.desc.get("gear")
        if isinstance(gear, dict):
            swing = 0.5 - 0.5 * math.cos(2 * math.pi * t / gear["period"])
            values[12] = angle_word(gear["low"] + (gear["high"] - gear["low"]) * swing)
        elif gear:
            values[12] = angle_word(Keys(gear)(t))
        fade = Keys(self.desc.get("fade", [[0, 1]]))
        values[14] = min(round(fade(t) * 0x8000), 0xFFFF)
        values[15] = 0x8000
        values[13] = make_set.time_of_day(self.desc.get("time", "12:00"))
        return values

    def build(self) -> bytes:
        end = tick(self.length)
        times = set()
        t = 0
        while t < end:
            times.add(t)
            t += max(1, min(tick(self.step_at(t / TICKS)), 0x7F))
        times.add(end)
        events = {}
        for start, _ in self.desc["cuts"]:
            events.setdefault(tick(start), []).append("cut")
        for entry in self.desc.get("titles", []):
            events.setdefault(tick(entry[0]), []).append("title")
        for entry in self.desc.get("sounds", []):
            events.setdefault(tick(entry[0]), []).append("sound")
        for obj in self.objects.values():
            for a, b in obj.show:
                for edge in (a, b):
                    if edge <= self.length:
                        events.setdefault(tick(edge), []).append("def")
            if isinstance(obj.shapes, list):
                for start, _ in obj.shapes:
                    events.setdefault(tick(start), []).append("def")
            if obj.animated():
                for t in range(1, end + 1):
                    if obj.visible(t / TICKS) and self.turned(obj, t / TICKS):
                        events.setdefault(t, []).append("turn")
        times |= {t for t in events if 0 <= t <= end}
        times = sorted(times)
        # The step routine reads dt as a byte; split long gaps.
        filled = [times[0]]
        for t in times[1:]:
            while t - filled[-1] > 0x7F:
                filled.append(filled[-1] + 0x7F)
            filled.append(t)
        times = filled

        out = bytearray(b"FILM\0\0")
        previous_state = None
        previous_cam = None
        previous_camera = None
        previous_title = None
        all_keys = []
        all_channels = []
        for t in times:
            keys = {}
            for slot in range(self.count):
                key = self.keyframe(slot, t / TICKS)
                if key is not None:
                    keys[slot] = key
            all_keys.append(keys)
            all_channels.append(self.channels(t / TICKS))
        # The game keeps each slot's last two keyframes and moves the slot
        # from one to the other during every packet, also one that omits the
        # slot. So omit a slot only when both hold its pose. A channel holds
        # its last value by itself.
        recent: dict[int, list] = {}

        def pose_bytes(pose: dict, forced=()) -> bytes:
            cmds = bytearray()
            for key, value in sorted(pose.items()):
                last_two = recent.get(key, [None, None])
                held = last_two[1:] if key >= SNAPSHOT else last_two
                if key in forced or any(old != value for old in held):
                    cmds += value
                    recent[key] = [last_two[1], value]
            return bytes(cmds)

        def redefine(slots) -> None:
            for s in slots:
                recent.pop(0x40 | s, None)

        last = 0
        for i, t in enumerate(times):
            seconds = t / TICKS
            state = self.state(seconds)
            camera = self.camera_at(seconds)
            cam = self.objects[camera].slot
            title = self.title_at(seconds)
            sounds = [s for s in self.desc.get("sounds", []) if tick(s[0]) == t]
            keys = all_keys[i]
            channels = all_channels[i]

            changed = [s for s in range(self.count)
                       if previous_state is None or state[s] != previous_state[s]]
            # A player may interpolate a slot between the packets that
            # name it, so a pose that holds is keyed where the hold
            # starts and where it ends. Newly defined slots need a key
            # in the same packet.
            before = all_keys[i - 1] if i > 0 else {}
            after = all_keys[i + 1] if i + 1 < len(times) else {}
            moved = [s for s in keys if s in changed
                     or keys[s] != before.get(s) or keys[s] != after.get(s)]
            before = all_channels[i - 1] if i > 0 else {}
            after = all_channels[i + 1] if i + 1 < len(times) else {}
            # Commands by their first byte: channels and slot keyframes.
            dials = {SNAPSHOT | c: struct.pack("<BH", SNAPSHOT | c, v)
                     for c, v in channels.items()}
            forced = {SNAPSHOT | c for c, v in channels.items()
                      if v != before.get(c) or v != after.get(c)}
            forced |= {0x40 | s for s in moved}
            pose = dials | {0x40 | s: key for s, key in keys.items()}

            if previous_state is None:
                cmds = bytearray()
                cmds += self.title_bytes(title) if title else b""
                cmds += bytes([0x90 + cam, 0x9B, self.count])
                for slot in range(self.count):
                    cmds += state[slot]
                cmds += pose_bytes(pose)
                cmds += self.sound_bytes(sounds)
                self.packet(out, 0, cmds)
            else:
                wrapped = [s for s in keys if s not in changed
                           and self.turned(self.owner(s, seconds), seconds)]
                discrete = wrapped or changed or cam != previous_cam or title != previous_title
                if discrete:
                    # The pose at this tick with the state before it,
                    # then the new state at the same tick, so that the
                    # film also plays backwards.
                    cmds = bytearray()
                    if cam != previous_cam:
                        cmds.append(0x90 + previous_cam)
                    old_pose = dict(dials)
                    # A zoom runs on until the cut. This replaces the new
                    # camera's zoom if both cameras share the slot.
                    dial = SNAPSHOT | previous_cam
                    old_pose[dial] = struct.pack(
                        "<BH", dial, self.zoom_word(previous_camera, seconds))
                    redefine(changed)
                    for s in changed:
                        cmds += previous_state[s]
                        # Key the old pose only with the flags it was
                        # defined with, as they select the payload.
                        before_t = seconds - 0.5 / TICKS
                        old = self.keyframe(s, before_t)
                        if old is not None and previous_state[s][1] == \
                                self.flags(self.owner(s, before_t), before_t):
                            old_pose[0x40 | s] = old
                    for s in keys:
                        if s not in changed:
                            old_pose[0x40 | s] = self.keyframe(s, seconds, before=True)
                    cmds += pose_bytes(old_pose, forced)
                    self.packet(out, t - last, cmds)
                    cmds = bytearray()
                    if title != previous_title:
                        cmds += self.title_bytes(title)
                    if cam != previous_cam:
                        cmds.append(0x90 + cam)
                    redefine(changed)
                    for s in changed:
                        cmds += state[s]
                    cmds += self.sound_bytes(sounds)
                    cmds += pose_bytes(pose, {0x40 | s for s in changed + wrapped})
                    self.packet(out, 0, cmds)
                else:
                    cmds = bytearray(pose_bytes(pose, forced))
                    cmds += self.sound_bytes(sounds)
                    self.packet(out, t - last, cmds)
            previous_state = state
            previous_cam = cam
            previous_camera = camera
            previous_title = title
            last = t
        out.append(0xFF)
        return bytes(out)

    def sound_bytes(self, sounds) -> bytes:
        out = bytearray()
        for entry in sounds:
            options = entry[2] if len(entry) > 2 else {}
            flags = options.get("volume", 15) & 0x0F
            if options.get("channel", 1) == 2:
                flags |= 0x10
            if options.get("loop"):
                flags |= 0x80
            out += struct.pack("<BBH", 0x9C, flags, self.sound(entry[1]))
        return bytes(out)

    @staticmethod
    def packet(out: bytearray, dt: int, cmds: bytes) -> None:
        if not 0 <= dt <= 0x7F:
            fail(f"packet gap {dt} out of range")
        start = len(out)
        out.append(dt)
        out += cmds
        out.append(0xFF)
        out += struct.pack("<H", len(out) + 2 - start)

    def listing(self) -> str:
        lines = []
        for obj in sorted(self.objects.values(), key=lambda o: (o.slot, o.show[0][0])):
            if obj.name.startswith("_"):
                continue
            x, y, alt = obj.position(obj.show[0][0])
            lines.append(f"slot {obj.slot:2}  {obj.name:<12} "
                         f"{'camera' if obj.camera else hex(obj.shape_at(obj.show[0][0]))}"
                         f"  WE {self.origin[0] + x:8.0f} SN {self.origin[1] + y:8.0f}")
        effects = sum(1 for o in self.objects.values() if o.name.startswith("_"))
        lines.append(f"{effects} effect objects, {self.count} slots")
        return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("game", type=Path)
    parser.add_argument("film", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True,
                        help="the .FLM file to write")
    parser.add_argument("--list", action="store_true", help="print the objects and slots")
    parser.add_argument("--film-player", metavar="PROGRAM",
                        help="the stunt-film that lists the model bounds")
    args = parser.parse_args()
    desc = json.loads(args.film.read_text())
    shapes = make_set.shape_table(args.game)
    members = {}
    if "models" in desc:
        models = custom_models(args.film.parent / desc["models"])
        for index, (name, data) in enumerate(models.items()):
            key = CUSTOM_BANK << 8 | (index + 2)
            shapes[f"custom:{name}".lower()] = key
            members[key] = data
    film = Film(desc, shapes, sound_table(args.game),
                model_bounds(args.game, args.film_player))
    data = film.build()
    args.output.write_bytes(data)
    warn_limits(args.output, data)
    if members:
        args.output.with_suffix(".ALL").write_bytes(pack_bytes(members))
        print(f"make-film: warning: {args.output.with_suffix('.ALL')} holds only the custom "
              "shapes. PLAYONE.EXE needs a complete pack, see make-pack.py.", file=sys.stderr)
    if args.list:
        print(film.listing())
        print(f"{len(data)} bytes, {tick(film.length)} ticks")


if __name__ == "__main__":
    main()
