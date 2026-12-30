#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Check shadows between film meshes using a built stunt-film and a game tree."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def brightness(path):
    bmp = path.read_bytes()
    offset = struct.unpack_from("<I", bmp, 10)[0]
    if struct.unpack_from("<iiHH", bmp, 18) != (640, 480, 1, 24):
        raise RuntimeError(f"{path} is not a 640x480 BGR capture")

    def sample(x, y):
        i = offset + 3 * ((479 - y) * 640 + x)
        return sum(bmp[i:i + 3])

    return sample


def darkened(before, after, top, bottom):
    return sum(before(x, y) - after(x, y) > 60
               for y in range(top, bottom) for x in range(210, 315))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("player", type=Path)
    parser.add_argument("game", type=Path)
    args = parser.parse_args()
    # At noon the two planes share a footprint. The upper one should
    # darken the lower wing without darkening the same roof twice.
    plane = {"shape": "PLANES:Curtis Jenny", "heading": 30, "shadow": True}
    film = {
        "origin": [70550, 127300], "time": "12:00", "length": 4,
        "objects": {
            "roof": {"shape": "STRUCTUR:Warehouse #1", "at": [0, 0, 0]},
            "lower": dict(plane, at=[10, 0, 70], show=[[1, 3]]),
            "upper": dict(plane, at=[10, 0, 90], show=[[2, 3]]),
            "camera": {"camera": True, "at": [80, -80, 139], "look": [25, 0, 44]},
        },
        "cuts": [[0, "camera"]],
    }
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        script = root / "test.json"
        script.write_text(json.dumps(film))
        movie = root / "test.FLM"
        subprocess.run([sys.executable, Path(__file__).with_name("make-film.py"),
                        args.game, script, "-o", movie, "--film-player", args.player], check=True)
        shots = [root / f"{tick}.bmp" for tick in (25, 75, 125)]
        frames = [arg for path in shots for arg in ("--frame", path.stem, path)]
        env = os.environ.copy()
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        subprocess.run([args.player, *frames, movie, args.game], env=env, check=True)
        empty, one, two = map(brightness, shots)
        # The roof patch and lower wing are disjoint in this view.
        # Allow small differences at silhouettes across GL drivers.
        if darkened(empty, one, 170, 245) < 1000:
            raise RuntimeError("the lower plane did not shade the warehouse roof")
        if darkened(one, two, 90, 160) < 1000:
            raise RuntimeError("the upper plane did not shade the lower plane")
        if darkened(one, two, 170, 245) + darkened(two, one, 170, 245) > 100:
            raise RuntimeError("overlapping shadows changed the roof shading")
        print("Film shadows passed")


if __name__ == "__main__":
    main()
