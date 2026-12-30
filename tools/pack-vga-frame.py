#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
from pathlib import Path


def pack_frame(rgb: bytes) -> bytes:
    if len(rgb) != 320 * 200 * 3:
        raise ValueError("expected 320×200 packed RGB pixels")

    dac = {(level << 2) | (level >> 4): level for level in range(64)}
    palette = bytearray(256 * 3)
    indices = bytearray()
    colors: dict[bytes, int] = {}
    for offset in range(0, len(rgb), 3):
        color = rgb[offset : offset + 3]
        if color not in colors:
            index = len(colors)
            if index >= 256:
                raise ValueError("frame contains more than 256 colors")
            try:
                palette[index * 3 : index * 3 + 3] = bytes(dac[value] for value in color)
            except KeyError as error:
                raise ValueError(f"RGB component {error.args[0]} is outside the VGA ramp") from None
            colors[color] = index
        indices.append(colors[color])
    return bytes(indices + palette)


def main() -> None:
    parser = argparse.ArgumentParser(description="Pack a 320×200 RGB capture as an indexed VGA frame.")
    parser.add_argument("rgb", type=Path)
    parser.add_argument("-o", "--output", dest="frame", type=Path, required=True,
                        help="the indexed .frame file to write")
    args = parser.parse_args()
    try:
        args.frame.write_bytes(pack_frame(args.rgb.read_bytes()))
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
