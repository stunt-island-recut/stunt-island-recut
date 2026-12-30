#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Build a Stunt Island .SET scene from a JSON description.

    make-set.py GAME_DIR SCENE.json -o OUTPUT.SET

GAME_DIR is the game directory. Shape names such as
"MILITARY:Battleship" are looked up in its RES/*.RES name tables.

The description:

    {
      "name": "Scene title",          up to 24 characters
      "time": "07:00",                time of day
      "weapon": "gun",                none, gun, missile or bomb
      "frame": {"origin": [WE, SN], "heading": DEG},
      "props": [ PROP, ... ],
      "events": [ {"at": SECONDS, "explode": [ID, ...]}, ... ]
    }

Without "frame", "at" positions are [WE, SN] in feet. With it, they
are [along, out]: feet to the right of the origin when facing
"heading", and feet behind the origin, so that a prop at [0, 1000]
with that heading drives into the origin.

A PROP:

    "role"       player, spotter, camera, or prop (the default)
    "id"         a name for references from other props and events
    "slot"       prop number 1..40; props without one take the
                 free slots from 9 upward
    "shape"      "LIBRARY:Member name" or a hex id such as "0x3e03"
    "at"         position, see above; "alt" is the altitude in feet
    "heading"    compass degrees (0 north, 90 east)
    "pitch"      degrees, nose up positive
    "roll"       degrees
    "turn"       degrees per second; a Free prop then flies a circle
    "speed"      mph for Face, Free and Seek props
    "method"     face, free, seek, spot, follow or attach
                 (default: free, or face for a moving prop)
    "watch"      id or prop number the camera looks at
    "target"     id or prop number of the Seek, Follow or Attach leader
    "distance"   feet behind the leader for Follow, Attach and Spot
    "offset"     [pitch, yaw] degrees of the Follow offset
    "stop_after" seconds; an event stops the prop then
    "stop_out"   with a frame: the "out" distance at which an event
                 stops the prop, which drives straight at its heading
    "explode_at" seconds; an event explodes the prop then
    "flags"      hex override of the flag word
    "count", "step"
                 repeat the prop COUNT times, moving each copy by
                 STEP ([along, out] or [WE, SN]); ids get a suffix
"""

import argparse
import json
import math
import struct
import sys
from pathlib import Path

FEET = 6553.6           # position units per foot
MPH = 12.02             # speed units per mph
DIST = 51.2             # distance units per foot
TICKS = 50              # event ticks per second

METHODS = {"face": 0, "free": 1, "seek": 2, "spot": 3, "follow": 4, "attach": 5}
WEAPONS = {"none": 0, "gun": 1, "missile": 2, "bomb": 3}

# Flag words as the shipped scenes store them (byte 2, byte 3).
FLAGS = {
    "player": 0x1F09,
    "spotter": 0x1B03,
    "camera": 0x1307,
    "still": 0x1309,
    "moving": 0x0B09,
    "aircraft": 0x1F09,
    "follow": 0x1B09,
}


def angle(degrees: float) -> int:
    return round(degrees * 65536 / 360) & 0xFFFF


def shape_table(game: Path) -> dict[str, int]:
    shapes = {}
    for path in sorted((game / "RES").glob("*.RES")):
        data = path.read_bytes()
        if data[:2] != b"RS":
            continue
        archive = data[2]
        name_at = struct.unpack_from("<I", data, 4)[0]
        first = struct.unpack_from("<I", data, 8)[0]
        count = (name_at - 8) // 4 - 1
        names = data[name_at:first].split(b"\0")
        if len(names) < 2:
            continue
        for index, name in enumerate(names[1:count + 1]):
            try:
                text = name.decode("ascii")
            except UnicodeError:
                break
            key = f"{path.stem}:{text}".lower()
            shapes.setdefault(key, (archive << 8) | (index + 2))
    return shapes


def time_of_day(text: str) -> int:
    hours, minutes = (int(part) for part in text.split(":"))
    fraction = ((hours * 60 + minutes) / 1440 - 0.5) % 1.0
    return round(fraction * 65536) & 0xFFFF


class Scene:
    def __init__(self, desc: dict, shapes: dict[str, int]):
        self.desc = desc
        self.shapes = shapes
        frame = desc.get("frame")
        if frame:
            self.origin = frame["origin"]
            h = math.radians(frame["heading"])
            # Forward is the frame heading; "out" points backwards.
            self.forward = (math.sin(h), math.cos(h))
            self.right = (math.cos(h), -math.sin(h))
        else:
            self.origin = None
        self.props = self.expand(desc["props"])
        self.assign_slots()

    def position(self, at: list[float]) -> tuple[float, float]:
        if self.origin is None:
            return at[0], at[1]
        along, out = at
        return (self.origin[0] + along * self.right[0] - out * self.forward[0],
                self.origin[1] + along * self.right[1] - out * self.forward[1])

    def expand(self, props: list[dict]) -> list[dict]:
        result = []
        for prop in props:
            count = prop.get("count", 1)
            step = prop.get("step", [0, 0])
            for index in range(count):
                copy = {k: v for k, v in prop.items() if k not in ("count", "step")}
                copy["at"] = [prop["at"][0] + step[0] * index,
                              prop["at"][1] + step[1] * index]
                if count > 1 and "id" in prop:
                    copy["id"] = f"{prop['id']}{index + 1}"
                if count > 1 and "slot" in prop:
                    copy["slot"] = prop["slot"] + index
                result.append(copy)
        return result

    def assign_slots(self) -> None:
        used = {p["slot"] for p in self.props if "slot" in p}
        for prop in self.props:
            role = prop.get("role")
            if role == "player":
                prop["slot"] = 1
            elif role == "spotter":
                prop["slot"] = 2
        free = (n for n in range(9, 41) if n not in used)
        for prop in self.props:
            if "slot" not in prop:
                try:
                    prop["slot"] = next(free)
                except StopIteration:
                    sys.exit("make-set: more than 40 props")
        slots = [p["slot"] for p in self.props]
        if len(set(slots)) != len(slots):
            sys.exit("make-set: two props share a slot")
        self.ids = {p["id"]: p["slot"] for p in self.props if "id" in p}

    def ref(self, value) -> int:
        """Return the zero-based object number of an id or prop number."""
        if isinstance(value, int):
            return value - 1
        if value not in self.ids:
            sys.exit(f"make-set: unknown prop id {value!r}")
        return self.ids[value] - 1

    def shape(self, name) -> int:
        if name is None:
            return 0
        if isinstance(name, int):
            return name
        if name.lower().startswith("0x"):
            return int(name, 16)
        key = name.lower()
        if key not in self.shapes:
            sys.exit(f"make-set: unknown shape {name!r}")
        return self.shapes[key]

    def record(self, prop: dict) -> bytearray:
        role = prop.get("role", "prop")
        we, sn = self.position(prop["at"])
        speed = prop.get("speed", 0)
        method_name = prop.get("method")
        if method_name is None:
            method_name = {"player": "face", "spotter": "spot",
                           "camera": "free"}.get(role, "face" if speed else "free")
        method = METHODS[method_name]
        heading = angle(-prop.get("heading", 0))
        pitch = angle(prop.get("pitch", 0))
        shape = self.shape(prop.get("shape"))

        if "flags" in prop:
            flags = int(prop["flags"], 16)
        elif role in ("player", "spotter", "camera"):
            flags = FLAGS[role]
        elif method_name in ("follow", "seek", "attach"):
            flags = FLAGS["follow"]
        elif shape >> 8 == 0x7F:
            flags = FLAGS["aircraft"]
        else:
            flags = FLAGS["moving" if speed else "still"]

        r = bytearray(64)
        struct.pack_into("<HHH", r, 0, prop["slot"] - 1, flags, shape)
        struct.pack_into("<iii", r, 6, round((we - 100000) * FEET),
                         round(-prop.get("alt", 0) * FEET),
                         round((sn - 100000) * FEET))
        struct.pack_into("<HHH", r, 18, angle(prop.get("roll", 0)), pitch, heading)
        watch = prop.get("watch")
        struct.pack_into("<H", r, 26, 0xFFFF if watch is None else self.ref(watch))
        target = prop.get("target")
        struct.pack_into("<H", r, 28, 0 if target is None else self.ref(target))
        if method_name in ("follow", "attach", "spot"):
            value = round(prop.get("distance", 40) * DIST)
        else:
            value = round(speed * MPH)
        struct.pack_into("<H", r, 30, min(value, 0xFFFF))
        struct.pack_into("<H", r, 32, 0x2000)
        if method_name in ("follow", "attach"):
            off_pitch, off_yaw = prop.get("offset", [0, 0])
            struct.pack_into("<HH", r, 40, angle(off_pitch), angle(-off_yaw))
        else:
            struct.pack_into("<HH", r, 40, pitch, heading)
        if "turn" in prop:
            rate = round(-prop["turn"] * 65536 / 360 / TICKS) & 0xFFFF
            struct.pack_into("<H", r, 38, rate)     # yaw anim
            struct.pack_into("<H", r, 46, rate)     # heading yaw anim
        struct.pack_into("<H", r, 48, method)
        return r

    def events(self) -> list[bytes]:
        actions: dict[int, list[tuple[int, int]]] = {}
        for prop in self.props:
            if "stop_out" in prop:
                # Driving at the frame heading lowers "out" by the
                # forward part of the speed.
                turn = math.radians(prop.get("heading", 0) - self.desc["frame"]["heading"])
                feet_per_s = prop["speed"] * 5280 / 3600 * math.cos(turn)
                seconds = (prop["at"][1] - prop["stop_out"]) / feet_per_s
                if seconds <= 0:
                    raise SystemExit(f"{prop.get('id', prop['shape'])}: drives away from stop_out")
                prop["stop_after"] = seconds
            for key, kind in (("stop_after", 10), ("explode_at", 12)):
                if key in prop:
                    tick = round(prop[key] * TICKS)
                    actions.setdefault(tick, []).append((kind, prop["slot"] - 1))
        for event in self.desc.get("events", []):
            tick = round(event["at"] * TICKS)
            for obj in event.get("explode", []):
                actions.setdefault(tick, []).append((12, self.ref(obj)))
            for obj in event.get("stop", []):
                actions.setdefault(tick, []).append((10, self.ref(obj)))
        slots = []
        for tick in sorted(actions):
            todo = actions[tick]
            for start in range(0, len(todo), 8):
                slot = bytearray(67)
                struct.pack_into("<BHBB", slot, 0, 3, tick, 0, 0)
                for n, (kind, obj) in enumerate(todo[start:start + 8]):
                    struct.pack_into("<BBBi", slot, 11 + 7 * n, kind, obj, 0, 0)
                slots.append(bytes(slot))
        if len(slots) > 64:
            sys.exit("make-set: more than 64 events")
        return slots

    def build(self) -> bytes:
        desc = self.desc
        header = bytearray(0x54)
        name = desc["name"].encode("ascii")[:24]
        header[0:len(name)] = name
        header[0x27] = 2
        header[0x2E:0x30] = struct.pack("<H", time_of_day(desc.get("time", "12:00")))
        header[0x30] = 6
        header[0x31] = 2
        header[0x32] = WEAPONS[desc.get("weapon", "none")]
        header[0x33] = 99
        header[0x52] = 8
        events = self.events()
        header[0x53] = len(events)

        records = [self.record(p) for p in sorted(self.props, key=lambda p: p["slot"])]
        if not records or records[0][0] != 0 or records[1][0] != 1:
            sys.exit("make-set: the scene needs a player and a spotter")
        spotter = records[1]
        # The spotter plane's view fields as the demo sets store them.
        struct.pack_into("<HH", spotter, 40, 0xF60B, 0x8000)
        struct.pack_into("<H", spotter, 20, 0xC000)
        # Bytes 62-63 repeat the following record's flag word.
        for current, following in zip(records, records[1:]):
            current[62:64] = following[2:4]
        return bytes(header) + b"".join(events) + b"".join(records)

    def listing(self) -> str:
        lines = []
        for prop in sorted(self.props, key=lambda p: p["slot"]):
            we, sn = self.position(prop["at"])
            lines.append(f"#{prop['slot']:<2} {prop.get('id', ''):<12} "
                         f"{prop.get('shape') or prop.get('role', ''):<34} "
                         f"WE {we:8.0f} SN {sn:8.0f} alt {prop.get('alt', 0):6.1f}")
        return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("game", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True,
                        help="the .SET file to write")
    parser.add_argument("--list", action="store_true", help="print the props")
    args = parser.parse_args()
    scene = Scene(json.loads(args.scene.read_text()), shape_table(args.game))
    args.output.write_bytes(scene.build())
    if args.list:
        print(scene.listing())


if __name__ == "__main__":
    main()
