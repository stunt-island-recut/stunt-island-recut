#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Extract Stunt Island assets and optionally convert known payloads.

Reads a game directory (the extracted 1992 release) and writes one
directory of resources. RS archives (.RES, .SMP, .ZCR, .ESS, .XMI,
.XMA, .XMM, .XMP) are unpacked into a directory named after the
archive. .RES archives drop the extension; the sound banks keep it,
because MUSIC1.ESS, MUSIC1.XMI, and the rest share a stem. Other
files are copied.

With --convert, payloads whose layout is documented are also written
in a common form: IFF ILBM and raw indexed sprites become PNG, the
pilot font becomes a PNG sheet, Creative Voice files become WAV, XMIDI
members are saved without the leading type byte, and .SET scenes,
pilots, configuration, film commands, and contest briefings become
text. Model, cockpit, animation, granular audio, and XMIDI scripts
become opcode listings, including scripts embedded in .ALL packs.
Sample banks, .ESS music, and dialogue become 6944 Hz WAV, and the
PC-speaker cues in .ZCR become 22050 Hz WAV. One-byte resources are
empty slots. 3D objects
whose bytecode decodes become glTF meshes. Y is flipped so that up
is positive, and X is flipped with it so the mesh stays right-handed
and sign text reads left to right. Colors come from the 240-color
sprite table. Opcode 56 billboards from FASTSPR.RES are textured
squares at the default flight zoom; the frame is the first of the
rotation table. Opcode 28 is a view-plane disc. Opcode 30 is a flat
disc around a center slot. Opcode 80 is a colored point. With
--convert, a resource the walk does not fully decode is reported
on stderr.
"""

import argparse
import contextlib
import importlib.util
import io
import json
import math
import struct
import sys
import zlib
from pathlib import Path

RS_SUFFIXES = {".res", ".smp", ".zcr", ".ess", ".xmi", ".xma", ".xmm", ".xmp"}
SKIP_NAMES = {"file_id.diz"}


def load_dump_set():
    path = Path(__file__).resolve().parent / "dump-set.py"
    spec = importlib.util.spec_from_file_location("dump_set", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def safe_name(text: str, fallback: str) -> str:
    cleaned = []
    for char in text:
        if char.isalnum() or char in "._- ":
            cleaned.append(char)
        else:
            cleaned.append("_")
    name = "".join(cleaned).strip(" .")
    return name or fallback


def png_chunk(tag: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + tag + data + struct.pack(
        ">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def png_bytes(width: int, height: int, pixels: bytes,
              palette: list[tuple[int, int, int]] | None = None,
              alpha: bool = False) -> bytes:
    """8-bit indexed, 24-bit RGB, or 32-bit RGBA PNG. pixels is row-major."""
    if alpha:
        raw = b"".join(b"\x00" + pixels[y * width * 4:(y + 1) * width * 4]
                       for y in range(height))
        color_type = 6
    elif palette is None:
        raw = b"".join(b"\x00" + pixels[y * width * 3:(y + 1) * width * 3]
                       for y in range(height))
        color_type = 2
    else:
        raw = b"".join(b"\x00" + pixels[y * width:(y + 1) * width]
                       for y in range(height))
        color_type = 3
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    parts = [b"\x89PNG\r\n\x1a\n", png_chunk(b"IHDR", ihdr)]
    if palette is not None and not alpha:
        plte = b"".join(bytes(rgb) for rgb in palette)
        parts.append(png_chunk(b"PLTE", plte))
    parts.append(png_chunk(b"IDAT", zlib.compress(raw, 9)))
    parts.append(png_chunk(b"IEND", b""))
    return b"".join(parts)


def write_png(path: Path, width: int, height: int, pixels: bytes,
              palette: list[tuple[int, int, int]] | None = None) -> None:
    """Write an 8-bit indexed or 24-bit RGB PNG. pixels is row-major."""
    path.write_bytes(png_bytes(width, height, pixels, palette))


def gray_palette() -> list[tuple[int, int, int]]:
    return [(index, index, index) for index in range(256)]


def palette_16(data: bytes) -> list[tuple[int, int, int]] | None:
    """A FASTSPR color scheme: a byte count of 48, then 16 RGB triples.

    Cockpit and gauge sprites store pixels as 0 (black) or 0xF0–0xFF,
    and the game copies one of these schemes into that DAC range.
    """
    if len(data) != 50 or struct.unpack_from("<H", data, 0)[0] != 48:
        return None
    return [tuple(data[2 + index:5 + index]) for index in range(0, 48, 3)]


def palette_240(data: bytes) -> list[tuple[int, int, int]] | None:
    """SPRITES.RES color table: a byte count of 720, then 240 RGB triples."""
    if len(data) != 722 or struct.unpack_from("<H", data, 0)[0] != 720:
        return None
    return [tuple(data[2 + index:5 + index]) for index in range(0, 720, 3)]


def high_bank(pixels: bytes) -> bool:
    used = set(pixels)
    used.discard(0)
    return bool(used) and min(used) >= 0xF0


def sprite_palette(pixels: bytes,
                   schemes: list[list[tuple[int, int, int]]],
                   colors240: list[tuple[int, int, int]] | None
                   ) -> list[tuple[int, int, int]]:
    palette = gray_palette()
    if high_bank(pixels) and schemes:
        for index, rgb in enumerate(schemes[0]):
            palette[0xF0 + index] = rgb
        palette[0] = schemes[0][0]
        return palette
    if colors240 is not None:
        for index, rgb in enumerate(colors240):
            palette[index] = rgb
    return palette


def rs_parse(data: bytes) -> tuple[int, list[bytes], bytes]:
    if len(data) < 8 or data[:2] != b"RS":
        raise ValueError("not an RS archive")
    archive_id = struct.unpack_from("<H", data, 2)[0]
    name_at = struct.unpack_from("<I", data, 4)[0]
    if name_at < 8 or name_at > len(data) or (name_at - 8) % 4:
        raise ValueError("bad RS name-table offset")
    offsets = list(struct.unpack_from("<" + "I" * ((name_at - 8) // 4), data, 8))
    if len(offsets) < 2 or offsets[-1] != len(data):
        raise ValueError("bad RS offset table")
    if any(offsets[i] > offsets[i + 1] or offsets[i] > len(data)
           for i in range(len(offsets) - 1)):
        raise ValueError("RS offsets are not monotonic")
    resources = [data[offsets[i]:offsets[i + 1]] for i in range(len(offsets) - 1)]
    names = data[name_at:offsets[0]]
    return archive_id, resources, names


def printable_names(blob: bytes) -> list[str] | None:
    if not blob:
        return []
    parts = blob.split(b"\0")
    if parts and parts[-1] == b"":
        parts = parts[:-1]
    names = []
    for part in parts:
        try:
            text = part.decode("latin-1")
        except UnicodeError:
            return None
        if not text or any(ord(char) < 32 or ord(char) > 126 for char in text):
            return None
        names.append(text)
    return names


def member_names(name_blob: bytes, count: int) -> list[str]:
    """Pair a clean name table with resources.

    Shape libraries store a title, then one name per resource.
    PLANES.RES names only its first 55 resources, so the rest stay
    numbered. Tables that do not fit either shape stay numbered.
    """
    names = printable_names(name_blob)
    if names is None:
        return [f"{index:04d}" for index in range(count)]
    if len(names) == count:
        body = names
    elif 2 <= len(names) <= count + 1:
        body = names[1:]
    else:
        return [f"{index:04d}" for index in range(count)]
    used = {}
    result = []
    for index in range(count):
        suffix = ""
        if index >= len(body) and count == 2 * len(body):
            # PLANES.RES: the second half holds one cockpit script per plane.
            suffix = " cockpit"
            index_name = body[index - len(body)]
        elif index >= len(body):
            result.append(f"{index:04d}")
            continue
        else:
            index_name = body[index]
        stem = safe_name(index_name + suffix, f"{index:04d}")
        used[stem] = used.get(stem, 0) + 1
        if used[stem] > 1:
            stem = f"{stem}_{used[stem]}"
        result.append(f"{index:04d}_{stem}")
    return result


def unpack_packbits(data: bytes, size: int) -> bytes:
    out = bytearray()
    pos = 0
    while len(out) < size:
        if pos >= len(data):
            raise ValueError("ILBM BODY ended early")
        control = data[pos]
        pos += 1
        if control > 128:
            if pos >= len(data):
                raise ValueError("ILBM BODY ended early")
            out.extend(bytes([data[pos]]) * (257 - control))
            pos += 1
        elif control < 128:
            take = control + 1
            out.extend(data[pos:pos + take])
            pos += take
        # 128 is a no-op
    return bytes(out[:size])


def decode_ilbm(data: bytes) -> tuple[int, int, bytes, list[tuple[int, int, int]]]:
    if not data.startswith(b"FORM") or data[8:12] != b"ILBM":
        raise ValueError("not an ILBM")
    pos = 12
    bmhd = cmap = body = None
    while pos + 8 <= len(data):
        tag = data[pos:pos + 4]
        size = struct.unpack_from(">I", data, pos + 4)[0]
        pos += 8
        chunk = data[pos:pos + size]
        pos += size + (size & 1)
        if tag == b"BMHD":
            bmhd = chunk
        elif tag == b"CMAP":
            cmap = chunk
        elif tag == b"BODY":
            body = chunk
    if bmhd is None or body is None or len(bmhd) < 20:
        raise ValueError("ILBM is missing BMHD or BODY")
    width, height = struct.unpack_from(">HH", bmhd, 0)
    planes = bmhd[8]
    masking = bmhd[9]
    compression = bmhd[10]
    if planes < 1 or planes > 8 or width < 1 or height < 1:
        raise ValueError("unsupported ILBM depth")
    row_bytes = ((width + 15) // 16) * 2
    plane_count = planes + (1 if masking == 1 else 0)
    raw_size = row_bytes * plane_count * height
    if compression == 1:
        raw = unpack_packbits(body, raw_size)
    elif compression == 0:
        raw = body[:raw_size]
    else:
        raise ValueError(f"unsupported ILBM compression {compression}")
    pixels = bytearray(width * height)
    stride = row_bytes * plane_count
    for y in range(height):
        row = raw[y * stride:(y + 1) * stride]
        for plane in range(planes):
            bits = row[plane * row_bytes:(plane + 1) * row_bytes]
            for x in range(width):
                byte = bits[x // 8]
                if byte & (0x80 >> (x & 7)):
                    pixels[y * width + x] |= 1 << plane
    if cmap:
        palette = [tuple(cmap[i:i + 3]) for i in range(0, len(cmap) - 2, 3)]
    else:
        palette = []
    while len(palette) < 256:
        palette.append((0, 0, 0))
    return width, height, bytes(pixels), palette[:256]


def raw_sprite(data: bytes) -> tuple[int, int, bytes] | None:
    """Width and height words, two reserved bytes, then one index per pixel."""
    if len(data) < 6:
        return None
    width, height = struct.unpack_from("<HH", data, 0)
    if not (1 <= width <= 320 and 1 <= height <= 200):
        return None
    if len(data) != 6 + width * height:
        return None
    return width, height, data[6:]


def span_sprite(data: bytes) -> tuple[int, int, bytes, bytes] | None:
    """Width and height words, a flag word of 2, then row spans.

    Each span is a count byte, a u16 x, and that many indices. A count of
    0 ends the row. Pixels outside every span are transparent. Returns
    the pixels and a coverage mask (1 where a span wrote the pixel).
    """
    if len(data) < 6:
        return None
    width, height, flags = struct.unpack_from("<HHH", data, 0)
    if flags != 2 or not (1 <= width <= 320 and 1 <= height <= 200):
        return None
    pixels = bytearray(width * height)
    mask = bytearray(width * height)
    pos, y = 6, 0
    while y < height:
        if pos >= len(data):
            return None
        count = data[pos]
        pos += 1
        if count == 0:
            y += 1
            continue
        if pos + 2 + count > len(data):
            return None
        x = struct.unpack_from("<H", data, pos)[0]
        pos += 2
        if x + count > width:
            return None
        start = y * width + x
        pixels[start:start + count] = data[pos:pos + count]
        mask[start:start + count] = b"\x01" * count
        pos += count
    if pos != len(data):
        return None
    return width, height, bytes(pixels), bytes(mask)


def write_masked_png(path: Path, width: int, height: int, pixels: bytes,
                     mask: bytes, palette: list[tuple[int, int, int]]) -> None:
    rgba = bytearray()
    for index, covered in zip(pixels, mask):
        rgba += bytes(palette[index]) + (b"\xff" if covered else b"\x00")
    path.write_bytes(png_bytes(width, height, bytes(rgba), alpha=True))


# Cockpit script opcodes (PLANES.RES members after the meshes, GAME.RES 15).
# The interpreter at 1000:1127 fetches a word and jumps through the table
# at DS:0542, so each opcode is an even number. Value: name, argument words.
COCKPIT_OPS = {
    0x00: ("sprite", 3), 0x02: ("sprite_clip", 3), 0x04: ("sprite_save", 3),
    0x06: ("restore", 0), 0x08: ("unless_changed_goto", 2),
    0x0A: ("flag_sprite", 5), 0x0C: ("flag_sprite_clip", 5),
    0x0E: ("yield", 1), 0x10: ("end", 0), 0x12: ("goto", 1),
    0x14: ("call", 1), 0x16: ("return", 0), 0x18: ("viewport", 7),
    0x1A: ("draw_3d", 0), 0x1C: ("scheme", 1), 0x1E: ("rect", 4),
    0x20: ("crosshair", 0), 0x22: ("flight_header", 23),
    0x24: ("altimeter_needles", 5), 0x26: ("airspeed_needle", 4),
    0x28: ("artificial_horizon", 6), 0x2A: ("throttle", 4), 0x2C: ("clock", 2),
    0x2E: ("climb_needle", 5), 0x30: ("compass_tape", 5),
    0x32: ("altitude_digits", 2), 0x34: ("speed_digits", 2),
    0x36: ("sound", 2),
}


def cockpit_script(data: bytes, anim: bool = False
                   ) -> list[tuple[int, int, tuple[int, ...]]] | None:
    """Split a cockpit script into (offset, opcode, arguments) steps.

    A cockpit script starts with the flight model header (op 0x22).
    ANIMS.RES scripts (anim) use the same opcodes without it.
    """
    if not anim and (len(data) < 48 or data[:2] != b"\x22\x00"):
        return None
    steps = []
    pos = 0
    while pos < len(data):
        if pos + 2 > len(data):
            return None
        op = struct.unpack_from("<H", data, pos)[0]
        if op not in COCKPIT_OPS:
            return None
        count = COCKPIT_OPS[op][1]
        if pos + 2 + 2 * count > len(data):
            return None
        args = struct.unpack_from(f"<{count}H", data, pos + 2)
        steps.append((pos, op, args))
        pos += 2 + 2 * count
    return steps


def cockpit_listing(steps: list[tuple[int, int, tuple[int, ...]]]) -> str:
    """Offsets are file offsets. Jump targets in the file are resource
    addresses (the game loads a resource at ES:2), so they are listed
    minus 2."""
    lines = []
    for pos, op, args in steps:
        name = COCKPIT_OPS[op][0]
        shown = list(args)
        if op in (0x08, 0x12, 0x14):
            shown[-1] -= 2
        text = " ".join(f"{value:04x}" for value in shown)
        lines.append(f"{pos:04x}  {op:02x} {name:<19} {text}".rstrip())
    return "\n".join(lines) + "\n"


def cockpit_image(steps: list[tuple[int, int, tuple[int, ...]]],
                  fastspr: list[bytes]) -> tuple[bytes, list[str]] | None:
    """RGBA 320x200 image of the panel the script draws first.

    Every flag reads clear and every change test passes, which is the
    state when the panel appears. The 3D viewport and the horizon gauge stay
    transparent; needles, text, and the compass tape are not drawn.
    """
    by_offset = {pos: index for index, (pos, _, _) in enumerate(steps)}
    palette = gray_palette()
    canvas = bytearray(320 * 200 * 4)
    missing = []
    drawn = False

    def blit(key: int, x: int, y: int, clip: tuple[int, int, int, int] | None = None) -> None:
        nonlocal drawn
        model = key & 0xFF
        if key >> 8 != 0x1F or not 1 <= model <= len(fastspr):
            missing.append(f"sprite {key:#06x}")
            return
        member = fastspr[model - 1]
        decoded = raw_sprite(member)
        if decoded:
            width, height, pixels = decoded
            mask = b"\x01" * (width * height)
        else:
            spans = span_sprite(member)
            if not spans:
                missing.append(f"sprite {key:#06x}")
                return
            width, height, pixels, mask = spans
        left, top, right, bottom = clip or (0, 0, 320, 200)
        for row in range(height):
            sy = y + row
            if not top <= sy < bottom:
                continue
            for col in range(width):
                sx = x + col
                offset = row * width + col
                if left <= sx < right and mask[offset]:
                    rgb = palette[pixels[offset]]
                    canvas[(sy * 320 + sx) * 4:(sy * 320 + sx + 1) * 4] = bytes(rgb) + b"\xff"
        drawn = True

    index, stack, visited = 0, [], set()
    while 0 <= index < len(steps) and index not in visited:
        visited.add(index)
        _, op, args = steps[index]
        index += 1
        target = None
        if op == 0x1C:
            model = args[0] & 0xFF
            scheme = (palette_16(fastspr[model - 1])
                      if args[0] >> 8 == 0x1F and 1 <= model <= len(fastspr) else None)
            if scheme:
                palette[0xF0:0x100] = scheme
            else:
                missing.append(f"scheme {args[0]:#06x}")
        elif op in (0x00, 0x02, 0x04):
            blit(*args)
        elif op in (0x0A, 0x0C):
            blit(args[1], args[3], args[4])
        elif op == 0x2A:
            blit(args[3], args[0], args[1])
        elif op == 0x30:
            key, x, y, width, height = args
            blit(key, x, y, (x, y, x + width, y + height))
        elif op == 0x12:
            target = args[0] - 2
        elif op == 0x14:
            stack.append(index)
            target = args[0] - 2
        elif op == 0x16:
            if not stack:
                break
            index = stack.pop()
        elif op == 0x10:
            break
        if target is not None:
            if target not in by_offset:
                missing.append(f"jump {target:#06x}")
                break
            index = by_offset[target]
    if not drawn:
        return None
    return png_bytes(320, 200, bytes(canvas), alpha=True), missing


def write_indexed_png(path: Path, width: int, height: int, pixels: bytes,
                      palette: list[tuple[int, int, int]] | None = None) -> None:
    write_png(path, width, height, pixels, palette or gray_palette())


def convert_pfont(data: bytes, path: Path) -> bool:
    """Screen font: 256 width bytes, then 8-byte bitmaps at offset 0x80."""
    if len(data) != 0x480:
        return False
    cell, columns, count = 8, 16, 96
    rows = 6
    image = bytearray(columns * cell * rows * cell)
    for index in range(count):
        char = 0x20 + index
        width = min(data[char], 8)
        glyph = data[0x80 + char * 8:0x80 + (char + 1) * 8]
        ox = (index % columns) * cell
        oy = (index // columns) * cell
        for row in range(cell):
            bits = glyph[row]
            for col in range(width):
                if bits & (0x80 >> col):
                    image[(oy + row) * columns * cell + ox + col] = 255
    write_indexed_png(path, columns * cell, rows * cell, bytes(image))
    return True


def convert_film(data: bytes) -> tuple[str, list[str]]:
    if len(data) < 7 or data[:4] != b"FILM":
        return "", ["invalid film header"]
    flags = struct.unpack_from("<H", data, 4)[0]
    kind = "take" if flags & 0x8000 else "film"
    lines = [f"{kind}, flags {flags:#06x}, {len(data)} bytes"]
    lines.append("Offsets and opcodes are hexadecimal. Ticks are 1/50 s.")
    pos, tick = 6, 0
    slots = [0] * 64

    def read(fmt):
        nonlocal pos
        values = struct.unpack_from("<" + fmt, data, pos)
        pos += struct.calcsize("<" + fmt)
        return values

    def string():
        nonlocal pos
        end = data.find(b"\0", pos)
        if end < 0:
            raise ValueError("unterminated title string")
        value = data[pos:end].decode("cp437")
        pos = end + 1
        return value

    def pose(parts):
        fields = []
        if parts & 8:
            x, y, z = read("iii")
            fields.append(f"position_ft=({x / 6553.6 + 100000:.3f}, "
                          f"{-y / 6553.6:.3f}, {z / 6553.6 + 100000:.3f})")
        if parts & 16:
            roll, pitch, yaw = read("hhh")
            fields.append(f"angles_deg=({roll * 360 / 65536:.3f}, "
                          f"{pitch * 360 / 65536:.3f}, {-yaw * 360 / 65536:.3f})")
        if parts & 32:
            fields.append(f"model_parameter={read('H')[0]:#06x}")
        return fields

    while pos < len(data):
        start = pos
        dt, = read("B")
        if dt & 0x80:
            lines.append(f"{start:06x}  {dt:02x} end_film tick={tick}")
            return "\n".join(lines) + "\n", []
        tick += dt
        lines.append(f"\n{start:06x}  packet tick={tick} dt={dt}")
        while True:
            offset = pos
            try:
                op, = read("B")
                if op < 0x40:
                    flags, = read("B")
                    slots[op] = flags
                    fields = [f"define slot={op}", f"flags={flags:#04x}"]
                    if flags & 1:
                        if flags & 2:
                            fields.append(f"shape={read('H')[0]:#06x}")
                        fields.extend(pose(~flags & 0x18))
                elif op < 0x80:
                    slot = op & 63
                    fields = [f"keyframe slot={slot}", *pose(slots[slot])]
                elif op < 0x90 or 0xA0 <= op < 0xB0:
                    mode = "snapshot" if op < 0x90 else "immediate"
                    fields = [f"channel_{mode} channel={op & 15}", f"value={read('H')[0]:#06x}"]
                elif op < 0x98:
                    fields = [f"camera slot={op & 7}"]
                elif op == 0x98:
                    fields = ["clear_title"]
                elif op == 0x99:
                    fields = [f"title {string()!r} {string()!r}"]
                elif op == 0x9B:
                    fields = [f"object_count {read('B')[0]}"]
                elif op == 0x9C:
                    flags, key = read("BH")
                    fields = [f"sound flags={flags:#04x} key={key:#06x}"]
                elif op == 0xFF:
                    length, = read("H")
                    if length != pos - start:
                        raise ValueError(f"packet size {length} should be {pos - start}")
                    lines.append(f"  {offset:06x}  ff end_packet size={length}")
                    break
                else:
                    raise ValueError(f"unknown film opcode {op:#04x}")
            except (struct.error, ValueError) as error:
                reason = "truncated command" if isinstance(error, struct.error) else str(error)
                lines.append(f"  {offset:06x}  ! {reason}")
                return "\n".join(lines) + "\n", [f"{offset:#06x}: {reason}"]
            lines.append(f"  {offset:06x}  {op:02x} " + " ".join(fields))
    lines.append(f"{pos:06x}  ! missing end_film")
    return "\n".join(lines) + "\n", ["missing end_film"]


def convert_pilot(data: bytes, filename: str) -> str | None:
    if len(data) != 210:
        return None
    real = data[:31].split(b"\0")[0].decode("latin-1")
    count = data[31]
    if count > 40:
        return None
    nicknames = ["Ace", "Porkins", "Stunty", "Weasel", "Wolverine",
                 "Killer", "Bailout", "Cobra", "Ladyhawk"]
    lines = [f"pilot file {filename}", f"real name: {real}",
             f"contest records: {count}"]
    lines.append("standings:")
    for index, name in enumerate(nicknames):
        value = struct.unpack_from("<H", data, 32 + index * 2)[0]
        lines.append(f"  {name}: {value}")
    lines.append("scenes:")
    for index in range(count):
        scene = data[50 + index * 4]
        state = data[51 + index * 4]
        dollars = struct.unpack_from("<h", data, 52 + index * 4)[0]
        takes = state & 0x7F
        done = "finished" if state & 0x80 else "open"
        lines.append(f"  scene {scene}: {done}, takes {takes}, ${dollars}")
    return "\n".join(lines) + "\n"


def convert_game_cfg(data: bytes) -> str | None:
    if len(data) < 1:
        return None
    devices = {0: "joystick", 1: "mouse", 2: "keyboard",
               3: "joystick with throttle"}
    device = devices.get(data[0], f"unknown ({data[0]})")
    rest = " ".join(f"{byte:02x}" for byte in data[1:])
    return f"flight control: {device}\nstored option bytes: {rest}\n"


def convert_game_var(data: bytes) -> str | None:
    if len(data) != 28:
        return None
    words = struct.unpack_from("<14H", data, 0)
    lines = ["GAME.VAR", f"leading words: {' '.join(f'{word:04x}' for word in words[:6])}",
             f"X min {words[6]}  center {words[7]}  max {words[8]}",
             f"Y min {words[9]}  center {words[10]}  max {words[11]}",
             f"throttle full {words[12]}  idle {words[13]}"]
    return "\n".join(lines) + "\n"


def convert_install_cfg(data: bytes) -> str:
    strings = []
    index = 0
    while index < len(data):
        end = data.find(b"\0", index)
        if end < 0:
            break
        chunk = data[index:end]
        if len(chunk) >= 4 and all(32 <= byte < 127 for byte in chunk):
            strings.append(chunk.decode("latin-1"))
        index = end + 1
    lines = ["INSTALL.CFG counted script. Text entries:"]
    lines.extend(f"  {text}" for text in strings)
    return "\n".join(lines) + "\n"


def convert_scenes(data: bytes) -> str:
    lines = []
    if data and data[0] <= 3:
        lines.append(f"leading byte: {data[0]}")
        rest = data[1:]
    else:
        rest = data
    for part in rest.split(b"\0"):
        if len(part) >= 2 and all(32 <= byte < 127 or byte in (9, 10, 13)
                                  for byte in part):
            lines.append(part.decode("latin-1"))
        elif part:
            break
    if not lines:
        return ""
    return "\n".join(lines) + "\n"


# The manual's editable sounds are 11 kHz 8-bit mono. The player keeps
# that rate. A 0x02 cue is not raw samples: STUNT.EXE decodes it with
# the nibble codec at image 0x2ac61 (two samples per byte, plus escapes).
# These 16 rows are the signed deltas at CS:0x166. Nibble 0 is an escape,
# not a delta. The predictor starts at 0x80, which is unsigned silence.
DELTA_ROWS = (
    (0, -7, -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 6, 7),
    (0, -10, -8, -6, -5, -3, -2, -1, 0, 1, 2, 3, 5, 6, 8, 10),
    (0, -16, -13, -10, -8, -6, -4, -2, 0, 2, 4, 6, 8, 10, 13, 16),
    (0, -22, -18, -14, -11, -8, -5, -2, 0, 2, 5, 8, 11, 14, 18, 22),
    (0, -29, -24, -19, -14, -10, -6, -3, 0, 3, 6, 10, 14, 19, 24, 29),
    (0, -36, -29, -23, -17, -12, -8, -4, 0, 4, 8, 12, 17, 23, 29, 36),
    (0, -43, -35, -28, -21, -15, -9, -4, 0, 4, 9, 15, 21, 28, 35, 43),
    (0, -51, -41, -33, -25, -18, -11, -5, 0, 5, 11, 17, 24, 32, 41, 50),
    (0, -59, -48, -38, -29, -20, -13, -6, 0, 6, 13, 20, 28, 37, 47, 58),
    (0, -67, -54, -43, -33, -23, -15, -7, 0, 7, 15, 23, 33, 43, 54, 67),
    (0, -76, -62, -49, -37, -26, -17, -8, 0, 8, 17, 26, 37, 49, 62, 76),
    (0, -86, -70, -55, -42, -30, -19, -9, 0, 9, 19, 29, 41, 54, 69, 85),
    (0, -95, -77, -61, -46, -33, -21, -10, 0, 10, 21, 33, 46, 61, 77, 95),
    (0, -106, -86, -68, -52, -37, -23, -11, 0, 11, 23, 36, 51, 67, 85, 105),
    (0, -117, -95, -75, -57, -40, -26, -12, 0, 12, 25, 40, 56, 74, 94, 116),
    (0, -128, -104, -82, -62, -44, -28, -13, 0, 13, 28, 44, 62, 81, 103, 127),
)
# DSP command 0x40 is sent once with time constant 0xB8, so the DMA
# clock is 1000000/72 Hz. The mixer then writes each voice sample twice
# (the sample, and the average with the previous one), so a cue plays
# at half that rate.
SAMPLE_RATE = 1_000_000 // 72 // 2


def decode_adpcm(data: bytes) -> bytes:
    """Decode one 0x02 cue the way the Sound Blaster filler does.

    A byte with two nonzero nibbles is two deltas. A high nibble of 0
    selects a delta row (the low nibble) and emits nothing. A low nibble
    of 0 emits the high nibble, then takes the next byte as a new row in
    its high nibble and a delta in its low nibble. A 0x00 byte followed
    by a byte whose high nibble is also 0 ends the cue.
    """
    row = 0
    predictor = 0x80
    pos = 0
    samples = bytearray()

    def emit(nibble: int) -> None:
        nonlocal predictor
        predictor = (predictor + DELTA_ROWS[row][nibble]) & 0xFF
        samples.append(predictor)

    while pos < len(data):
        byte = data[pos]
        pos += 1
        if byte >> 4 == 0:
            low = byte & 0x0F
            if low == 0:
                if pos >= len(data):
                    break
                nxt = data[pos]
                pos += 1
                if nxt & 0xF0 == 0:
                    break
                pos -= 1
                row = 0
            else:
                row = low
            continue
        emit(byte >> 4)
        pending = byte
        while True:
            low = pending & 0x0F
            if low != 0:
                emit(low)
                break
            if pos >= len(data):
                return bytes(samples)
            pending = data[pos]
            pos += 1
            if pending == 0:
                return bytes(samples)
            row = pending >> 4
    return bytes(samples)


# A 0x01 cue is the granular codec of the Sound Blaster driver (driver
# segment 399e in the original release, handlers 1003 and 1572). Each
# code is an absolute level from one of 16 tables (CS:1d03 for 3-bit,
# CS:1d83 for 4-bit); the block's first nibble picks the table.
GRAIN_LEVELS3 = (
    (128, 125, 126, 127, 128, 129, 130, 131),
    (128, 124, 125, 127, 128, 129, 131, 132),
    (128, 123, 125, 126, 128, 130, 131, 133),
    (128, 122, 124, 126, 128, 130, 132, 134),
    (128, 120, 123, 125, 128, 131, 133, 136),
    (128, 118, 121, 125, 128, 131, 135, 138),
    (128, 115, 119, 124, 128, 132, 137, 141),
    (128, 111, 117, 122, 128, 134, 139, 145),
    (128, 106, 113, 121, 128, 135, 143, 150),
    (128, 100, 109, 119, 128, 137, 147, 156),
    (128, 92, 104, 116, 128, 140, 152, 164),
    (128, 81, 97, 112, 128, 144, 159, 175),
    (128, 68, 88, 108, 128, 148, 168, 188),
    (128, 51, 77, 102, 128, 154, 179, 205),
    (128, 29, 62, 95, 128, 161, 194, 227),
    (128, 1, 43, 86, 128, 170, 213, 255),
)
GRAIN_LEVELS4 = (
    (128, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135),
    (128, 120, 121, 122, 123, 124, 126, 127, 128, 129, 130, 132, 133, 134, 135, 136),
    (128, 118, 119, 121, 122, 124, 125, 127, 128, 129, 131, 132, 134, 135, 137, 138),
    (128, 116, 117, 119, 121, 123, 124, 126, 128, 130, 132, 133, 135, 137, 139, 140),
    (128, 113, 115, 117, 119, 122, 124, 126, 128, 130, 132, 134, 137, 139, 141, 143),
    (128, 110, 112, 115, 117, 120, 123, 125, 128, 131, 133, 136, 139, 141, 144, 146),
    (128, 106, 109, 112, 115, 118, 122, 125, 128, 131, 134, 138, 141, 144, 147, 150),
    (128, 101, 105, 109, 113, 116, 120, 124, 128, 132, 136, 140, 143, 147, 151, 155),
    (128, 95, 100, 105, 109, 114, 119, 123, 128, 133, 137, 142, 147, 151, 156, 161),
    (128, 88, 94, 100, 105, 111, 117, 122, 128, 134, 139, 145, 151, 156, 162, 168),
    (128, 80, 87, 93, 100, 107, 114, 121, 128, 135, 142, 149, 156, 163, 169, 176),
    (128, 69, 78, 86, 94, 103, 111, 120, 128, 136, 145, 153, 162, 170, 178, 187),
    (128, 57, 67, 77, 87, 98, 108, 118, 128, 138, 148, 158, 169, 179, 189, 199),
    (128, 42, 54, 66, 79, 91, 103, 116, 128, 140, 153, 165, 177, 190, 202, 214),
    (128, 23, 38, 53, 68, 83, 98, 113, 128, 143, 158, 173, 188, 203, 218, 233),
    (128, 1, 19, 37, 55, 74, 92, 110, 128, 146, 164, 182, 201, 219, 237, 255),
)
# Command bits 4-6 select the block coding: (bytes per block, code
# width, codes per block). 0x00 is plain bytes ending at a zero byte.
# 0x50 (5-bit codes) exists in the driver but no shipped cue uses it.
GRAIN_CODINGS = {0x00: (20, 8, 0), 0x30: (8, 3, 20), 0x40: (10, 4, 19)}


def grain_segment(data: bytes, pos: int, coding: int, out: bytearray) -> int:
    """Decode blocks from pos up to a zero code; return the next position.

    Codes are read LSB first after the block's table nibble. The
    returned position is the byte after the one holding the last bit
    of the zero code, which is where the driver leaves its pointer.
    """
    _, width, codes = GRAIN_CODINGS[coding]
    if width == 8:
        while pos < len(data):
            byte = data[pos]
            pos += 1
            if byte == 0:
                break
            out.append(byte)
        return pos
    tables = GRAIN_LEVELS3 if width == 3 else GRAIN_LEVELS4
    mask = (1 << width) - 1
    while pos < len(data):
        levels = tables[data[pos] & 0x0F]
        bit = pos * 8 + 4
        for _ in range(codes):
            end = bit + width
            if end > len(data) * 8:
                return len(data)
            word = int.from_bytes(data[bit // 8:(end + 7) // 8], "little")
            code = (word >> (bit % 8)) & mask
            if code == 0:
                return (end + 7) // 8
            out.append(levels[code])
            bit = end
        pos = bit // 8
    return pos


def grain_entries(data: bytes):
    if len(data) < 9 or data[0] != 1:
        raise ValueError("invalid granular header")
    count, = struct.unpack_from("<I", data, 1)
    if not count or 5 + 4 * count > len(data):
        raise ValueError("invalid granular entry table")
    return (offset + 1 for offset, in struct.iter_unpack("<I", data[5:5 + 4 * count]))


def grain_commands(data: bytes, pos: int):
    lengths = (1, 2, 4, 5, 5, 0, 2, 1)
    while pos < len(data):
        length = lengths[data[pos] & 7]
        if not length:
            raise ValueError(f"{pos:#x}: unsupported grain pitch table command")
        if pos + length > len(data):
            raise ValueError(f"{pos:#x}: truncated grain command")
        command = data[pos:pos + length]
        yield pos, command
        if command[0] & 8:
            return
        pos += length
    raise ValueError(f"{pos:#x}: missing end of grain command list")


def grain_listing(data: bytes) -> tuple[str, list[str]]:
    names = ("nop", "silence", "play", "loop_grains", "loop_sequential", "", "nop", "nop")
    lines = ["Granular sound cue. Offsets and command bytes are hexadecimal."]
    errors = []
    try:
        for index, start in enumerate(grain_entries(data)):
            lines.append(f"\nEntry {index} at {start:#x}")
            for offset, command in grain_commands(data, start):
                op = command[0] & 7
                fields = [names[op]]
                if op == 1:
                    samples = 0x10000 - ((0xF0 | command[0] >> 4) << 8 | command[1])
                    fields.append(f"samples={samples}")
                elif op in (2, 3, 4):
                    block = 1 + (int.from_bytes(command[1:4], "little") & 0x7FFFF)
                    fields.extend((f"block={block:#x}", f"coding={command[0] & 0x70:#04x}"))
                    if op in (3, 4):
                        rounds = 32 - (command[3] >> 3)
                        grains = 8 - ((command[4] >> 2) & 7) + (command[4] & 3) / 4
                        fields.extend((f"rounds={rounds}", f"grains_per_round={grains:g}"))
                        if op == 3:
                            fields.append(f"group_size={(command[4] >> 5) + 1}")
                if command[0] & 8:
                    fields.append("end")
                lines.append(f"{offset:06x}  {command.hex(' '):14} " + " ".join(fields))
    except ValueError as error:
        lines.append(f"! {error}")
        errors.append(str(error))
    return "\n".join(lines) + "\n", errors


def decode_granular(data: bytes) -> bytes | None:
    """Decode a 0x01 cue the way the Sound Blaster driver plays entry 0.

    After the type byte: a u32 entry count and u32 offsets, relative to
    the byte after the type, of command lists. A command's low three
    bits are the operation, bit 3 ends the list, and bits 4-6 pick the
    block coding:

    0, 7  no operation (1 byte)
    1     silence: 2 bytes, 0x10000 - (0xF000 | (b0 >> 4) << 8 | b1)
          samples of 0x80
    2     play the blocks at a 19-bit offset once (4 bytes)
    3     loop grains (5 bytes): bytes 3 and 4 give the round count
          32 - (b3 >> 3), the group size (b4 >> 5) + 1, and a per-round
          grain count of 8 - ((b4 >> 2) & 7) plus the carry of a
          fraction (b4 & 3) << 6 added each round. A round plays that
          many fixed-stride grains, cycling through the group, and the
          next round starts where the last grain ended.
    4     like 3, but the grains run on without cycling
    6     no operation (2 bytes)

    Operation 5 (grains spaced by a pitch table) is not used by any
    shipped cue and returns None, like the 5-bit coding.
    """
    out = bytearray()
    try:
        for _, command in grain_commands(data, next(grain_entries(data))):
            op = command[0] & 7
            coding = command[0] & 0x70
            if op == 1:
                value = (0xF0 | command[0] >> 4) << 8 | command[1]
                out.extend(b"\x80" * (0x10000 - value))
            elif op in (2, 3, 4):
                if coding not in GRAIN_CODINGS:
                    return None
                start = 1 + (int.from_bytes(command[1:4], "little") & 0x7FFFF)
                if op == 2:
                    grain_segment(data, start, coding, out)
                    continue
                rounds = 32 - (command[3] >> 3)
                group = command[4] >> 5
                fraction = (command[4] & 3) << 6
                whole = 8 - ((command[4] >> 2) & 7)
                stride = GRAIN_CODINGS[coding][0]
                carry = 0
                for _ in range(rounds):
                    carry += fraction
                    grains = whole + (carry >> 8)
                    carry &= 0xFF
                    index = 0
                    for _ in range(grains):
                        if op == 3:
                            end = grain_segment(data, start + index * stride, coding, out)
                            index = 0 if index >= group else index + 1
                        else:
                            start = end = grain_segment(data, start, coding, out)
                    start = end
    except ValueError:
        return None
    return bytes(out)


# A 0x04 cue (.ZCR) drives the PC speaker from the timer interrupt
# (STUNT.EXE 1000:a457). Each byte toggles the speaker (port 61h bit 1)
# and reprograms PIT channel 0 so the next interrupt comes byte * 16
# ticks later. A zero byte waits 0x1000 ticks without a toggle.
PIT_HZ = 1_193_182
SPEAKER_RATE = 22050


def decode_speaker(data: bytes) -> bytes | None:
    """Render a 0x04 cue as unsigned 8-bit PCM at SPEAKER_RATE.

    Each output sample is the average speaker level over its span, so
    the square wave is box filtered rather than aliased.
    """
    if len(data) < 2 or data[0] != 4:
        return None
    edges = []
    level = -1
    ticks = 0
    for byte in data[1:]:
        if byte:
            level = -level
        period = byte * 16 if byte else 0x1000
        edges.append((ticks, ticks + period, level))
        ticks += period
    length = ticks * SPEAKER_RATE // PIT_HZ + 1
    sums = [0.0] * length
    for start, end, level in edges:
        first = start * SPEAKER_RATE / PIT_HZ
        last = end * SPEAKER_RATE / PIT_HZ
        index = int(first)
        while index < last and index < length:
            overlap = min(last, index + 1) - max(first, index)
            sums[index] += overlap * level
            index += 1
    return bytes(max(0, min(255, round(0x80 + 0x50 * value))) for value in sums)


def write_wav(path: Path, samples: bytes, rate: int) -> None:
    header = struct.pack("<4sI4s4sIHHIIHH4sI",
                         b"RIFF", 36 + len(samples), b"WAVE",
                         b"fmt ", 16, 1, 1, rate, rate, 1, 8,
                         b"data", len(samples))
    path.write_bytes(header + samples)


def pcm_samples(data: bytes, suffix: str, archive: str) -> bytes | None:
    """Return unsigned 8-bit samples, or None when this is not digital audio.

    A 0x02 resource is the type byte followed by the nibble stream.
    The first stream byte is usually a row-select escape (high nibble
    0), which picks the initial delta row. Skipping it leaves the
    predictor on row 0, so the clip integrates the wrong steps until
    the next row change and then stays off center, which wraps loud
    files. Engine loops in a .SMP bank start with 0x00 and then raw
    samples. A 0x01 resource, in a .SMP bank or .ESS music, is the
    granular codec. A one-byte resource is an empty slot.
    """
    audio = suffix in {".smp", ".ess"} or archive.upper() == "DIALOG"
    if not audio or len(data) <= 1:
        return None
    if data[0] == 2 and len(data) > 2:
        return decode_adpcm(data[1:])
    if data[0] == 1:
        return decode_granular(data)
    if suffix == ".smp" and data[0] == 0 and len(data) > 32:
        return data[1:]
    return None


def convert_voc(data: bytes, path: Path) -> bool:
    signature = b"Creative Voice File\x1a"
    if not data.startswith(signature) or len(data) < 26:
        return False
    offset = struct.unpack_from("<H", data, 20)[0]
    samples = bytearray()
    rate = None
    pos = offset
    while pos < len(data):
        kind = data[pos]
        pos += 1
        if kind == 0:
            break
        if pos + 3 > len(data):
            return False
        size = data[pos] | data[pos + 1] << 8 | data[pos + 2] << 16
        pos += 3
        block = data[pos:pos + size]
        pos += size
        if kind == 1 and len(block) >= 2:
            freq = block[0]
            codec = block[1]
            if codec != 0:
                return False
            rate = 1_000_000 // (256 - freq)
            samples.extend(block[2:])
        elif kind == 2:
            samples.extend(block)
        elif kind in (6, 7):
            continue
        else:
            return False
    if rate is None or not samples:
        return False
    write_wav(path, bytes(samples), rate)
    return True


def write_xmidi(data: bytes, path: Path) -> bool:
    if len(data) < 13 or data[0] != 3 or data[1:5] != b"FORM":
        return False
    path.write_bytes(data[1:])
    return True


def xmidi_streams(data: bytes):
    """Yield the EVNT chunks in the XMID forms of an IFF catalog."""
    pending = [(1, len(data), False)]
    while pending:
        pos, limit, sequence = pending.pop()
        if pos == limit:
            continue
        if limit - pos < 8:
            raise ValueError(f"{pos:#x}: truncated IFF chunk header")
        tag, size = struct.unpack_from(">4sI", data, pos)
        start = pos + 8
        end = start + size
        if end > limit:
            raise ValueError(f"{pos:#x}: truncated {tag!r} chunk")
        if end < limit:
            pending.append((end + (size & 1), limit, sequence))
        if tag in (b"FORM", b"CAT "):
            if size < 4:
                raise ValueError(f"{pos:#x}: missing IFF form type")
            pending.append((start + 4, end, tag == b"FORM" and
                            data[start:start + 4] == b"XMID"))
        elif tag == b"EVNT" and sequence:
            yield start, end


def xmidi_listing(data: bytes) -> tuple[str, list[str]]:
    """Disassemble Miles XMIDI events, including note durations."""
    # The EVNT layout is described at https://moddingwiki.shikadi.net/wiki/XMI_Format
    channel_ops = {
        8: ("note_off", "note velocity"), 9: ("note_on", "note velocity"),
        10: ("poly_pressure", "note pressure"), 11: ("control", "controller value"),
        12: ("program", "program"), 13: ("channel_pressure", "pressure"),
        14: ("pitch_bend", "lsb msb"),
    }
    meta_ops = {0x2F: "end_track", 0x51: "tempo", 0x58: "time_signature",
                0x59: "key_signature"}
    lines = ["XMIDI events. Offsets in the resource and status bytes are hexadecimal."]
    errors = []

    def take(count):
        nonlocal pos
        if pos + count > end:
            raise ValueError("truncated event")
        result = data[pos:pos + count]
        pos += count
        return result

    def vlq():
        value = 0
        for _ in range(4):
            byte, = take(1)
            value = (value << 7) | (byte & 0x7F)
            if byte < 0x80:
                return value
        raise ValueError("invalid variable-length value")

    try:
        for index, (pos, end) in enumerate(xmidi_streams(data)):
            lines.append(f"\nSequence {index}")
            tick = 0
            while pos < end:
                while pos < end and data[pos] < 0x80:
                    tick += data[pos]
                    pos += 1
                offset = pos
                try:
                    status, = take(1)
                    if status >> 4 in channel_ops:
                        name, operands = channel_ops[status >> 4]
                        labels = operands.split()
                        values = take(len(labels))
                        if any(value >= 0x80 for value in values):
                            raise ValueError("invalid channel operand")
                        fields = [name, f"channel={status & 15}"]
                        fields.extend(f"{label}={value}" for label, value in zip(labels, values))
                        if status >> 4 == 9:
                            fields.append(f"duration={vlq()}")
                    elif status in (0xF0, 0xF7):
                        fields = ["system_exclusive", take(vlq()).hex(" ")]
                    elif status == 0xFF:
                        kind, = take(1)
                        payload = take(vlq())
                        fields = [meta_ops.get(kind, "meta"), f"type={kind:#04x}",
                                  payload.hex(" ")]
                    else:
                        raise ValueError(f"unknown status {status:#04x}")
                    lines.append(f"{offset:06x}  {status:02x} tick={tick} " + " ".join(fields))
                    if status == 0xFF and kind == 0x2F:
                        # Some shipped EVNT chunks include an alignment byte.
                        break
                except ValueError as error:
                    errors.append(f"{offset:#06x}: {error}")
                    lines.append(f"{offset:06x}  ! {error}")
                    break
        if len(lines) == 1:
            raise ValueError("missing XMIDI event stream")
    except ValueError as error:
        lines.append(f"! {error}")
        errors.append(str(error))
    return "\n".join(line.rstrip() for line in lines) + "\n", errors


# Bytecode stubs in segment 1f59 are opcode * 9. See docs/formats/res.txt.
_MODEL_OP = {opcode * 9: opcode for opcode in range(108)}


def _i16(value: int) -> int:
    value &= 0xFFFF
    return value - 0x10000 if value >= 0x8000 else value


def _obj(value: int) -> int:
    """Scale one file coordinate the way an identity object matrix does.

    The matrix is 1.15 fixed point. A 1 on the diagonal is 0x8000, and
    the generator keeps the high word, which is an arithmetic shift by 1.
    """
    return _i16(value) >> 1


def _word(data: bytes, offset: int) -> int | None:
    if offset < 0 or offset + 2 > len(data) or offset & 1:
        return None
    return struct.unpack_from("<H", data, offset)[0]


# Operand layouts from the renderer walk and docs/formats/res.txt.
# Entries contain a mnemonic and operand labels. Variable-length tails
# are decoded below; names stay numeric where the operation is unknown.
MODEL_OPS = {
    0: ("zero_vector", ""), 1: ("load_vector", "slot"), 2: ("store_vector", "slot"),
    3: ("average_vector", "slot"), 4: ("add_vector", "slot"),
    5: ("subtract_vector", "slot"), 6: ("negate_vector", ""),
    7: ("shift_left", "bits"), 8: ("shift_right", "bits"),
    9: ("translate_slots", "count dest src"), 10: ("negate_slots", "count dest src"),
    11: ("generate", "kind"), 12: ("op_12", ""),
    13: ("points", "count dest"), 14: ("push_translation", ""),
    15: ("pop_translation", ""), 16: ("translate", "slot"), 17: ("op_17", "arg1 arg2"),
    18: ("line_start", "slot"), 19: ("line_unclipped", "slot"),
    20: ("line_color", "color"), 21: ("line", "slot"), 23: ("op_23", "arg"),
    24: ("op_24", ""), 25: ("op_25", ""), 26: ("polygon", "count"),
    27: ("polygon_alt", "count"), 28: ("view_disc", "slot radius"),
    29: ("ellipse", "arg1 arg2"), 30: ("axis_disc", "center radius axis"),
    33: ("polygon_color", "color"), 34: ("op_34", "first count"),
    36: ("flat_shade", "normal color"), 37: ("flat_shade_negated", "normal color"),
    38: ("normals", "first count"), 39: ("op_39", "first count"),
    40: ("gouraud_polygon", "count"), 42: ("branch_facing", "flag disp"),
    43: ("branch_facing_alt", "flag disp"), 44: ("call_pair", "disp disp arg"),
    45: ("return", ""), 46: ("jump", "disp"), 47: ("call", "disp"),
    48: ("op_48", "first count"), 49: ("facing_flags", "first count"),
    50: ("op_50", "first count"), 53: ("rotate_y", "selector"),
    54: ("push_matrix", ""), 55: ("pop_matrix", ""),
    56: ("animated_billboard", "slot scale selector count"),
    62: ("live_points", "dest count"), 77: ("flat_shade_shift2", "normal color"),
    78: ("gouraud_polygon_shift2", "count"), 80: ("point", "slot"),
    81: ("view_square", "slot radius"), 82: ("rotate_x", "selector"),
    83: ("rotate_z", "selector"), 84: ("branch_param_le", "selector threshold disp"),
    85: ("branch_param_ge", "selector threshold disp"),
    88: ("branch_depth", "slot threshold disp"), 90: ("billboard", "slot scale key"),
}


def model_listing(data: bytes) -> tuple[str, list[str]]:
    """Disassemble every branch and call without executing geometry."""
    instructions = {}
    pending = [0x0A]
    errors = []

    def words(offset, count):
        return struct.unpack_from(f"<{count}H", data, offset)

    while pending:
        ip = pending.pop()
        if ip in instructions:
            continue
        try:
            if ip < 0x0A or ip & 1 or ip + 2 > len(data):
                raise ValueError("invalid instruction address")
            raw, = words(ip, 1)
            opcode = _MODEL_OP.get(raw)
            if opcode not in MODEL_OPS:
                raise ValueError(f"unknown model opcode (stub {raw:#06x})")
            name, layout = MODEL_OPS[opcode]
            labels = layout.split()
            args = words(ip + 2, len(labels))
            end = ip + 2 + 2 * len(args)
            fields, targets, extra = [], [], []
            for index, (label, value) in enumerate(zip(labels, args)):
                if label == "disp":
                    target = ip + 2 + 2 * index + _i16(value)
                    targets.append(target)
                    fields.append(f"target=0x{target:04x}")
                else:
                    fields.append(f"{label}={value:#06x}")

            if opcode == 11:
                layout = {0: "box x y z dest", 2: "xz_quad x z dest",
                          4: "scene_object id", 6: "sine_curve",
                          8: "xy_quad x y dest"}.get(args[0])
                if layout is None:
                    raise ValueError(f"unknown generator kind {args[0]}")
                generator, *labels = layout.split()
                fields.append(generator)
                extra = words(end, len(labels))
                fields.extend(f"{label}={value:#06x}" for label, value in zip(labels, extra))
            elif opcode in (13, 34, 38, 39, 48, 49, 50):
                count = args[0] if opcode == 13 else args[1]
                extra = words(end, 3 * count)
                values = tuple(map(_i16, extra)) if opcode in (13, 38) else extra
                fields.extend(str(values[i:i + 3]) for i in range(0, len(values), 3))
            elif opcode in (26, 27, 40, 78):
                count = args[0]
                extra = words(end, count)
                fields.append("slots=" + ",".join(f"{value:#06x}" for value in extra))
                if opcode in (40, 78):
                    header, = words(end + 2 * count, 1)
                    normals = words(end + 2 * (count + 1), header & 15)
                    extra += (header,) + normals
                    fields.append(f"color={header >> 8:#04x}")
                    fields.append("normals=" + ",".join(f"{value:#06x}" for value in normals))
            elif opcode in (56, 62):
                extra = words(end, args[-1])
                label = "frames" if opcode == 56 else "pointers"
                fields.append(label + "=" + ",".join(f"{value:#06x}" for value in extra))

            end += 2 * len(extra)
            instructions[ip] = f"{ip:04x}  {opcode:3d}  {name} " + " ".join(fields)
            pending.extend(targets)
            if opcode not in (45, 46):
                pending.append(end)
        except (ValueError, struct.error) as error:
            reason = str(error) if isinstance(error, ValueError) else "truncated instruction"
            errors.append(f"{ip:#06x}: {reason}")
            instructions[ip] = f"{ip:04x}  ! {reason}"
    lines = ["3D model program. Offsets are hexadecimal and opcodes are decimal.",
             f"Header: {data[:10].hex(' ')}", ""]
    lines.extend(instructions[ip].rstrip() for ip in sorted(instructions))
    return "\n".join(lines) + "\n", errors


def _disc_polygon(center, axis, radius: int, steps: int = 32):
    """Tessellate a disc of the given radius about center, normal axis."""
    cx, cy, cz = center
    ax, ay, az = (float(part) for part in axis)
    length = math.sqrt(ax * ax + ay * ay + az * az)
    if length < 1 or radius < 1:
        return None
    ax, ay, az = ax / length, ay / length, az / length
    hx, hy, hz = (1.0, 0.0, 0.0) if abs(ax) < 0.9 else (0.0, 1.0, 0.0)
    ux = ay * hz - az * hy
    uy = az * hx - ax * hz
    uz = ax * hy - ay * hx
    ulen = math.sqrt(ux * ux + uy * uy + uz * uz)
    ux, uy, uz = ux / ulen, uy / ulen, uz / ulen
    vx = ay * uz - az * uy
    vy = az * ux - ax * uz
    vz = ax * uy - ay * ux
    points = []
    for index in range(steps):
        angle = 2 * math.pi * index / steps
        cosine, sine = math.cos(angle), math.sin(angle)
        points.append((
            int(round(cx + radius * (cosine * ux + sine * vx))),
            int(round(cy + radius * (cosine * uy + sine * vy))),
            int(round(cz + radius * (cosine * uz + sine * vz))),
        ))
    return tuple(points)


def model_polygons(data: bytes) -> tuple[list, list, list, list]:
    """Run a 3D object program.

    Returns (polygons, sprites, points, gaps). A polygon is
    (color, vertices). A sprite is (FASTSPR index, x, y, z, side).
    A point is (color, (x, y, z)). gaps names opcodes and generators
    the walk did not fully decode. An empty polygon list means the
    resource is not a mesh, or it drew nothing.
    Facing tests are exclusive. Each side starts from the slots at the
    test and stops where the sides meet, so the rest of the program
    runs once. A push before the test is popped in that shared tail.
    The side that actually runs the tail is the one whose translation
    is kept; the other side stops on the visited tail and still has
    the unpopped translation. The depth test (opcode 88) keeps the
    near, detailed side.
    A box generator writes eight corners: the negations of the first
    pair sit six records later, and the negations of the next pair sit
    two records later. Generator and point-list coordinates are stored
    after the 1.15 object matrix, which halves them for an unrotated
    object. The later vector ops then stay inside 16 bits.
    """
    if len(data) < 16 or struct.unpack_from("<H", data, 0)[0] != 0x000C:
        return [], [], [], []
    polygons = []
    points = []
    sprites = []
    gaps = []
    steps = [0]

    def run(ip: int, bx: int, dx: int, bp: int, tx: int, ty: int, tz: int,
            saved: tuple, slots: dict, seen: set, color: list,
            ink: list) -> tuple:
        def get(slot):
            if slot is None:
                return (0, 0, 0)
            return slots.get(slot, (0, 0, 0))

        def put(slot, point) -> None:
            if slot is None:
                return
            slots[slot] = tuple(_i16(part) for part in point)

        def put_many(dest, points) -> None:
            if dest is None:
                return
            for index, point in enumerate(points):
                if point is not None:
                    put(dest + 12 * index, point)

        def abort(reason: str):
            if reason not in gaps:
                gaps.append(reason)
            return (tx, ty, tz, saved)

        def gap(reason: str) -> None:
            if reason not in gaps:
                gaps.append(reason)

        def object_radius(word: int) -> int:
            # Default flight zoom stores 0x7FFF in [8070]. A radius word
            # then projects like a coordinate of this length.
            return abs(_i16(word)) * 0x7FFF // 65536

        def add_disc(center, axis, radius: int, face: int) -> None:
            # A zero axis is a disc facing the default camera, in the
            # file's x/y plane. A zero radius is the point form.
            if radius < 1:
                points.append((face & 0xFF, center))
                return
            if axis == (0, 0, 0):
                axis = (0, 0, 1)
            outline = _disc_polygon(center, axis, radius)
            if outline is not None and len(set(outline)) >= 3:
                polygons.append((face & 0xFF, outline))

        while steps[0] < 120000:
            state = (ip, bx, dx, bp, tx, ty, tz)
            if state in seen:
                return (tx, ty, tz, saved)
            word = _word(data, ip)
            opcode = _MODEL_OP.get(word) if word is not None else None
            if opcode is None:
                return abort(f"unknown word at {ip:#x}")
            seen.add(state)
            steps[0] += 1
            ip += 2
            if opcode == 0:
                bx = dx = bp = 0
                continue
            if opcode == 1:
                bx, dx, bp = get(_word(data, ip))
                ip += 2
                continue
            if opcode == 2:
                put(_word(data, ip), (bx, dx, bp))
                ip += 2
                continue
            if opcode == 3:
                x, y, z = get(_word(data, ip))
                ip += 2
                # Average is a 16-bit add, then an arithmetic shift.
                bx, dx, bp = (_i16(bx + x) >> 1, _i16(dx + y) >> 1,
                              _i16(bp + z) >> 1)
                continue
            if opcode == 4:
                x, y, z = get(_word(data, ip))
                ip += 2
                bx, dx, bp = _i16(bx + x), _i16(dx + y), _i16(bp + z)
                continue
            if opcode == 5:
                x, y, z = get(_word(data, ip))
                ip += 2
                bx, dx, bp = _i16(bx - x), _i16(dx - y), _i16(bp - z)
                continue
            if opcode == 6:
                bx, dx, bp = _i16(-bx), _i16(-dx), _i16(-bp)
                continue
            if opcode == 7:
                shift = _word(data, ip)
                if shift is None:
                    return abort("truncated program")
                shift &= 31
                ip += 2
                bx, dx, bp = (_i16(bx << shift), _i16(dx << shift),
                              _i16(bp << shift))
                continue
            if opcode == 8:
                shift = _word(data, ip)
                if shift is None:
                    return abort("truncated program")
                shift &= 31
                ip += 2
                bx, dx, bp = bx >> shift, dx >> shift, bp >> shift
                continue
            if opcode == 9 or opcode == 10:
                count = _word(data, ip)
                dest = _word(data, ip + 2)
                src = _word(data, ip + 4)
                ip += 6
                if count is None or dest is None or src is None or count > 400:
                    return abort("truncated program")
                for index in range(count):
                    x, y, z = get(src + 12 * index)
                    if opcode == 10:
                        put(dest + 12 * index, (-x, -y, -z))
                    else:
                        put(dest + 12 * index, (x + bx, y + dx, z + bp))
                continue
            if opcode == 11:
                kind = _word(data, ip)
                ip += 2
                if kind == 0:
                    parts = [_word(data, ip + off) for off in (0, 2, 4, 6)]
                    ip += 8
                    if None in parts:
                        return abort("truncated program")
                    x, y, z = (_obj(part) for part in parts[:3])
                    # Negations of 0 and 1 land six records later.
                    # Negations of 2 and 3 land two records later.
                    put_many(parts[3], [
                        (x, y, -z), (x, y, z), (-x, y, z), (-x, y, -z),
                        (x, -y, -z), (x, -y, z), (-x, -y, z), (-x, -y, -z),
                    ])
                elif kind == 2:
                    parts = [_word(data, ip + off) for off in (0, 2, 4)]
                    ip += 6
                    if None in parts:
                        return abort("truncated program")
                    a, c = _obj(parts[0]), _obj(parts[1])
                    put_many(parts[2], ((a, 0, -c), (a, 0, c),
                                        (-a, 0, c), (-a, 0, -c)))
                elif kind == 4:
                    # One word names a live scene object. It has no
                    # vertices in this resource.
                    ip += 2
                elif kind == 6:
                    # Sine-table curve. It consumes no words after the kind.
                    gap("opcode 11 kind 6 curve")
                elif kind == 8:
                    parts = [_word(data, ip + off) for off in (0, 2, 4)]
                    ip += 6
                    if None in parts:
                        return abort("truncated program")
                    a, c = _obj(parts[0]), _obj(parts[1])
                    put_many(parts[2], ((a, c, 0), (-a, c, 0),
                                        (-a, -c, 0), (a, -c, 0)))
                else:
                    return abort(f"opcode 11 kind {kind}")
                continue
            if opcode == 13:
                count = _word(data, ip)
                dest = _word(data, ip + 2)
                ip += 4
                if (not count or dest is None or count > 400
                        or ip + 6 * count > len(data)):
                    return abort("truncated program")
                for index in range(count):
                    x, y, z = struct.unpack_from("<hhh", data, ip)
                    put(dest + 12 * index, (_obj(x), _obj(y), _obj(z)))
                    ip += 6
                continue
            if opcode == 14:
                saved = saved + ((tx, ty, tz),)
                continue
            if opcode == 15:
                if saved:
                    tx, ty, tz = saved[-1]
                    saved = saved[:-1]
                continue
            if opcode == 16:
                x, y, z = get(_word(data, ip))
                ip += 2
                tx, ty, tz = _i16(tx + x), _i16(ty + y), _i16(tz + z)
                continue
            if opcode == 17:
                ip += 4
                continue
            if opcode in (26, 27, 40, 78):
                count = _word(data, ip)
                ip += 2
                if not count or count > 24 or ip + 2 * count > len(data):
                    return abort("truncated program")
                vertices = []
                for _ in range(count):
                    slot = _word(data, ip)
                    ip += 2
                    x, y, z = get(slot)
                    vertices.append((_i16(x + tx), _i16(y + ty), _i16(z + tz)))
                face = color[0]
                if opcode in (40, 78):
                    header = _word(data, ip)
                    if header is None:
                        return abort("truncated program")
                    # High byte is the base color. The low nibble counts
                    # extra words the shaded fill skips.
                    face = header >> 8
                    ip += 2 + 2 * (header & 15)
                if len(set(vertices)) >= 3:
                    polygons.append((face & 0xFF, tuple(vertices)))
                continue
            if opcode == 28:
                # Screen-facing disc: a slot and a radius. The game draws
                # it in the view plane, which is x/y when the camera
                # looks along +Z. A zero radius is one pixel.
                slot = _word(data, ip)
                radius_word = _word(data, ip + 2)
                ip += 4
                if slot is None or radius_word is None:
                    return abort("opcode 28 truncated")
                x, y, z = get(slot)
                add_disc((_i16(x + tx), _i16(y + ty), _i16(z + tz)),
                         (0, 0, 1), object_radius(radius_word), color[0])
                continue
            if opcode == 29:
                # The other ellipse. Two words, then a rasterizer that
                # reads parameters already stored in the data segment.
                gap("opcode 29 ellipse")
                ip += 4
                continue
            if opcode == 30:
                # Center slot, radius, axis slot. The radius is projected
                # like a coordinate: at the default flight zoom, where
                # [8070] is 0x7FFF, the object-space radius is
                # radius * 0x7FFF / 65536. The disc is perpendicular to
                # the vector from the center slot to the axis slot.
                center_slot = _word(data, ip)
                radius_word = _word(data, ip + 2)
                axis_slot = _word(data, ip + 4)
                ip += 6
                if center_slot is None or radius_word is None or axis_slot is None:
                    return abort("opcode 30 truncated")
                x, y, z = get(center_slot)
                ax, ay, az = get(axis_slot)
                center = (_i16(x + tx), _i16(y + ty), _i16(z + tz))
                axis = (_i16(ax - x), _i16(ay - y), _i16(az - z))
                # 1e4e finds no ellipse for a zero axis, and 207c
                # returns without drawing.
                if axis != (0, 0, 0):
                    add_disc(center, axis, object_radius(radius_word), color[0])
                continue
            if opcode == 33:
                shade = _word(data, ip)
                if shade is None:
                    return abort("truncated program")
                color[0] = shade & 0xFF
                ip += 2
                continue
            if opcode in (36, 37, 77):
                # Flat shaded color. The second word's low byte is the
                # unlit ramp index. 37 negates the shade and 77 shifts
                # it by two; the export keeps the unlit base.
                shade = _word(data, ip + 2)
                if shade is None:
                    return abort("truncated program")
                color[0] = shade & 0xFF
                ip += 4
                continue
            if opcode in (48, 49, 50, 38, 34, 39):
                count = _word(data, ip + 2)
                if count is None or count > 800:
                    return abort("truncated program")
                ip += 4 + 6 * count
                continue
            if opcode in (56, 90):
                # The static export uses phase zero for opcode 56.
                slot = _word(data, ip)
                scale = _word(data, ip + 2)
                if slot is None or scale is None:
                    return abort("truncated billboard")
                if opcode == 56:
                    count = _word(data, ip + 6)
                    if count is None or ip + 8 + 2 * count > len(data):
                        return abort("truncated billboard frames")
                    sprite_id = _word(data, ip + 8) if count else None
                    ip += 8 + 2 * count
                else:
                    sprite_id = _word(data, ip + 4)
                    if sprite_id is None:
                        return abort("truncated billboard")
                    ip += 6
                if sprite_id is None or (sprite_id >> 8) != 0x1F:
                    continue
                x, y, z = get(slot)
                side = scale * 0x7FFF // 65536
                if side < 2:
                    continue
                sprites.append((sprite_id & 0xFF,
                                _i16(x + tx), _i16(y + ty), _i16(z + tz),
                                side))
                continue
            if opcode == 45:
                return (tx, ty, tz, saved)
            if opcode == 46:
                disp = _word(data, ip)
                if disp is None:
                    return abort("truncated program")
                ip = ip + _i16(disp)
                continue
            if opcode == 47:
                disp = _word(data, ip)
                if disp is None:
                    return abort("truncated program")
                tx, ty, tz, saved = run(
                    ip + _i16(disp), bx, dx, bp, tx, ty, tz, saved, slots,
                    seen, color, ink)
                ip += 2
                continue
            if opcode in (42, 43, 84, 85, 88):
                # 42 and 43 read one slot word. 84, 85, and 88 read two.
                skip = 2 if opcode in (42, 43) else 4
                disp = _word(data, ip + skip)
                if disp is None:
                    return abort("truncated program")
                taken = ip + skip + _i16(disp)
                other = ip + skip + 2
                if opcode == 88:
                    # Vertex z above the threshold is the far hull.
                    ip = taken
                    continue
                # The two sides meet again. Share the visited set so the
                # common tail runs once; give each side the slots from here.
                # A translation pushed before the test is popped in that
                # tail. The side that reaches the tail first runs the pop.
                # The other side stops on the visited pop and still holds
                # the pushed translation, so keep the shorter stack.
                snap = dict(slots)
                first = run(taken, bx, dx, bp, tx, ty, tz, saved,
                            dict(snap), seen, [color[0]], [ink[0]])
                second = run(other, bx, dx, bp, tx, ty, tz, saved, snap,
                             seen, [color[0]], [ink[0]])
                if len(second[3]) < len(first[3]):
                    return second
                return first
            if opcode == 44:
                first = _word(data, ip)
                second = _word(data, ip + 2)
                if first is None or second is None:
                    return abort("truncated program")
                tx, ty, tz, saved = run(
                    ip + _i16(first), bx, dx, bp, tx, ty, tz, saved, slots,
                    seen, color, ink)
                tx, ty, tz, saved = run(
                    ip + 2 + _i16(second), bx, dx, bp, tx, ty, tz, saved,
                    slots, seen, color, ink)
                ip += 6
                continue
            if opcode == 20:
                # Point color, stored at [41ea]. Opcode 80 reads it.
                shade = _word(data, ip)
                if shade is None:
                    return abort("truncated program")
                ink[0] = shade & 0xFF
                ip += 2
                continue
            if opcode == 62:
                # Slot, count, then one live-data pointer per count.
                # The points are filled when the scene runs.
                count = _word(data, ip + 2)
                if (count is None or count > 64
                        or ip + 4 + 2 * count > len(data)):
                    return abort("opcode 62 truncated")
                ip += 4 + 2 * count
                continue
            if opcode in (53, 82, 83):
                # One word selects a rotation. Angle 0 leaves the
                # object matrix as it is, which is this export.
                if _word(data, ip) is None:
                    return abort("truncated program")
                ip += 2
                continue
            if opcode in (54, 55):
                # 54 saves the object matrix and 55 restores it.
                continue
            if opcode == 81:
                # Slot and radius. A square in the view plane, centered
                # on the slot, half a side long. A zero radius is a point.
                slot = _word(data, ip)
                radius_word = _word(data, ip + 2)
                ip += 4
                if slot is None or radius_word is None:
                    return abort("opcode 81 truncated")
                x, y, z = get(slot)
                x, y, z = _i16(x + tx), _i16(y + ty), _i16(z + tz)
                radius = object_radius(radius_word)
                if radius < 1:
                    points.append((color[0] & 0xFF, (x, y, z)))
                else:
                    polygons.append((color[0] & 0xFF, (
                        (x - radius, y - radius, z),
                        (x + radius, y - radius, z),
                        (x + radius, y + radius, z),
                        (x - radius, y + radius, z),
                    )))
                continue
            if opcode == 80:
                slot = _word(data, ip)
                ip += 2
                if slot is None:
                    return abort("opcode 80 truncated")
                x, y, z = get(slot)
                points.append((ink[0] & 0xFF,
                               (_i16(x + tx), _i16(y + ty), _i16(z + tz))))
                continue
            if opcode in (18, 19, 21, 23):
                ip += 2
                continue
            if opcode in (12, 24, 25):
                continue
            return abort(f"opcode {opcode}")
        return abort("step limit")

    run(0x0A, 0, 0, 0, 0, 0, 0, (), {}, set(), [0], [0])
    unique = []
    have = set()
    for polygon in polygons:
        if polygon in have:
            continue
        have.add(polygon)
        unique.append(polygon)
    unique_sprites = []
    seen_sprites = set()
    for sprite in sprites:
        if sprite in seen_sprites:
            continue
        seen_sprites.add(sprite)
        unique_sprites.append(sprite)
    unique_points = []
    seen_points = set()
    for point in points:
        if point in seen_points:
            continue
        seen_points.add(point)
        unique_points.append(point)
    return unique, unique_sprites, unique_points, gaps


def _gltf_point(x: int, y: int, z: int) -> tuple[float, float, float]:
    # File +Y is down, matching VGA, and glTF is Y-up.
    # Negate X as well: one flip would mirror the mesh, so sign
    # text would read backwards.
    return (float(-x), float(-y), float(z))


def write_glb(path: Path, polygons: list[tuple[int, tuple]],
              colors240: list[tuple[int, int, int]] | None = None,
              images: list | None = None,
              points: list | None = None) -> bool:
    """Write one glTF mesh. File X and Y are negated; +Y in the file is down.

    images entries are (png, (x, y, z), side) for a square billboard in
    the file's x/y plane, centered on the point. Color 0 in the PNG is
    transparent.
    """
    images = images or []
    points = points or []
    positions = []
    colors = []
    indices = []
    for color, vertices in polygons:
        base = len(positions) // 3
        if colors240 is not None and color < len(colors240):
            red, green, blue = (channel / 255 for channel in colors240[color])
        else:
            red = green = blue = 0.6
        for x, y, z in vertices:
            positions.extend(_gltf_point(x, y, z))
            colors.extend((red, green, blue))
        for index in range(1, len(vertices) - 1):
            indices.extend((base, base + index, base + index + 1))
    sprite_pos = []
    sprite_uv = []
    sprite_idx = []
    for png, (x, y, z), side in images:
        del png
        half = side / 2
        base = len(sprite_pos) // 3
        # Smaller file Y is up. After the Y negation that corner is glTF +Y.
        corners = (
            (x - half, y - half, z),
            (x + half, y - half, z),
            (x + half, y + half, z),
            (x - half, y + half, z),
        )
        for corner in corners:
            sprite_pos.extend(_gltf_point(*corner))
        sprite_uv.extend((0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.0))
        sprite_idx.extend((base, base + 1, base + 2, base, base + 2, base + 3))
    point_pos = []
    point_col = []
    for color, (x, y, z) in points:
        if colors240 is not None and color < len(colors240):
            red, green, blue = (channel / 255 for channel in colors240[color])
        else:
            red = green = blue = 0.6
        point_pos.extend(_gltf_point(x, y, z))
        point_col.extend((red, green, blue))
    if ((not indices and not sprite_idx and not point_pos)
            or len(indices) + len(sprite_idx) > 65535):
        return False

    def pad(blob: bytes) -> bytes:
        return blob + b"\x00" * ((4 - len(blob) % 4) % 4)

    parts = []
    views = []
    accessors = []

    def add_view(blob: bytes, target: int) -> int:
        view = len(views)
        offset = sum(len(part) for part in parts)
        parts.append(pad(blob))
        views.append({"buffer": 0, "byteOffset": offset,
                      "byteLength": len(blob), "target": target})
        return view

    primitives = []
    if indices:
        pos = struct.pack(f"<{len(positions)}f", *positions)
        col = struct.pack(f"<{len(colors)}f", *colors)
        idx = struct.pack(f"<{len(indices)}H", *indices)
        pos_view = add_view(pos, 34962)
        col_view = add_view(col, 34962)
        idx_view = add_view(idx, 34963)
        accessors.extend([
            {"bufferView": pos_view, "componentType": 5126,
             "count": len(positions) // 3, "type": "VEC3",
             "min": [min(positions[0::3]), min(positions[1::3]),
                     min(positions[2::3])],
             "max": [max(positions[0::3]), max(positions[1::3]),
                     max(positions[2::3])]},
            {"bufferView": col_view, "componentType": 5126,
             "count": len(colors) // 3, "type": "VEC3"},
            {"bufferView": idx_view, "componentType": 5123,
             "count": len(indices), "type": "SCALAR"},
        ])
        primitives.append({
            "attributes": {"POSITION": 0, "COLOR_0": 1},
            "indices": 2,
            "mode": 4,
        })
    if point_pos:
        pos = struct.pack(f"<{len(point_pos)}f", *point_pos)
        col = struct.pack(f"<{len(point_col)}f", *point_col)
        pos_view = add_view(pos, 34962)
        col_view = add_view(col, 34962)
        pos_acc = len(accessors)
        accessors.append({
            "bufferView": pos_view, "componentType": 5126,
            "count": len(point_pos) // 3, "type": "VEC3",
            "min": [min(point_pos[0::3]), min(point_pos[1::3]),
                    min(point_pos[2::3])],
            "max": [max(point_pos[0::3]), max(point_pos[1::3]),
                    max(point_pos[2::3])],
        })
        col_acc = len(accessors)
        accessors.append({
            "bufferView": col_view, "componentType": 5126,
            "count": len(point_col) // 3, "type": "VEC3",
        })
        primitives.append({
            "attributes": {"POSITION": pos_acc, "COLOR_0": col_acc},
            "mode": 0,
        })
    textures = []
    gltf_images = []
    materials = []
    if sprite_idx:
        unique_png = []
        which = []
        for png, _point, _side in images:
            if png not in unique_png:
                unique_png.append(png)
            which.append(unique_png.index(png))
        image_accessors = []
        for png in unique_png:
            view = add_view(png, 0)  # no target; overwritten below
            views[-1].pop("target")
            image_accessors.append(view)
        pos = struct.pack(f"<{len(sprite_pos)}f", *sprite_pos)
        uv = struct.pack(f"<{len(sprite_uv)}f", *sprite_uv)
        groups = {}
        for quad, image_index in enumerate(which):
            groups.setdefault(image_index, []).extend(
                sprite_idx[quad * 6:(quad + 1) * 6])
        pos_view = add_view(pos, 34962)
        uv_view = add_view(uv, 34962)
        pos_acc = len(accessors)
        accessors.append({
            "bufferView": pos_view, "componentType": 5126,
            "count": len(sprite_pos) // 3, "type": "VEC3",
            "min": [min(sprite_pos[0::3]), min(sprite_pos[1::3]),
                    min(sprite_pos[2::3])],
            "max": [max(sprite_pos[0::3]), max(sprite_pos[1::3]),
                    max(sprite_pos[2::3])],
        })
        uv_acc = len(accessors)
        accessors.append({
            "bufferView": uv_view, "componentType": 5126,
            "count": len(sprite_uv) // 2, "type": "VEC2",
        })
        for image_index, png in enumerate(unique_png):
            gltf_images.append({
                "bufferView": image_accessors[image_index],
                "mimeType": "image/png",
            })
            textures.append({"source": image_index})
            materials.append({
                "doubleSided": True,
                "alphaMode": "MASK",
                "alphaCutoff": 0.5,
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": image_index},
                    "metallicFactor": 0,
                    "roughnessFactor": 1,
                },
            })
            quad_idx = groups[image_index]
            idx = struct.pack(f"<{len(quad_idx)}H", *quad_idx)
            idx_view = add_view(idx, 34963)
            idx_acc = len(accessors)
            accessors.append({
                "bufferView": idx_view, "componentType": 5123,
                "count": len(quad_idx), "type": "SCALAR",
            })
            primitives.append({
                "attributes": {"POSITION": pos_acc, "TEXCOORD_0": uv_acc},
                "indices": idx_acc,
                "material": image_index,
                "mode": 4,
            })
    blob = b"".join(parts)
    document = {
        "asset": {"version": "2.0", "generator": "stunt-extract"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": path.stem}],
        "meshes": [{"primitives": primitives}],
        "buffers": [{"byteLength": len(blob)}],
        "bufferViews": views,
        "accessors": accessors,
    }
    if gltf_images:
        document["images"] = gltf_images
        document["textures"] = textures
        document["materials"] = materials
    text = json.dumps(document, separators=(",", ":")).encode()
    text += b" " * ((4 - len(text) % 4) % 4)
    length = 12 + 8 + len(text) + 8 + len(blob)
    header = struct.pack("<III", 0x46546C67, 2, length)
    chunks = (struct.pack("<II", len(text), 0x4E4F534A) + text
              + struct.pack("<II", len(blob), 0x004E4942) + blob)
    path.write_bytes(header + chunks)
    return True


def sprite_image(member: bytes,
                 colors240: list[tuple[int, int, int]] | None) -> bytes | None:
    """RGBA PNG of a raw sprite. Palette index 0 is transparent."""
    decoded = raw_sprite(member)
    if decoded is None or colors240 is None:
        return None
    width, height, pixels = decoded
    palette = sprite_palette(pixels, [], colors240)
    rgba = bytearray()
    for index in pixels:
        if index == 0:
            rgba.extend((0, 0, 0, 0))
            continue
        red, green, blue = palette[index]
        rgba.extend((red, green, blue, 255))
    return png_bytes(width, height, bytes(rgba), alpha=True)


def report_gap(label: str, reason: str) -> None:
    print(f"warning: {label}: {reason}", file=sys.stderr)


def write_listing(path: Path, text: str, kind: str, notes: list[str],
                  label: str, errors: list[str]) -> None:
    path.write_text(text, encoding="utf-8")
    notes.append(f"{path.name}: {kind}")
    for error in errors:
        report_gap(label, error)


def convert_resource(suffix: str, stem: str, index: int, data: bytes,
                     out_dir: Path, notes: list[str],
                     schemes: list[list[tuple[int, int, int]]] | None = None,
                     colors240: list[tuple[int, int, int]] | None = None,
                     fastspr: list[bytes] | None = None,
                     label: str = "") -> None:
    del index
    (out_dir / f"{stem}.bin").write_bytes(data)
    if len(data) <= 1:
        return
    understood = False
    if suffix == ".res" and len(data) >= 2 and data[:2] == b"\x0c\x00":
        listing, errors = model_listing(data)
        write_listing(out_dir / f"{stem}.txt", listing, "3D model program",
                      notes, label or stem, errors)
        polygons, sprites, points, gaps = model_polygons(data)
        images = []
        for sprite_index, point_x, point_y, point_z, side in sprites:
            image = None
            if fastspr and 1 <= sprite_index <= len(fastspr):
                image = sprite_image(fastspr[sprite_index - 1], colors240)
            if image is None:
                gap = f"FASTSPR index {sprite_index}"
                if gap not in gaps:
                    gaps.append(gap)
                continue
            images.append((image, (point_x, point_y, point_z), side))
        if (polygons or images or points) and write_glb(
                out_dir / f"{stem}.glb", polygons, colors240, images, points):
            note = f"{stem}.glb: {len(polygons)} polygons"
            if images:
                note += f", {len(images)} sprites"
            if points:
                note += f", {len(points)} points"
            notes.append(note)
        if gaps:
            report_gap(label or stem, "; ".join(gaps))
        understood = True
    anim = out_dir.name.upper() == "ANIMS"
    steps = cockpit_script(data, anim) if suffix == ".res" else None
    if steps and anim:
        (out_dir / f"{stem}.txt").write_text(cockpit_listing(steps))
        notes.append(f"{stem}.txt: animation script, {len(steps)} steps")
        return
    if steps:
        (out_dir / f"{stem}.txt").write_text(cockpit_listing(steps))
        note = f"{stem}.txt: cockpit script, {len(steps)} steps"
        rendered = cockpit_image(steps, fastspr) if fastspr else None
        if rendered:
            image, missing = rendered
            (out_dir / f"{stem}.png").write_bytes(image)
            note += f"; {stem}.png: 320x200 panel"
            if missing:
                report_gap(label or stem, "; ".join(missing))
        notes.append(note)
        return
    if suffix == ".res" and data.startswith(b"FORM"):
        try:
            width, height, pixels, palette = decode_ilbm(data)
        except ValueError as error:
            notes.append(f"{stem}: ILBM not converted ({error})")
        else:
            write_indexed_png(out_dir / f"{stem}.png", width, height, pixels, palette)
            notes.append(f"{stem}.png: {width}x{height} ILBM")
            return
        report_gap(label or stem, f"ILBM not converted ({error})")
        return
    if suffix == ".res":
        sprite = raw_sprite(data)
        if sprite:
            width, height, pixels = sprite
            palette = sprite_palette(pixels, schemes or [], colors240)
            write_indexed_png(out_dir / f"{stem}.png", width, height, pixels, palette)
            kind = "16-color scheme" if high_bank(pixels) and schemes else "palette"
            notes.append(f"{stem}.png: {width}x{height} indexed sprite, {kind}")
            return
        sprite = span_sprite(data)
        if sprite:
            width, height, pixels, mask = sprite
            covered = bytes(index for index, bit in zip(pixels, mask) if bit)
            palette = sprite_palette(covered, schemes or [], colors240)
            write_masked_png(out_dir / f"{stem}.png", width, height, pixels, mask,
                             palette)
            kind = "16-color scheme" if high_bank(covered) and schemes else "palette"
            notes.append(f"{stem}.png: {width}x{height} span sprite, {kind}")
            return
        if out_dir.name.upper().startswith("SCENES"):
            text = convert_scenes(data)
            if text:
                (out_dir / f"{stem}.txt").write_text(text)
                notes.append(f"{stem}.txt: contest briefing")
                understood = True
        if palette_240(data) or palette_16(data):
            understood = True
    if suffix in {".xmi", ".xma", ".xmm", ".xmp"} and write_xmidi(
            data, out_dir / f"{stem}.xmi"):
        notes.append(f"{stem}.xmi: XMIDI")
        listing, errors = xmidi_listing(data)
        write_listing(out_dir / f"{stem}.txt", listing, "XMIDI events",
                      notes, label or stem, errors)
        understood = True
    if suffix == ".zcr":
        samples = decode_speaker(data)
        if samples:
            write_wav(out_dir / f"{stem}.wav", samples, SPEAKER_RATE)
            notes.append(f"{stem}.wav: PC speaker, {len(samples)} bytes at "
                         f"{SPEAKER_RATE} Hz")
            return
    if suffix in {".smp", ".ess"} and data[0] == 1:
        listing, errors = grain_listing(data)
        write_listing(out_dir / f"{stem}.txt", listing, "granular sound commands",
                      notes, label or stem, errors)
    samples = pcm_samples(data, suffix, out_dir.name)
    if samples:
        write_wav(out_dir / f"{stem}.wav", samples, SAMPLE_RATE)
        notes.append(f"{stem}.wav: {len(samples)} bytes at {SAMPLE_RATE} Hz")
        understood = True
    if not understood:
        report_gap(label or stem, "unrecognized")


def extract_rs(path: Path, out_root: Path, game: Path, convert: bool,
               notes: list[str]) -> None:
    archive_id, resources, name_blob = rs_parse(path.read_bytes())
    relative = path.relative_to(game)
    # Sound banks share stems (MUSIC1.ESS, MUSIC1.XMI, ...), so only
    # .RES archives drop the extension.
    dest = out_root / (relative.with_suffix("") if path.suffix.lower() == ".res"
                       else relative)
    dest.mkdir(parents=True, exist_ok=True)
    schemes = [parsed for blob in resources if (parsed := palette_16(blob))]
    colors240 = next((parsed for blob in resources if (parsed := palette_240(blob))),
                     None)
    if colors240 is None:
        shared = game / "RES" / "SPRITES.RES"
        if shared.is_file() and path.resolve() != shared.resolve():
            try:
                _, shared_res, _ = rs_parse(shared.read_bytes())
            except ValueError:
                shared_res = []
            colors240 = next((parsed for blob in shared_res
                              if (parsed := palette_240(blob))), None)
    fastspr = None
    fast_path = game / "RES" / "FASTSPR.RES"
    if fast_path.is_file():
        try:
            _, fast_members, first_bitmap = rs_parse(fast_path.read_bytes())
            fastspr = [first_bitmap, *fast_members]
        except ValueError:
            fastspr = None
    names = member_names(name_blob, len(resources))
    lines = [f"{relative}  id {archive_id:#06x}  {len(resources)} resources",
             ""]
    raw_names = printable_names(name_blob)
    if raw_names:
        lines.append("name table:")
        lines.extend(f"  {name}" for name in raw_names)
        lines.append("")
    if convert and path.suffix.lower() == ".res" and name_blob.startswith(b"\x0c\x00"):
        listing, errors = model_listing(name_blob)
        write_listing(dest / "model-01.txt", listing, "3D model program",
                      notes, f"{relative}:model 01", errors)
        lines.append(f"model-01.txt  {len(name_blob)} byte program stored in the name span")
    for index, (stem, blob) in enumerate(zip(names, resources)):
        lines.append(f"{stem}  {len(blob)} bytes")
        if convert:
            convert_resource(path.suffix.lower(), stem, index, blob, dest, notes,
                             schemes, colors240, fastspr,
                             f"{relative}:{stem}")
        else:
            (dest / f"{stem}.bin").write_bytes(blob)
    (dest / "index.txt").write_text("\n".join(lines) + "\n")


def list_pack_scripts(data: bytes, dest: Path, notes: list[str], label: str) -> None:
    """List programs embedded in a MAKEONE pack by resource key."""
    if len(data) < 2:
        raise ValueError("truncated .ALL header")
    count, = struct.unpack_from("<H", data)
    table_end = 6 + count * 6
    if not count or table_end > len(data):
        raise ValueError("invalid .ALL resource count")
    keys = struct.unpack_from(f"<{count}H", data, 2)
    offsets = struct.unpack_from(f"<{count + 1}I", data, 2 + count * 2)
    if (offsets[0] != table_end or offsets[-1] > len(data)
            or any(a > b for a, b in zip(offsets, offsets[1:]))
            or any(a >= b for a, b in zip(keys, keys[1:]))):
        raise ValueError("invalid .ALL resource directory")

    lines = [f"{label}: embedded opcode listings"]
    for key, start, end in zip(keys, offsets, offsets[1:]):
        blob = data[start:end]
        if key >> 8 >= 0xC0 and len(blob) > 1 and blob[0] == 1:
            listing, errors = grain_listing(blob)
            kind = "granular sound commands"
        elif key >> 8 >= 0xC0 and blob.startswith(b"\x03FORM"):
            listing, errors = xmidi_listing(blob)
            kind = "XMIDI events"
        elif key >> 8 < 0x80 and blob.startswith(b"\x0c\x00"):
            listing, errors = model_listing(blob)
            kind = "3D model program"
        elif len(blob) > 1 and key >> 8 in {0x01, 0x7F, 0x81}:
            animation = key >> 8 == 0x81
            steps = cockpit_script(blob, anim=animation)
            if not steps:
                continue
            listing, errors = cockpit_listing(steps), []
            kind = "animation script" if animation else "cockpit script"
        else:
            continue
        lines.extend(("", f"Resource {key:#06x} at file offset {start:#x}. {kind}.", listing.rstrip()))
        for error in errors:
            report_gap(f"{label}:{key:#06x}", error)
    dest.write_text("\n".join(lines) + "\n", encoding="utf-8")
    notes.append(f"{label}: {dest.name} opcode listings")


def extract_file(path: Path, out_root: Path, game: Path, convert: bool,
                 dump_set, notes: list[str]) -> None:
    relative = path.relative_to(game)
    suffix = path.suffix.lower()
    data = path.read_bytes()
    dest = out_root / relative
    dest.parent.mkdir(parents=True, exist_ok=True)
    if suffix in RS_SUFFIXES:
        try:
            extract_rs(path, out_root, game, convert, notes)
            return
        except ValueError as error:
            notes.append(f"{relative}: kept whole ({error})")
            if convert:
                report_gap(str(relative), str(error))
    dest.write_bytes(data)
    if not convert:
        return
    noted = len(notes)
    text = None
    if suffix == ".all":
        try:
            list_pack_scripts(data, dest.with_suffix(dest.suffix + ".txt"), notes, str(relative))
        except ValueError as error:
            report_gap(str(relative), str(error))
        return
    if suffix == ".set":
        buffer = io.StringIO()
        with contextlib.redirect_stdout(buffer):
            dump_set.dump(path)
        text = buffer.getvalue()
        text_path = dest.with_suffix(".txt")
    elif suffix in {".flm", ".tke"}:
        listing, errors = convert_film(data)
        if listing:
            write_listing(dest.with_suffix(dest.suffix + ".txt"), listing, "film commands",
                          notes, str(relative), errors)
        else:
            report_gap(str(relative), errors[0])
        return
    elif suffix == ".cfg" and path.name.upper() == "GAME.CFG":
        text = convert_game_cfg(data)
        text_path = dest.with_suffix(".txt")
    elif suffix == ".cfg" and path.name.upper() == "INSTALL.CFG":
        text = convert_install_cfg(data)
        text_path = dest.with_suffix(".txt")
    elif suffix == ".var":
        text = convert_game_var(data)
        text_path = dest.with_suffix(".txt")
    elif suffix == ".voc":
        if convert_voc(data, dest.with_suffix(".wav")):
            notes.append(f"{relative}: WAV")
        else:
            report_gap(str(relative), "not converted")
        return
    elif suffix == ".bin" and path.name.upper() == "PFONT.BIN":
        if convert_pfont(data, dest.with_suffix(".png")):
            notes.append("PFONT.BIN: glyph sheet")
        else:
            report_gap(str(relative), "not converted")
        return
    elif path.parent.name.upper() == "PILOTS" and suffix != ".txt":
        text = convert_pilot(data, path.name)
        text_path = dest.with_suffix(dest.suffix + ".txt")
    if text:
        text_path.write_text(text, encoding="utf-8")
        notes.append(f"{text_path.relative_to(out_root)}: text")
    elif len(notes) == noted:
        report_gap(str(relative), "not converted")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("game", type=Path, help="extracted game directory")
    parser.add_argument("output", type=Path, help="directory to create")
    parser.add_argument("-c", "--convert", action="store_true",
                        help="also write images, opcode listings, WAV, and XMIDI files")
    args = parser.parse_args()
    game = args.game.resolve()
    output = args.output
    if not (game / "STUNT.EXE").is_file() and not (game / "RES").is_dir():
        parser.error(f"{game} does not look like a Stunt Island directory")
    if output.exists() and any(output.iterdir()):
        parser.error(f"{output} already exists and is not empty")
    output.mkdir(parents=True, exist_ok=True)
    dump_set = load_dump_set() if args.convert else None
    notes = []
    files = sorted(path for path in game.rglob("*")
                   if path.is_file() and path.name.lower() not in SKIP_NAMES)
    for path in files:
        extract_file(path, output, game, args.convert, dump_set, notes)
    summary = output / "README.txt"
    lines = [f"Extracted from {game}",
             f"convert: {'yes' if args.convert else 'no'}",
             "",
             "RS archives are directories of numbered resources plus index.txt.",
             "Sound banks keep their extension in the directory name.",
             "With --convert, ILBM images and raw width/height sprites are PNG",
             "(raw sprites use the 16-color or 240-color palette stored with them).",
             "Sample WAVs are unsigned 8-bit mono at 6944 Hz; PC-speaker WAVs",
             "from .ZCR are 22050 Hz.",
             "Text listings cover .SET events, .FLM and .TKE packets, models,",
             "cockpits, animations, granular sound commands, and XMIDI events.",
             ".ALL listings group embedded scripts by resource key.",
             "3D objects that decode become .glb meshes. The mesh negates X and Y",
             "so glTF is Y-up and text is not mirrored. Colors come from the",
             "240-color sprite table. Opcodes 56 and 90 use FASTSPR frames",
             "on a square at the default flight zoom; color 0 is transparent.",
             "Opcode 28 and 30 discs are polygon ellipses. Opcode 81 is a",
             "view-plane square. Opcode 80 is a point. Live scene references",
             "add no vertices.",
             "A resource that is not fully decoded prints a warning.",
             ""]
    if notes:
        lines.append("conversions:")
        lines.extend(f"  {note}" for note in notes)
    summary.write_text("\n".join(lines) + "\n")
    print(f"wrote {output} ({len(files)} files)")


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        sys.exit(0)
