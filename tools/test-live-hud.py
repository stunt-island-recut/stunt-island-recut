#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Compare native flight panels with same-frame DOS captures from LAND.SET."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def compare(root, name, first_row, crosshair):
    # SDL writes the GL shot as BGRA and the DOS shot as indexed BMP.
    # Both are bottom-up with row lengths divisible by four.
    gl = (root / f"{name}.bmp").read_bytes()
    dos = (root / f"{name}-dos.bmp").read_bytes()
    w, h, _, depth = struct.unpack_from("<iiHH", gl, 18)
    if (w, h, depth) != (960, 540, 32) or struct.unpack_from("<iiHH", dos, 18) != (320, 200, 1, 8):
        raise RuntimeError(f"{name}: expected the default GL window and a VGA frame")
    rgb = struct.unpack_from("<I", gl, 10)[0]
    indices = struct.unpack_from("<I", dos, 10)[0]
    palette = 14 + struct.unpack_from("<I", dos, 14)[0]

    def check(x, y, black=False):
        index = dos[indices + (199 - y) * 320 + x]
        if black and index:
            raise RuntimeError(f"{name}: missing reference crosshair at {x},{y}")
        gx = int((53 + x + 0.5) * w / 426)
        gy = int((y + 0.5) * h / 200)
        src = palette + 4 * index
        dst = rgb + 4 * ((h - 1 - gy) * w + gx)
        # DAC expansion by bit replication and by scaling can differ by one.
        if any(abs(gl[dst + i] - dos[src + i]) > 1 for i in range(3)):
            raise RuntimeError(f"{name}: HUD mismatch at {x},{y} (index {index})")

    for y in range(first_row, 200):
        for x in range(320):
            check(x, y)
    if crosshair:
        for i in range(2, 11):
            check(160 - i, crosshair, True)
            check(160 + i, crosshair, True)
    print(f"{name} passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=Path)
    parser.add_argument("game", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        steps = []
        # Alt+G and both shots execute in one script poll, without a guest step.
        def pair(at, name):
            steps.extend([f"{at} shot {name}.bmp", f"{at} key Alt+G",
                          f"{at} shot {name}-dos.bmp", f"{at} key Alt+G"])

        pair(7, "spotter")
        steps.append("7.2 key F1")
        pair(8, "cockpit")
        pair(8.7, "instruments")
        steps.append("9 key F9")
        pair(9.7, "pilot")
        steps.append("10 quit")
        (root / "script").write_text("\n".join(steps) + "\n")
        env = dict(os.environ, SDL_VIDEO_DRIVER="offscreen", SDL_AUDIO_DRIVER="dummy",
                   STUNT_SOUNDFONT="", STUNT_SCRIPT="script", XDG_CONFIG_HOME=tmp,
                   XDG_STATE_HOME=tmp)
        game = args.game.resolve()
        subprocess.run([args.host.resolve(), "--gl", "--set", game / "SETS/LAND.SET",
                        game / "STUNT.EXE"], env=env, cwd=root, check=True, timeout=60)
        compare(root, "spotter", 170, None)
        compare(root, "cockpit", 134, 81)
        compare(root, "instruments", 134, 81)
        compare(root, "pilot", 170, 85)


if __name__ == "__main__":
    main()
