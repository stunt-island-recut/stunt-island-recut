#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Print the event scripts of a Stunt Island .SET scene file.

The output follows the wording of the game's own TYPESET.EXE. Props are
printed as #N (the prop number shown in the set designer) because their
names live in the shape resources, not in the .SET file. See docs/MISSIONS.md
for the file layout.
"""

import argparse
import struct
from pathlib import Path

HEADER_SIZE = 0x54
EVENT_SIZE = 67
PROP_SIZE = 64
TICKS = 50  # times are stored in 1/50 s

FINISH = ["success", "general failure", "too high", "too low",
          "off to the right", "off to the left", "too far away", "too close",
          "too early", "too late", "missed mark", "hospital", "crash OK"]
WEAPONS = ["None", "Gun", "Missile", "Bomb"]
METHODS = ["Face", "Free", "Seek", "Spot", "Follow", "Attach"]
ATTRIBUTES = ["shape", "WE position", "altitude", "SN position", "roll",
              "pitch", "yaw", "roll anim", "pitch anim", "yaw anim",
              "heading pitch", "heading yaw", "heading pitch anim",
              "heading yaw anim", "speed", "acceleration", "zoom",
              "watch obj", "method", "method obj", "visibility",
              "collideability", "auto zoom", "distance"]


def word(data: bytes, offset: int) -> int:
    return data[offset] | data[offset + 1] << 8


def obj(slot: int) -> str:
    return {0xFE: "Any Weapon", 0xFF: "Any Object"}.get(slot, f"#{slot + 1}")


def seconds(ticks: int) -> str:
    return f"{ticks / TICKS:g}"


def mph(value: int) -> str:
    return f"{round(value / 12.02)}"


def int16(value: int) -> int:
    return (value & 0xFFFF ^ 0x8000) - 0x8000


def target(slot: int) -> str:
    """An action's object; 1st/2nd are the objects of the IF collision."""
    return {0xFE: "2nd Object", 0xFF: "1st Object"}.get(slot, f"#{slot + 1}")


def angle(value: int) -> int:
    return round(value * 360 / 65536)


def change_value(attribute: int, value: int) -> str:
    if attribute == 0:
        return f"shape {value:#06x}"
    if attribute in (1, 3):  # 16.16 in units of 10 ft, origin at 100000 ft
        return f"{round(value / 6553.6 + 100000)}"
    if attribute == 2:  # negative is up
        return f"{round(-value / 6553.6)}"
    if attribute in (4, 5, 10):
        return f"{angle(value)}"
    if attribute in (6, 11):
        return f"{-angle(value) % 360}"
    if attribute in (7, 8, 12):  # degrees per tick
        return f"{angle(int16(value) * TICKS)}"
    if attribute in (9, 13):
        return f"{-angle(int16(value) * TICKS)}"
    if attribute == 14:
        return mph(value)
    if attribute == 15:
        return f"{round(value / 3.844)}"
    if attribute == 16:  # one sample only: 0xc000 is shown as -1.5
        return f"{-value / 32768:g}"
    if attribute in (17, 19):
        return "0" if value & 0xFFFF == 0xFFFF else f"{value + 1}"
    if attribute == 18:
        return METHODS[value] if value < len(METHODS) else str(value)
    if attribute == 20:
        return str(value >> 1 & 1)
    if attribute == 21:
        return str(value >> 3 & 1)
    if attribute == 23:
        return f"{round(value / 51.2)}"
    return f"raw {value}"


def condition(rec: bytes) -> str:
    kind, a, b = rec[0], rec[1], rec[2]
    word = rec[1] | rec[2] << 8
    if kind == 0:
        return "never"
    if kind == 1:
        return f"{obj(a)} hits {obj(b)}"
    if kind == 2:
        return f"{obj(a)} crashes"
    if kind == 3:
        return f"{seconds(word)} seconds have elapsed"
    if kind == 4:
        return f"weapon count = {word}"
    return f"unknown condition {rec.hex(' ')}"


