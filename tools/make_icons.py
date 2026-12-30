#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes all icons of the program from data/icons/<game>.svg (INT-4).

Run it after a change to the drawing and commit what it writes:

    nix shell nixpkgs#librsvg nixpkgs#imagemagick -c python3 tools/make_icons.py

  data/icons/<game>-<size>.png   for the launcher, PortMaster and the web page
  mk/windows/<game>.ico          for the Windows program, if there is that directory
  src/app_icon.h                 for the window

From gamepkgstd. The projects have copies of this file: change it there first.
"""
import pathlib
import struct
import subprocess

SIZES = (16, 24, 32, 48, 64, 128, 256)
HEADER = """\
/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

/* The icon of the window (INT-9). Made by tools/make_icons.py, do not edit. */
#pragma once

#include <SDL3/SDL.h>

/* A PNG file of 64x64 pixels */
static const unsigned char app_icon_png[] = {
%s
};

static inline void app_icon_set(SDL_Window *window)
{
#if SDL_VERSION_ATLEAST(3, 4, 0)
    SDL_IOStream *stream = SDL_IOFromConstMem(app_icon_png, sizeof app_icon_png);
    SDL_Surface *icon = stream ? SDL_LoadPNG_IO(stream, true) : NULL;
    if (icon)
        SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
#else
    (void)window;
    (void)app_icon_png;
#endif
}
"""


def with_png(ico, png):
    """Adds the picture of 256 pixels, which has to be a PNG in an .ico (INT-10)."""
    _, kind, count = struct.unpack_from("<HHH", ico)
    end = 6 + 16 * count
    entries = []
    for i in range(count):
        *head, offset = struct.unpack_from("<BBBBHHII", ico, 6 + 16 * i)
        entries.append(struct.pack("<BBBBHHII", *head, offset + 16))
    entries.append(struct.pack("<BBBBHHII", 0, 0, 0, 0, 1, 32, len(png), len(ico) + 16))
    return struct.pack("<HHH", 0, kind, count + 1) + b"".join(entries) + ico[end:] + png


def main():
    root = pathlib.Path(__file__).resolve().parent.parent
    (source,) = (root / "data/icons").glob("*.svg")
    pngs = []
    for size in SIZES:
        png = source.with_name(f"{source.stem}-{size}.png")
        subprocess.run(["rsvg-convert", "-w", str(size), "-h", str(size), source, "-o", png], check=True)
        pngs.append(png)
    windows = root / "mk/windows"
    if windows.is_dir():
        ico = windows / f"{source.stem}.ico"
        subprocess.run(["magick", *pngs[:5], ico], check=True)
        ico.write_bytes(with_png(ico.read_bytes(), pngs[-1].read_bytes()))
    data = source.with_name(f"{source.stem}-64.png").read_bytes()
    lines = ["    " + " ".join(f"{byte}," for byte in data[at:at + 20]) for at in range(0, len(data), 20)]
    (root / "src/app_icon.h").write_text(HEADER % "\n".join(lines))


if __name__ == "__main__":
    main()
