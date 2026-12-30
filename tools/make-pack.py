#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Build the .ALL resource pack that lets films play without the game.

    make-pack.py GAME_DIRECTORY FILM... -o OUTPUT.ALL

This replaces the original MAKEONE.EXE. The pack holds the shapes and
sounds the films name, the sprites those shapes draw, the palette, and all
of the island's scenery. Several films can share one pack. RS archives
beside a film, such as USERSND1.SMP, and the film's own .ALL supply ids the
game lacks. Ids found nowhere are listed on stderr. See docs/formats/all.txt.

make-film.py writes a .ALL with only a film's custom shapes. PLAYONE needs
the complete pack that this tool makes of it. Write that to another
directory, so that it does not replace the first. Films that exceed the
fixed buffers of the original programs get a warning.
"""

import argparse
import importlib.util
import re
import struct
import sys
from pathlib import Path


def load_tool(name: str):
    spec = importlib.util.spec_from_file_location(
        name.replace("-", "_"), Path(__file__).with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


assets = load_tool("extract-assets")
make_film = load_tool("make-film")

SCENERY = range(0x02, 0x08)
SPRITE_BANK = 0x1F
# MAKEONE puts these two members of SPRITES.RES in every pack. The
# second is the palette.
ALWAYS = {0x801E, 0x8042}
FILM_REFERENCE = re.compile(
    r"^  [0-9a-f]{6}  (?:[0-3][0-9a-f] define .*? shape|9c sound .*? key)=0x([0-9a-f]{4})\b", re.M)
SPRITE_REFERENCE = re.compile(r" (?:animated_billboard .* frames|billboard .* key)=(\S+)")


def read_archives(directory: Path) -> dict[int, bytes]:
    """The members of a directory's RS archives by the id films use."""
    members = {}
    for path in sorted(directory.iterdir()):
        # The other music archives hold the same ids for other sound cards.
        if path.suffix.upper() not in (".RES", ".SMP", ".XMM"):
            continue
        archive, blobs, names = assets.rs_parse(path.read_bytes())
        bank = (archive & 0xFF) << 8
        # GAME.RES and the scenery keep a drawable shape in place of the name table.
        for index, blob in enumerate([names, *blobs], 1):
            if index < 0x100:
                members[bank | index] = blob
    return members


def read_pack(film: Path) -> dict[int, bytes]:
    """The members of the .ALL pack beside a film, if it has one."""
    for path in film.parent.iterdir():
        if path.stem.lower() == film.stem.lower() and path.suffix.upper() == ".ALL":
            data = path.read_bytes()
            count, = struct.unpack_from("<H", data)
            keys = struct.unpack_from(f"<{count}H", data, 2)
            offsets = struct.unpack_from(f"<{count + 1}I", data, 2 + 2 * count)
            return {key: data[start:end]
                    for key, start, end in zip(keys, offsets, offsets[1:])}
    return {}


def film_references(data: bytes) -> tuple[set[int], list[str]]:
    listing, errors = assets.convert_film(data)
    return {int(key, 16) for key in FILM_REFERENCE.findall(listing)} - {0}, errors


def shape_sprites(data: bytes) -> set[int]:
    listing, _ = assets.model_listing(data)
    keys = {int(key, 16) for group in SPRITE_REFERENCE.findall(listing)
            for key in group.split(",")}
    return {key for key in keys if key >> 8 == SPRITE_BANK}


def main() -> None:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("game", type=Path, help="extracted game directory")
    parser.add_argument("films", type=Path, nargs="+", metavar="film", help=".FLM or .TKE")
    parser.add_argument("-o", "--output", type=Path, required=True)
    args = parser.parse_args()

    game = read_archives(args.game / "RES")
    if not ALWAYS <= game.keys():
        parser.error(f"{args.game} has no usable RES/SPRITES.RES")
    members = {key: game[key] for key in ALWAYS}
    members.update((key, blob) for key, blob in game.items() if key >> 8 in SCENERY)
    own = {}
    for film in args.films:
        if film.parent not in own:
            own[film.parent] = read_archives(film.parent)
        data = film.read_bytes()
        keys, errors = film_references(data)
        for error in errors:
            print(f"{film}: {error}", file=sys.stderr)
        if not errors:
            make_film.warn_limits(film, data)
        pack = read_pack(film)
        missing = []
        for key in sorted(keys):
            blob = game.get(key) or own[film.parent].get(key) or pack.get(key)
            if not blob:
                missing.append(f"{key:04x}")
            elif members.setdefault(key, blob) != blob:
                sys.exit(f"make-pack: {film} has its own {key:04x}, so it needs a separate pack")
        if missing:
            print(f"{film}: not found: {' '.join(missing)}", file=sys.stderr)
    for key, blob in list(members.items()):
        if key < 0x8000 and key >> 8 != SPRITE_BANK:
            members.update((k, game[k]) for k in shape_sprites(blob) if k in game)
    args.output.write_bytes(make_film.pack_bytes(members))


if __name__ == "__main__":
    main()