def qualifier(rec: bytes) -> str | None:
    kind = rec[0]
    word = rec[1] | rec[2] << 8
    flag, value = rec[1], struct.unpack("b", rec[2:3])[0]
    return {
        0: None,
        1: f"it's before {seconds(word)} seconds",
        2: f"it's after {seconds(word)} seconds",
        3: f"event #{word} has happened",
        4: f"event #{word} hasnt happened",
        5: f"flag #{flag} = {value}",
        6: f"flag #{flag} <> {value}",
        7: f"plane's speed < {mph(word)} mph",
        8: f"plane's speed > {mph(word)} mph",
    }.get(kind, f"unknown qualifier {rec.hex(' ')}")


def action(rec: bytes) -> str | None:
    kind, slot, attribute = rec[0], rec[1], rec[2]
    value = struct.unpack("<i", rec[3:7])[0]
    if kind == 0:
        return None
    if kind == 1:
        return f"award ${int16(value)}"
    if kind == 2:
        sound, mode, where = struct.unpack("<HBB", rec[3:7])
        text = (f"play sound {sound:#06x} on chan {(mode >> 4 & 1) + 1},"
                f" vol= {(mode >> 2 & 3) + 1}")
        if mode & 0x80:
            text += ", and loop"
        return text + {1: ", tape only", 2: ", pilot only"}.get(where, "")
    if kind == 3:
        return f"cut to {target(slot)}"
    if kind == 4:
        # a fraction of a day, counted from noon
        minutes = 12 * 60 + (value & 0xFFFF) * 24 * 60 // 65536
        return f"set time to {minutes // 60 % 24:02}:{minutes % 60:02}"
    if kind == 5:
        reason = FINISH[value] if 0 <= value < len(FINISH) else value
        return f"finish - {reason}"
    if kind == 6:
        name = (ATTRIBUTES[attribute] if attribute < len(ATTRIBUTES)
                else f"attribute {attribute}")
        return f"change {target(slot)}'s {name} to {change_value(attribute, value)}"
    if kind == 7:
        return f"wait {seconds(value)} seconds"
    if kind == 8:
        return "start recording"
    if kind == 9:
        return "stop recording"
    if kind == 10:
        return f"stop {target(slot)}"
    if kind == 11:
        return f"kill {target(slot)}"
    if kind == 12:
        return f"explode {target(slot)}"
    if kind == 13:
        return f"fade to {value}%"
    if kind in (14, 15):
        verb = "set flag" if kind == 14 else "modify flag"
        link = "to" if kind == 14 else "by"
        return f"{verb} #{attribute} {link} {struct.unpack('b', rec[3:4])[0]}"
    if kind == 16:
        return "stop recording if autoediting"
    return f"unknown action {rec.hex(' ')}"


def dump(path: Path) -> None:
    data = path.read_bytes()
    name = data[:0x19].split(b"\0")[0].decode("latin-1")
    events = data[0x53]
    props_offset = HEADER_SIZE + EVENT_SIZE * events
    props = (len(data) - props_offset) // PROP_SIZE
    weapon = WEAPONS[data[0x32]] if data[0x32] < len(WEAPONS) else data[0x32]
    print(f"{path.name}: {name} ({events} event slots, {props} props)")
    print(f"first take bonus ${word(data, 0x28)}, crash penalty"
          f" ${word(data, 0x2A)}, take penalty ${word(data, 0x34)},"
          f" max takes {data[0x33]}, weapon {weapon}")
    for index in range(events):
        rec = data[HEADER_SIZE + EVENT_SIZE * index:][:EVENT_SIZE]
        if not any(rec):
            continue
        repeat = rec[3] & 0x80
        print(f"\nEvent#{index + 1}{'' if repeat else '  One Shot'}")
        print(f"If {condition(rec[0:5])}")
        for offset in (5, 8):
            text = qualifier(rec[offset:offset + 3])
            if text:
                print(f" And {text}")
        first = True
        for offset in range(11, EVENT_SIZE, 7):
            text = action(rec[offset:offset + 7])
            if text:
                print(f"{'Then' if first else ' And'} {text}")
                first = False


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("files", nargs="+", type=Path)
    for index, path in enumerate(parser.parse_args().files):
        if index:
            print("\n" + "=" * 72 + "\n")
        dump(path)


if __name__ == "__main__":
    main()
