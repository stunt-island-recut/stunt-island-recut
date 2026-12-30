# AGENTS.md

Guidance for coding agents working in this repository.

## Project

An SDL3 host that runs the original 1992 DOS `STUNT.EXE` (Stunt Island) on
Linux. `cpu.c` executes the original 16-bit real-mode code. The host emulates
the DOS, BIOS, and hardware services the game uses: DOS file I/O, mode 13h
VGA, mouse, keyboard, gamepad/joystick, PIT, Sound Blaster PCM, and MPU-401
MIDI through FluidSynth. The repo also contains DOSBox-X reference launchers
and capture tooling for comparing the host against the real game.

The extracted game data is in `../StuntIsl` (the original archive is
`../Stunt_Island_1992.zip` and the manual is `../Stunt_Island.pdf`). Treat
that directory as read-only input. The host writes settings and saves to
XDG directories (see README.md).

## Build and run

Builds go through Nix only. There is no Makefile, and there is no test suite
or linter beyond `-std=c17 -Wall -Wextra`, which the build uses.

```sh
nix build .#stunt-island                       # main host (startup-probe is an alias)
nix build .#frame-viewer                     # standalone 320x200 indexed-frame viewer
nix build                                    # everything: DOSBox-X launchers, capture shim, tools
nix run .#stunt-island -- ../StuntIsl/STUNT.EXE
nix run .#stunt-island -- --lod8 ../StuntIsl/STUNT.EXE
nix run .#stunt-island-dosbox -- ../StuntIsl               # original game in DOSBox-X, for reference behavior
```

Use the headless smoke test to verify changes. It runs the game for at most
5 seconds and saves the last visible frame as a BMP. A non-zero exit means
it failed.

```sh
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy nix run .#stunt-island -- --output /tmp/out.bmp ../StuntIsl/STUNT.EXE
STUNT_TRACE=1 ...                            # log startup registers and every guest interrupt
```

Environment variables: `STUNT_TRACE`, `STUNT_REPORT` (game mode and
camera reports on stdout), `STUNT_SOUNDFONT` (set it to empty
to mute MIDI), `STUNT_SCRIPT` (scripted input, screenshots, and memory
dumps for unattended runs; see README.md), and `XDG_CONFIG_HOME` and `XDG_STATE_HOME`. For quick
iteration without Nix, compile with the same command the flake uses:
`cc -O2 -std=c17 -Wall -Wextra $(pkg-config --cflags sdl3 fluidsynth) -o stunt-island src/startup-probe.c src/cpu.c src/mz.c src/dos.c src/video.c src/sound.c src/midi.c src/controls.c src/flight.c src/render.c src/signature.c src/hires.c src/report.c src/scene.c src/wide.c src/launch.c $(pkg-config --libs sdl3 fluidsynth) -lm`.
When adding a source file, update the source list in `flake.nix` (`mkNative`).

## Architecture (`src/`)

- `startup-probe.c` holds the `stunt-island` binary (the name is historical).
  It contains `main`, the CPU setup, and the central `Trace` state
  struct. It installs four hooks in the CPU:
  - `UC_HOOK_INTR` → `trace_interrupt`: dispatches software interrupts
    (INT 21h goes to `dos_interrupt`; it also handles INT 10h, 15h, 16h, 2Fh, 67h,
    33h mouse, and the divide fault on vector 0).
  - `UC_HOOK_INSN` IN/OUT → `read_port` and `write_port`: VGA DAC and
    retrace, PIT, joystick port, and routing to `sound.c` and `midi.c`.
  - `UC_HOOK_BLOCK` → `present_frame`: called per basic block. It pumps
    SDL events, paces guest time against real time, decides when hardware
    IRQs are due, and polls the A000h framebuffer at up to 70 Hz.
  - `UC_HOOK_CODE` on the final `ret` of the game's flip routine →
    `flip_done`: presents each finished frame. `render.c` locates the
    flip by signature; without a match the host polls only.
- **Run loop (`run_game`)**: `uc_emu_start` runs until a hook calls
  `uc_emu_stop`. The loop then acts *outside* emulation: it injects a
  pending IRQ or the divide fault (`enter_irq` builds the real-mode
  interrupt frame), or performs a quicksave or quickload. The loop then
  resumes at `trace.last_block`. Hooks must not modify CPU state for
  these events directly. They set a flag and stop emulation.
- **Quicksave** (Shift+F5 and Shift+F8) snapshots guest memory, registers,
  video, sound, and MIDI state, and the read-only DOS file positions
  (`dos_clone_readonly`). Saving is refused while a writable file is open.
  Any new emulated state needs to be included in `quick_save` and
  `quick_load`.
- `cpu.c` is our own x86 interpreter, from JetFighter123, with the part of
  Unicorn's interface that this program uses. Falcon and World Rally Fever
  have the same file; keep them the same. Unicorn itself is partly
  GPL-2.0-only and must not come back.
