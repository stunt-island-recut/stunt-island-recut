#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Copy the films that films/catalog.json describes for the web player.

    film-index.py FILMS_DIRECTORY OUTPUT_DIRECTORY

Writes each film, its .ALL pack and thumbnail, and an index.json with
their details and checksums.
"""

import base64
import hashlib
import json
from pathlib import Path
import sys


def main(source: Path, output: Path) -> None:
    catalog = json.loads((source / "catalog.json").read_text())
    unlisted = {path.stem for path in source.glob("*.FLM")} - catalog.keys()
    if unlisted:
        sys.exit("film-index: not in catalog.json: " + " ".join(sorted(unlisted)))
    output.mkdir(parents=True)

    def copy(path: Path) -> str:
        data = path.read_bytes()
        (output / path.name).write_bytes(data)
        return "sha256-" + base64.b64encode(hashlib.sha256(data).digest()).decode("ascii")

    index = {}
    for stem, info in catalog.items():
        thumb = source / "thumbs" / (stem + ".webp")
        copy(thumb)
        index[stem + ".FLM"] = {"integrity": copy(source / (stem + ".FLM")),
                                "info": {**info, "thumb": thumb.name}}
        pack = source / (stem + ".ALL")
        if pack.exists():
            index[pack.name] = {"integrity": copy(pack)}
    (output / "index.json").write_text(json.dumps(index, indent=1) + "\n")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(Path(sys.argv[1]), Path(sys.argv[2]))
