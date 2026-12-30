#!/usr/bin/env python3
# SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

"""Check host shutdown without game assets. Pass the built stunt-island binary."""

import argparse
import os
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import time


def check(host, code, interrupt):
    # The editor path accepts unpacked MZ programs. One page, two header
    # paragraphs, no relocations, 64 extra paragraphs for the stack.
    header = struct.pack("<2s15H", b"MZ", 32 + len(code), 1, 0, 2, 64, 64,
                         0, 1024, 0, 0, 0, 28, 0, 0, 0)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "test.exe").write_bytes(header + code)
        # The first block poll proves that the guest reached its loop
        # and SDL has installed its signal handlers.
        (root / "script").write_text("0 dump ready\n")
        env = dict(os.environ, SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
                   STUNT_SCRIPT="script", STUNT_SOUNDFONT="")
        with subprocess.Popen([host, "--editor", "test.exe"], cwd=root, env=env) as guest:
            try:
                if interrupt:
                    deadline = time.monotonic() + 5
                    while not (root / "ready").exists():
                        if guest.poll() is not None or time.monotonic() >= deadline:
                            raise RuntimeError("guest did not reach the loop")
                        time.sleep(0.01)
                    guest.send_signal(signal.SIGINT)
                if guest.wait(timeout=5) != 0:
                    raise RuntimeError(f"host exited with status {guest.returncode}")
            finally:
                if guest.poll() is None:
                    guest.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", type=Path)
    host = parser.parse_args().host.resolve()
    graphics = bytes.fromhex("b8 13 00 cd 10")
    text = bytes.fromhex("b8 03 00 cd 10")
    loop = bytes.fromhex("eb fe")
    terminate = bytes.fromhex("b8 00 4c cd 21")
    for mode in (b"", graphics, graphics + text):
        check(host, mode + loop, interrupt=True)
    check(host, graphics + text + terminate, interrupt=False)