- `mz.c` loads the LZEXE 0.91 packed MZ executable and applies relocations
  at load segment `1000h`.
- `dos.c` provides the INT 21h services backed by Linux `openat`-style
  directory fds. It uses three roots: the game assets (read-only), the XDG
  config root (`GAME.CFG` and `GAME.VAR`), and the XDG state root (saves
  and pilots). Reads fall back from the user copy to the asset copy.
  Writes copy the asset file into the user root first. Directory searches
  merge listings across the roots. DOS paths are mapped
  case-insensitively onto 8.3 names.
- `video.c` provides SDL3 presentation of the 320×200 indexed frame with a
  6-bit DAC palette at a 4:3 aspect ratio. `frame-viewer.c` shares it.
- `sound.c` emulates the Sound Blaster DSP at port 220h with IRQ 7 and DMA 1
  (single-cycle and auto-init 8-bit PCM).
- `midi.c` emulates MPU-401 UART at ports 330h and 331h and sends MIDI to
  FluidSynth.
- `signature.c` matches byte signatures (with wildcards) in the unpacked
  image. `controls.c` (joystick patches) and `render.c` (graphics driver
  entry points) use it to locate game routines.
- `report.c` implements `STUNT_REPORT`: code hooks on the main loop's
  handler dispatch and on the per-view routine print mode and camera
  changes.
- `scene.c` locates the view routine (`6511`) and the viewport
  variables by signature. `report.c` and `wide.c` share it.
- `wide.c` implements `--wide`: a hook before the camera setup
  snapshots guest memory, and the run loop draws the sky and scene
  once more per side with a moved projection center, then restores
  the guest. The strips join the frame at the flip. During a pass the
  host allows only the model loader's read-only file calls. A due timer
  or Sound Blaster interrupt runs on the parked real guest, and the pass
  then continues. With `--hires`, `hires_pass_begin` and `hires_pass_end`
  save and restore the scaled draw surface around each pass and copy out
  a scaled strip.
- `launch.c` implements `--set`: hooks skip the intro and answer the
  contest question as free play, and the run loop then chains the take
  setup and the Action button through return addresses. `dos.c` serves
  the chosen file for reads of `SETS\TEMP.$$$` until the game writes
  that file itself.
- `hires.c` implements `--hires`: hooks on the 3D interpreter's
  primitives redraw them in floating point into a scaled copy of each
  draw buffer, and `show_frame` presents the composed scaled frame.
  `quick_load` calls `hires_reset`.
- `--lod8` patches the unpacked image in memory after matching exactly one
  renderer instruction sequence (`enable_lod8`). The file on disk stays
  unchanged.

`tools/` contains `patch3.sh` (installs Disney Patch #3 into a new game copy),
`capture-reference.c` (an LD_PRELOAD SDL2 shim that captures DOSBox-X
frames), `pack-vga-frame.py` (converts a captured RGB frame into the
indexed `.frame` format), `dump-set.py` (prints the event scripts of a
`.SET` scene file), `make-set.py` (builds a `.SET` from a JSON
description; `sets/` holds an example), `make-film.py` (builds a
`.FLM` from a JSON description; `films/` holds an example), `make-pack.py`
(builds the `.ALL` pack that lets films play without the game),
`film-index.py` (adds the films from `films/` to the web player), `model.py`
(assembles custom 3D models for a film's `.ALL` pack), and
`extract-assets.py`
(unpacks RS archives and optionally converts known payloads).
`src/island-map.c` is the `stunt-map` tool, which draws the island and
a scene's props from above for laying out scenes.

## Reference material

- `docs/REVERSE_ENGINEERING.md` contains the Ghidra address map of
  `STUNT.EXE` (load segment `1000`), the reference-capture workflow, and
  the pixel-comparison procedure. Addresses differ between game releases
  (the original release and Patch #3), so match instruction signatures
  instead of hard-coding offsets.
- `docs/MISSIONS.md` describes the goal scripts of the 32 contest stunts
  and the `.SET` scene format.
- `docs/CONTROLS.md` lists the host shortcuts and the game key mappings.
  Update it when input handling changes. README.md documents the CLI and
  environment variables, so keep it in sync when they change.
- `docs/FILENAMES.md` records the 8.3 limits on scene and take names.
  `docs/formats/` describes each game file format.

## Conventions

<!-- REUSE-IgnoreStart -->
- C17. Every source file starts with
  `/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */`
  and `/* SPDX-License-Identifier: GPL-3.0-or-later */`.
<!-- REUSE-IgnoreEnd -->
- Commit when a task is done and verified, without asking first. Split
  unrelated changes into separate commits. Don't push.
- Commit messages use an imperative subject line and a short wrapped body,
  followed by a `Co-authored-by:` trailer for the AI agent.
