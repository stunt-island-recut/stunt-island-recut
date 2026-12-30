# STUNT.EXE startup map

These addresses apply to `StuntIsl/STUNT.EXE` from the Stunt Island 1.0
English archive. The packed executable has SHA-256
`cbd07081cd65bf8c987836d7a9feca0237035dc95e8d6367fbe1440838f89a50`.

The packed MZ entry is image-relative `2152:000e` (file offset
`0x2154e`). It enters the LZEXE 0.91 loader. The loader restores the
original entry `0000:61e0` and stack `2e3a:eeec`. The decoded load image
contains 248,460 bytes and 248 segment relocations.

Ghidra 12.0.4 analyzed the reconstructed executable with the Old-style DOS
Executable loader and `x86:LE:16:Real Mode`. Its load segment is `1000`,
so the original entry appears at `1000:61e0`. The table uses Ghidra
addresses. Observations are from static analysis.

| Address | Observed behavior |
| --- | --- |
| `1000:61e0` | Startup. Resizes the DOS memory block and reads the command tail from the PSP. |
| `1000:6216` | Executes `install.exe` through DOS. Reached for a leading `?` or a failed `game.cfg` load. |
| `1000:624e` | Loads `game.cfg`, then reads its device and option bytes. |
| `1000:62b9` | Reads the BIOS tick counter at `0040:006c`. |
| `1000:633a` | Starts loading `game.var` and `pfont.bin`. |
| `1000:63a3` | Passes the `res\*.res` path pattern to the routine at `1000:0c5d`. |
| `1000:6406` | Startup jumps to `1000:af3e` after initialization. |
| `1000:6427` | Resets and probes the DOS mouse driver with `INT 33h`. |
| `1000:646a` | Shutdown path. Restores interrupt vectors and hardware state, switches to text mode, and exits through DOS. |
| `1000:9c70`, `1000:9c7b`, `1000:9cb0` | DOS file open, close, and read wrappers. |
| `1000:9d77` | Open/read/close helper used for the config, variable, and font files. |
| `1000:af3e` | Post-startup dispatch loop. Calls `1000:a189` and polls and reads keys through `INT 16h`. The Ctrl+Esc branch can reach shutdown. |

The startup path also accesses the interrupt vector table and checks free
disk space. The keyboard dispatch loop is the first confirmed post-startup
entry. Its per-iteration call at `1000:a189` and the graphics setup still
need identification. No runtime trace was used to validate this map.

## Startup reference run

DOSBox-X 2026.05.02 ran the packed executable with the archive's original
configuration and host audio muted. It displayed the Disney Intro Reel
countdown and then played the 3D intro. In a second run, Escape during
the countdown reached the island menu with the original manual-question
dialog. The run stopped at that dialog.

The DOSBox-X file and video log showed the following order.

1. Open `GAME.CFG`, look up `PILOTS`, and read `GAME.VAR` and `PFONT.BIN`.
2. Switch to VGA mode 13h and enumerate `RES\*.RES`.
3. Inspect and load resources, including `DRIVER1.BIN`, the `.XMM` music
   files, and the `.SMP` sample banks. Host audio muting still exercises
   these paths.
4. Open `VAULT\INTRO.FLM` and display the intro countdown and film.

The following locations come from disassembly. The reference log
confirmed the mode switch, and the remaining locations were identified
by their instructions.

| Ghidra address | Observed behavior |
| --- | --- |
| `1000:e6cb` | Sets `AX=0013h` and invokes BIOS video interrupt `10h`. |
| `1000:e6e1` | Swaps two buffer pointers, compares 64,000 bytes, and copies changed runs to VGA segment `A000h`. See [Video pipeline](#video-pipeline). |
| `1000:eec5` | Selects DAC index zero via port `3C8h`, waits on retrace via `3DAh`, and streams palette bytes to `3C9h`. |
| `1000:a189` | Checks two state words and uses a table of indirect callbacks when either is active. Callback roles still need confirmation. |

The countdown is the first screen to use as a video fixture. It
exercises the 320×200 indexed framebuffer before the intro starts
rendering 3D. The current log covers selected file and video events.
An instruction trace and runtime breakpoints at the VGA routines would
tie those routines to individual frames.

Alberto Marnetto traced the detail multiplier through `CS:680Ch` and a
render-time consumer near `CS:76E8h`. Those are useful landmarks for the
flight milestone. His write-up also identifies a later executable
variant, so match instruction signatures before reusing offsets across
releases. The reference run used the unmodified archive.
[800% detail](https://marnetto.net/2024/11/20/tweaking-stunt-island)

### Reproduce the reference capture

From the repository root, compile the SDL2 capture shim, extract the
archive into a scratch directory, and run DOSBox-X there. The shim
samples the emulator's software window surface twice per second and
writes BMPs. It requires SDL2 development headers and a dynamically
linked SDL2 DOSBox-X build.

```sh
repo="$PWD"
run="$(mktemp -d)"
cc -shared -fPIC $(pkg-config --cflags sdl2) \
    -o "$run/capture.so" tools/capture-reference.c $(pkg-config --libs sdl2) -ldl
unzip -q ../Stunt_Island_1992.zip -d "$run"
cd "$run"
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy LD_PRELOAD="$run/capture.so" \
    dosbox-x -conf "$repo/tools/reference.conf" -fastlaunch -nomenu \
    -time-limit 35 > startup.log 2>&1
```

For the Escape run, add `STUNT_REFERENCE_ESCAPE=1` to the environment
and use a fresh scratch directory for the frames. This injects Escape
at seven seconds of host time. The precise captured frames can vary
with host timing.

## Nix build and launchers

`nix build` builds the capture library and all three reference launchers.
`nix build .#capture-reference` builds just the library and its DOSBox-X
configuration. The launchers start the original executables in DOSBox-X.
The game files are supplied at runtime and stay outside the Nix store.

From the repository root, extract the archive to a writable directory,
then pass the extracted `StuntIsl` directory to the chosen app.

```sh
run="$(mktemp -d)"
unzip -q ../Stunt_Island_1992.zip -d "$run"
nix run . -- "$run/StuntIsl"
nix run .#playone-dosbox -- "$run/StuntIsl"
nix run .#makeone-dosbox -- "$run/StuntIsl"
```

`nix run .#stunt-island-dosbox` is also available. All three apps default to
`./StuntIsl` when no directory is given. Arguments after the directory
are passed to the DOS executable as simple DOS tokens. Use a persistent
extraction directory to keep changes made by the game or film tools.

## Game modes

Addresses are in segment `1000` with `DS=2486`, from the original
release. Set `STUNT_REPORT=1` to print each mode change and each change
of a 3D view's camera or viewport to stdout. `STUNT_REPORT=2` adds a
summary once per second: the 3D views per second, and the camera's eye
and angles. `src/report.c` locates the routines below by signature.
Handler names are known only for the original release. In other
releases the reporter prints the addresses with a `?`.

### Main loop

`af3e` is the main loop. It runs for the whole session.

1. It copies the mouse buttons `[91f4]` to `[c720]` and calls `a189`.
   `a189` runs the two background callbacks `[3312]` and `[3314]`, for
   example sound sequences.
2. It polls the keyboard through INT 16h. Ctrl+Esc jumps to the
   shutdown at `646a` when `[2fee]` is set. Tab calls `baf9`, Alt+L
   calls `4cb0`, Alt+J calls `033e`, Alt+D calls `4eee`, and `3200h`
   toggles `[91ba]`. Any other key goes to `bb92` while `[34d2]` is
   not FFFFh, to `b720` while `[34d4]` is not FFFFh, and otherwise to
   the **key handler** `[350c]` with the key in `AX`.
3. Without a key it calls the **idle handler** `[350a]`, then `66dd`.
   It then tracks the hovered button in `[34d0]` (FFFFh for none). Each
   button is an object whose first word points to a method table:
   `+6` runs on leave and `+4` on enter. The table has more methods at
   `+8`, `+0a`, and `+0c`, which handle clicks.

A mode is the pair of handlers. Each screen installs its own pair, and
modal boxes save and restore the current pair around a nested loop
(`af08`–`af3a`). The idle handler of a 3D mode renders and flips one
frame per call, so the game draws frames as fast as the CPU allows.
The SDL3 host sees about 200 3D views per second in flight.

The pairs seen while visiting every location of the island:

| Screen | Idle | Key |
| --- | --- | --- |
| Intro reel | `2ef3` | `2f26` |
| Island menu, location screens, director's screen | `8780` screen | `bde0` buttons |
| Island menu with the first question box | `8780` screen | `9c39` yes/no box |
| Island menu with the toucan animation | `10f8` animated screen | `2fbd` Esc cancels |
| Message box ("Prop 1 needs to be placed") | `8780` | `9c43` message box |
| Airfield aircraft list | `4a65` speaking screen | `36e2` aircraft list |
| Stunt coordinator greeting | `40a3` | `bde0` |
| Stunt coordinator stunt list | `4a65` | `41cd` stunt list |
| Set design | `e46a` | `bde0` |
| Editing room and theatre file boxes | `8780` | `0c10` file box |
| Scouting flight from the airfield | `3c9a` | `3cf1` |
| Stunt flight ("Action, take 1") | `464e` | `4683` |
| Theatre playback | `32cd` | `33aa` |
| Editing room playback | `18ab` | `1841` |

`8780` flips the draw buffer when `[2e20]` is nonzero and calls `9efd`
when `[91c9]` is set. Most idle handlers end by jumping to it. `bde0`
only stores the key in `[3526]` for the screen's buttons. `4a65` plays
the voice clip list at `[8e86]` through `4a6b` before it jumps to
`8780`. `2fbd` jumps to `[350e]` on Esc.

More installers exist, for example idle `c300`, `c904`, `c913`, `d243`,
`de89`, and `dec3`, and key `2756`, `2832`, `c831`, and `c8c4`. Their
screens were not identified.

### Flight frame

`3c9a`, the scouting flight's idle handler, runs one simulation step
and draws one frame:

1. It returns through `3d19` unless bit 0 of byte `+1` of the own
   aircraft `[b6c6]` is set.
2. `69ae` advances the simulation, and `6936` stores the frame time in
   `[922a]`. `3c47` smooths the throttle (`8e80`, `8e82`, `b72a`,
   `b72e`). When `[91c5]` is set it also calls `98b1` and `9622`.
3. `3d63` renders the frame, `b3ba` draws an optional text overlay,
   and `bded` runs when `[91bc]` is set.
4. `8787` flips through the graphics driver slot `[9191]` and calls
   `9efd` when `[91c9]` is set.

`3d63` sets the global zoom `[9204]` to 7FFFh through `67bf`, sets the
viewport, and calls `64ad` with `AX=[8ea0]`, the camera. When `[8ea0]`
and the look direction `[91d4]` are both 0, or when `[91d4]` is 6, it
then draws the aiming cross through `51b3`. The instrument panel
comes from the aircraft's cockpit script, run by the interpreter at
`1127` through `110a` (see docs/formats/res.txt). `4f9b` runs between
the two.

The scouting flight's key handler `3cf1` passes most keys to `3999`.
F1–F4 set the look direction `[91d4]` and select camera 0
(`[8ea0]=0`), F5 selects camera 1, and F9 calls `67aa`.

The six callers of `64ad` are the 3D views: `1260`, `33a1` (theatre
playback), `3df0` (flight), `d261` (in idle handler `d243`, which also
runs the simulation step `69ae`), `df38` (editing room), and `e5d4`
(set design).

### Starting a take from the command line

`--set` (`src/launch.c`) reaches a take through the game's own code.
All addresses are from the original release. `launch.c` locates each
routine by signature.

1. After setup the program calls the intro `2e9e` from `6403` and then
   jumps to the main loop `af3e`. When `VAULT\INTRO.FLM` does not open,
   the intro jumps to `2f2c`, which builds the island menu. The host
   takes that jump at the intro's first instruction.
2. At `2f70` the island menu asks "Do you want to be in the
   competition?" through the modal yes/no box `9bbe`. "No" jumps to the
   free-play setup at `3175`, which asks "Are you going to do your own
   editing?" and stores the answer in `[91d3]`. Its tail `3185` then
   returns to the main loop. The host clears the contest flag `[91d2]`,
   `[91d3]`, and the contest stunt `[8e6c]` and resumes at `3185`.
3. The set designer's Shoot button (`c022`) saves the scene to
   `SETS\TEMP.$$$` through `cec3` and jumps to the take setup `3eac`.
   Without a contest stunt, `3eac` loads `SETS\TEMP.$$$` through
   `ce3c` (open, size, allocate, read, close), builds the scene from it
   in `ccee`, and shows the director's take screen (`si=160c`). Its
   buttons are at `ds:1622`: the first is Action, `4599`. Action plays
   the clapper and "Action, take N", installs the stunt flight
   handlers `464e` and `4683`, and returns after the first frame.
4. Before resuming, the host pushes `4599` and then `3eac` under the
   return address of the island menu setup. The free-play tail thus
   returns into the take setup, the take setup into Action, and Action
   into the main loop.

The DOS layer serves the `--set` file for reads of `SETS\TEMP.$$$`.
Each later take reloads the scene there (`4701` jumps back to `3eb6`).
After the game writes `SETS\TEMP.$$$` itself, for example from Set
Design, the host stops redirecting it.

## Video pipeline

Addresses are from the original release. They come from static
disassembly and runtime probes of the 3D intro in the SDL3 host. The
probes counted driver calls, histogrammed writes to the draw buffers
by code address, and profiled basic blocks.

### Buffers and frame boundary

The game draws into two 64,000-byte RAM buffers, never into VGA
memory. `2486:9218` holds the segment of the draw buffer and
`2486:921a` holds the segment of the last presented frame. The
initialization routine `1000:e685` allocates both and fills the row
table at `2486:c86a` with `y × 320`.

The flip `1000:e6e1` is the only frame boundary. It swaps the two
segments, compares the finished frame with the previous one, and
copies only the differing word runs to `A000h`. It then copies the
dirty rectangles listed at `2486:c2d0` (count at `2486:2e20`) from the
new front buffer into the new back buffer and sets `2486:91cd`. The
game calls the flip from `1000:3ba5`, `3e22`, `4cc8`, and `8787`.

The game never waits for vertical retrace before a flip. The only
`3DAh` poll in the executable is in the palette upload. The game
therefore runs unthrottled. Under the SDL3 host the intro countdown
flips about 85 times per second and the 3D intro about 35 times per
second.

### Graphics driver table

All 2D drawing goes through a table of 17 near pointers. Its template
is at `2486:50a6`. The routine at `1000:9dd0` copies it to
`2486:918f` and calls slot 0. Callers then use `call [918f + 2n]`.
Replacing a slot in the active table, or hooking its target, gives a
complete view of that operation.

| Slot | Active pointer | Target | Role | Calls in 60 s of intro |
| --- | --- | --- | --- | --- |
| 0 | `918f` | `e685` | Allocate and clear buffers, build row table, set mode 13h | 1 |
| 1 | `9191` | `e6e1` | Flip (see above) | 3,769 |
| 2 | `9193` | `e866` | Bresenham line from (AX,BX) to (CX,DX), color in low byte of DI | 140,634 |
| 3 | `9195` | `e8c6` | Flat polygon fill from a span-list chain at DS:SI, color CL | 273,104 |
| 4 | `9197` | `e8b6` | Pixel at (AX,BX), color CL | 4,403 |
| 5 | `9199` | `ec0b` | Not observed | 0 |
| 6 | `919b` | `ed18` | Mouse cursor: restore the old area from the front buffer, draw a 16×16 masked cursor directly into `A000h` | 1 |
| 7 | `919d` | `ee36` | Direct `A000h` helper | 1 |
| 8 | `919f` | `ee62` | Direct `A000h` helper | 1 |
| 9 | `91a1` | `eec5` | Palette upload: waits on `3DAh`, writes DAC through `3C8h` and `3C9h` | 37 |
| 10 | `91a3` | `ecc8` | Not observed | 0 |
| 11 | `91a5` | `eee4` | Not observed | 0 |
| 12 | `91a7` | `ef42` | Not observed | 0 |
| 13 | `91a9` | `e772` | NUL-terminated DS:SI text using 8×8 glyphs | 9,272 |
| 14 | `91ab` | `ef83` | FASTSPR sprite at (AX,BX), resource in ES | 0 |
| 15 | `91ad` | `f107` | Convert a resource palette from 8-bit to 6-bit and upload it through slot 9 | 0 |
| 16 | `91af` | `f13b` | Scaled transparent bitmap; color 0 is transparent (inner loop `f23d`–`f31a`) | 74 |

For live GL and VR, `src/hud.c` finds the table template from slots 1
and 13. It replays slots 2, 3, 4, 13 and 14 between the end of scene
traversal and the flip. The guest still runs the script and computes
instrument positions. The host draws the commands into a persistent
indexed layer. Each view clears only its viewport, since the panel
and lamps outside it can survive many flips without a draw command.
The separate transparent value preserves opaque black and pixels that
match the underlying sky or terrain. Only embedded views need VGA
pixels for the DOS interface around them.

Run `python3 tools/test-live-hud.py result/bin/stunt-island ../StuntIsl`
after building the host. This requires offscreen GL. The test captures
the GL and Alt+G frames within one script poll, then compares the bottom
panel and the black crosshair at guest pixel centers.

The span list used by slot 3 has this layout: `+4` first row, `+6` last
row, `+8` pointer to the next list (zero ends the chain), and then one
`(x_left, x_right)` word pair per row. The fill clips X to the
range at `2486:91e2`–`91e4`.

Two far span fillers live outside the table. `1000:e930` fills
Gouraud-shaded spans with an 8.8 fixed-point color ramp. It takes an
unrolled path selected by `2486:2fed`. `1000:eb3a` is a second
interpolated filler. Neither appears in the table.

Only the driver writes to the draw buffers. During the intro, every
write the probe saw came from `1000:e7ae`–`f290`. 27% of executed
guest code was the span fill at `e900`–`e9ff`, and 8% was the flip
comparison.

### 3D pipeline

The renderer is split across two segments. A basic-block profile of
the 3D intro shows the stages:

1. `1000:7000`–`7cff` traverses the scene, transforms geometry, and
   selects LOD. Marnetto's detail consumer at `76e8` is in this range.
   It calls into segment `1f59` through the far entries
   `1f59:04e5`, `05d2`, `06b0`, `3c78`, and others.
2. Segment `1f59` (data in its own DS) sets up primitives, clips
   them, and rasterizes polygon edges with fixed-point DDA. It writes
   span lists to `2486:c9fa`. For example, `1f59:08ad`–`090e` builds a
   list and calls the fill.
3. The far thunks in segment `1000` load `DS=2486` and dispatch to the
   driver:

| Thunk | Callers in `1f59` | Operation |
| --- | --- | --- |
| `1000:f365` | 30 | Flat polygon (slot 3) from the span list at `[1952]`, color `[41e8]` |
| `1000:f395`, `f3be` | 2 | Flat polygon (slot 3) |
| `1000:e930` | 3 | Gouraud span fill |
| `1000:eb3a` | 2 | Interpolated span fill |
| `1000:f327` | 2 | Line (slot 2) |
| `1000:f350` | 3 | Pixel (slot 4) |
| `1000:f3c8` | 2 | Scaled bitmap (slot 16), centered on X |

When `2486:806c` is set, the thunks draw in color 0. This is
probably the shadow or silhouette pass.

The SDL3 host hooks the flip's final `ret` (located by signature in
`src/render.c`) and presents each finished frame there. Polling VGA
memory at up to 70 Hz remains as a fallback, for the mouse cursor and for
screens drawn without a flip.

At the driver boundary the geometry is already reduced to integer
320×200 spans. A higher-resolution or stereo renderer therefore needs
geometry from before stage 2. The model interpreter below provides
it.

### Model interpreter

All addresses in this section are in segment `1f59` with `DS=318b`,
from the original release.

Models are threaded bytecode. The far entry `0ec0` runs the program at
ES:SI and dispatches with `lods ax,es:[si]; jmp ax`. A raw opcode N
points to a 9-byte stub at `N×9`. The stub is
`mov word es:[si-2],handler; jmp handler`, so the first execution
patches the program to the handler's address. There are 108 stubs
(`0000`–`03c3`), followed by the divide-fault handler at `03cc`.

`0ec0` stores the light direction at `8072`–`8076` and the LOD shift
at `806e`. It then selects three helpers by whether the object needs
clipping:

| Pointer | Unclipped | Clipped | Role |
| --- | --- | --- | --- |
| `[807e]` | `3994` | `3943` | Line setup and clip |
| `[8080]` | `4794` | `42ce` | Polygon setup, clip, and edge walk |
| `[8082]` | `1ab1` | `1afa` | Project a vertex range |

Vertices are 12-byte records at `4450 + offset`:

| Offset | Content |
| --- | --- |
| `+0`, `+2`, `+4` | x, y, z, rotated into camera orientation, relative to the object |
| `+6`, `+8` | Screen x and y |
| `+0a` | Outcode: 1 z ≤ 0, 2 x ≥ z, 4 x < −z, 8 y ≥ z, 10h y < −z |

The object's camera-space translation is at `8084`, `8086`, and
`8088`. The projection opcode (17, `1a9e`) takes a count and a start
offset and calls `[8082]`, which computes

```
sx = ((x + [8084]) << 8) / (z + [8088]) + [41c8]
sy = ((y + [8086]) << 8) / (z + [8088]) + [41ca]
```

with an integer divide. The focal length is 256 and the frustum is
90° in both axes. The 2D clip rectangle is `41c0` (x min), `41c2`
(x max), `41c4` (y min), and `41c6` (y max). Over 40 seconds of the
intro, a float recomputation from the record and translation matched
all 754,631 stored unclipped screen positions to within one pixel. The
camera-space vertices therefore carry everything a renderer at
higher resolution needs. Only the integer divide discards
precision.

The main primitive opcodes are listed below. A polygon operand list
is a count N followed by N vertex offsets.

| Opcode | Handler | Primitive |
| --- | --- | --- |
| 17 | `1a9e` | Project vertices |
| 20 | `196a` | Set line color `41ea` |
| 21 | `1456` | Line between two vertices through `[807e]`, then `1000:f327` |
| 26, 27 | `190b`, `1938` | Flat polygon: `[8080]`, then `1000:f365` with color `41e8` |
| 28 | `1b75` | Disc (spans built by `4cf9`) or a single pixel |
| 29 | `1c7f` | Ellipse (spans built by `4edd`) |
| 30 | `1e00` | Disc around an axis: `1e4e` builds the ellipse with `4edd`; a zero axis or a degenerate projection jumps to `207c` and draws nothing |
| 40, 78 | `171c`, `17e4` | Shaded polygon: flat with color base + shade, or Gouraud through `1000:e930`, selected by `806b` |
| 41 | `18b4` | Gouraud polygon with explicit per-vertex colors |
| 64, 65 | `1919`, `1947` | Build a span list into `[bx+423e]` and defer the fill |

Helper opcodes 0–10 do vector arithmetic on vertices. 14 and 15 push
and pop the translation, and 16 offsets it. 34 and 39 compute face
normals, 38 computes lighting dot products into `7468`, and 48 and 49
store facing flags in `7c68`. 42–44 branch or order sub-objects by
those flags. 45, 46, and 47 are return, jump, and call. 88 (`19a5`)
branches on depth for LOD.

The polygon setup copies the projected (y, x) pairs to `4250` in
vertex order, duplicated after the last entry for wraparound. The
Gouraud opcodes then overwrite each x word (`4250 + 4i + 2`) with the
vertex's 8.8 color, and `481d` walks the edges into the span list at
`[1952]`. Shaded colors come from `7468[vertex]` plus the opcode's
base color.

Other far entries in `1f59`: `04e5` builds a 3×3 rotation matrix in
1.15 fixed point from three angles (sine table `19aa` and cosine
table `21aa`, 4096 steps per turn). `060a` multiplies matrices,
`06b0` and `071d` transform vectors to 32 bits, and `078a` is atan2.
`07dc` and `0a05` fill the sky and ground on either side of the
horizon with colors `41b6` and `41b8`. `3ce3` draws terrain polygons.
`3c78` fills a clipped 2D rectangle for the user interface.

### Higher-resolution renderer

`--hires` (`src/hires.c`) hooks the interpreter and draws the 3D
primitives again at 4× (1280×800), or at the scale given with
`--hires=N`. The hooks are:

- At `4794` and `42ce`: read the polygon's vertex offsets from ES:SI
  and its records from `4450`.
- At `3994` and `3943`: read the line's two vertex offsets from AX
  and BX.
- At `1000:f365`, `e930`, and `f327`, when called from the
  interpreter: project the saved vertices in floating point, clip
  them to z ≥ 1, fill them at 4× inside the scaled clip rectangle, and
  take the colors from `41e8`, `4250`, or `41ea`. Color 0 is used while
  `806c` is set.
- At the matching return addresses (`1943`, `17da`, `17f6`, `18aa`,
  `39b1`, and others): accept the driver's low-resolution pixels into
  a shadow copy instead of drawing them at 4×.

A memory-write hook over each draw buffer marks every byte the game
writes in a dirty map. At each sync, pixels that are dirty or differ
from the shadow copy are scaled up with nearest-neighbor sampling.
Comparing against the shadow copy alone is not enough. When the game
redraws a pixel with its previous value, for example a sky band over
an unchanged sky, the stale 4× pixels stay visible as ghosts. Write
tracking costs roughly a quarter to half of the emulation speed. The
flip's entry syncs the draw buffer. At the flip's final `ret`, the
dirty rectangles copied into the new draw buffer are copied from the
front buffer's 4× image where the pixels agree. The displayed frame
takes the front buffer's 4× image wherever VGA memory matches its
shadow copy, and scaled VGA pixels everywhere else, for example under
the mouse cursor and on screens drawn straight into VGA memory.

The host finds every hook site by signature. Each return site is the
instruction after a far call. Its signature leaves the call target
open, and the host keeps the one match whose call goes to the
expected thunk, since the same code after a call also appears for
other driver thunks. The renderer's data segment comes from the sky
routine's `mov bp,318b`, and the graphics segment from the thunks'
`mov bp,2486`. The data offsets are those of the original release.
A quickload discards the 4× images, which are rebuilt from guest
memory on the next draw.

#### Terrain

`1f59:3ce3` draws one terrain polygon. ES:SI points to a color word,
a vertex count, and that many near pointers to source vertex records.
The pointers are offsets in the renderer's data segment (`318b` when
the image is loaded at `1000h`), not in the world segment. `3ce3`
switches DS to that segment before it reads a record, and offset 0 is
the first vertex.
For each record whose frame stamp at `+1f` differs from `[19a8]`,
`2c27` rotates the words at `+04`, `+06`, and `+08` by the 1.15
matrix at `80c0..80d0`. It adds the 32-bit camera offset at
`41d4`, `41d8`, and `41dc`, and stores 32-bit camera coordinates at
`+0a`, `+0e`, and `+12` and the outcode at `+1e`. The polygon copies
22 bytes per vertex into 22-byte records at `318b:4450`, which hold
x, y, and z as 32-bit values at `+00`, `+04`, and `+08`, then sx at
`+0c`, sy at `+10`, and the outcode at `+14`. The offset list is at
`196a`, with the count at `1968`. `3d42` sets up and clips the
polygon. It calls the driver thunk `1000:f3be` with CX set to the
color, which returns to `1f59:3d3b`. The projection matches the model
formula. All 45,975 checked vertices matched exactly. The source
words at `+04`, `+06`, and `+08` are the high half of a world
coordinate: one count is 10 feet.

#### Sky

`1f59:0a05` draws the sky as up to 16 bands parallel to the horizon.
It scales `80c2` and `80c8` into `41bc` and `41be`, which are at most
512. The horizon direction is (`80c8`, −`80c2`), and the normal is
(`80c2`, `80c8`), both in that 320×200 pixel grid. Shown at 4:3, the
same horizon in NDC has normal (aspect × the right vector's world Y,
the up vector's world Y). The projected up vector is short by the
square of the aspect and tilts the bands off the island during a roll.
`41b8` counts the bands down from 15. For each
band, `0bc2` steps the vector at `41b0..41b4` by `41b6`, `0x80`, and
`41ba`, starting at y = `0xf800`. It rotates the vector through
`06bb`, which multiplies the 3×3 matrix at SI by (AX, BX, CX). The
results are 32-bit: X in DX:AX, Y in BP:BX, and Z in DI:CX. The point
is visible if the high word of Z is at least `0x100`. The band line
passes through the projected point with endpoints (sx − `41be`,
sy + `41bc`) and (sx + `41be`, sy − `41bc`), clipped by `39b3`. The
first edge is the top clip row `41c4` if `80c8` ≥ 0, otherwise the
bottom row `41c6`. `0c2c` fills the strip between the previous line
(`7450..7458`) and the new one (`745c..7464`) with color
`0xef − [41b8]` through `f365`, which returns at `0ce1`, `0d58`,
`0dd6`, or `0e4d`. When no horizon is visible, `0bab` and `0bb8`
fill the whole view with color `0xd0` or `0xe0`. `41b8` starts at 15.
Each in-front band is `0xef − [41b8]`, so the drawn bands run from
`0xe0` overhead to `0xee` at the horizon. A point behind the eye
before the first success consumes an index. The fill past the last
line uses that formula, except a remaining count of 0 is replaced
with `0xd0` after the sun call. `0xd0` is the ocean; terrain is drawn
over it. `0xe0`–`0xee` is the gradient and `0xef` is the sun.
`0a05` increments `41c6` on entry and decrements it on exit. `0e4e`
draws the sun as a disc of radius `0x600 × [8108]` in direction
`8078..807c` through `4cf9`, using color `0xef`. `07dc` is a
two-color horizon routine
that uses the table at `1948[810c]`. The intro does not use it.

At 4×, the renderer computes each band line in floating point,
classifies every pixel by its signed distance along the normal, and
fills the pixels between consecutive lines.

#### Time of day and lighting

The time of day starts in the scene: byte `0x2E` of the `.SET`
header, and event action 4, whose low 16 bits are a fraction of a
day counted from noon. A `.FLM` or `.TKE` records the resulting sun
angle as snapshot channel 13, next to the brightness and saturation
fades on channels 14 and 15, so playback needs no set. `SETS/TOD.SET` is the
built-in demonstration. Its 27 events step that fraction by about
ten minutes. Most contest sets store 45 in the header byte.
`TAKEOFF` stores 130, `OBSTACLE` stores 164, and `TOD` and
`CITYRDAR` store 216.

The running scene keeps the sun angle as a word at record offset
`0x98`. `64b0` loads that word into `DX` and the words at `+0x9a`
and `+0x9c` into `CX` and `AX`, then calls `6599`. `6599` returns
immediately when those three high bytes match the previous call
(kept at `91ca` through `91cc`). Otherwise:

- `night = clamp(|int16 sun| - 0x2000, 0, 0x4000) >> 8`, from 0
  within three hours of noon to 64 from nine hours on.
- Saturation and brightness are the rounded high bytes of `AX` and
  `CX`, `(hi >> 1) + (hi & 1)`, so 0x40 is unity.
- `keep = (0x80 - (night + (night >> 1))) & 0xff` and the dimmed
  brightness is `(keep * bri * 2) >> 8`, down to a quarter at night.
- The six byte pairs at `32b8` are day and night values of the
  overhead and the horizon sky color: `(00,00) (28,00) (3f,00)`
  and `(34,1a) (34,00) (34,1a)`. A pair `(d, n)` gives
  `d + ((int16)((int8)(n - d) * night * 4) >> 8)`.
- The ramp at `9656` is copied into the source palette at `93b6` as
  `0xe0` through `0xee`: color `0xe0 + i - 1` is
  `top + (int8)(horizon - top) * i / 15` for `i` from 1 to 15, with
  a signed division.
- While `night < 0x20`, `0xd5` and `0xd6` take the day colors at
  `32ca`, `(28,26,26)` and `(1d,1a,1a)`, and `668b` grades `0` through
  `0xd6` with the dimmed brightness and `0xd7` through `0xef` with the
  plain one. From `0x20` on they take the night colors at `32d0`,
  `(3f,2e,00)` and `(38,37,37)`, and the dimmed range ends at `0xd0`,
  so those lamps and the sky ramp stay bright.

The band indexes drawn by `0a05` stay `0xe0` through `0xee`. What
changes is the DAC color of those indexes, plus the sun disc in
`0xef`.

`6511` then calls `6f33` with the same sun angle. `6f33` subtracts
`0x4000` and calls `1f59:05d2` with that angle in `BP` and the fixed
angle `0x071c` in `BX`. `05d2` looks both angles up in the sine
table at `19aa` and the cosine table at `21aa` and returns a 1.15
direction, `(cos a cos b, -sin a, -cos a sin b)` with `a` the
angle less `0x4000` and `b` = `0x071c`. At noon it points straight
down. The caller stores it at `b93a` and stores the negated
vector at renderer `8078`, which is the direction `0e4e` draws the
sun disc along. `0ec0` copies `AX`, `BX`, and `DX` to the light at `8072`. It does
not rotate that vector. The normal draw at `72c2` does, through
`1f59:071d`, before the call. The shadow draw does not.

Shipped resources already contain opcode 38, which is the baked
form of opcode 34. The operands are a byte offset, a count, and
that many int16 x, y, z normals in 1.15. The handler dots each
normal with the light, keeps the high word, clamps it to
`-0x3fff..0x3fff`, negates it, and stores the word at
`7468 + offset`. A negative dot, the side facing the sun, becomes
a positive shade.

Gouraud is on in this build. The option byte at `DS:2fed` is
`0xff`, which leaves renderer `806b` set and the bias byte at
`812e` clear. Opcodes 40 and 78 read one extra word per vertex
after the base-color word. The low nibble of that word is the
count, and on every shipped polygon it equals the vertex count.
Each extra word is a byte offset into the `7468` table. Opcode 40
shifts the shade arithmetic-right by 1. Opcode 78 shifts it by 2.
A negative result is replaced with 0, then the high byte is added
to the base color. In the 240-color scene table a higher index is
the brighter step of the same ramp, so the base color is the
unlit end.

`stunt-film` reads channel 13 and ports `6599` and `6f33`: the sky
ramp, the lamp colors, the night dimming, and the light direction.
Indexes `0xd1` through `0xef` are looked up per frame in the shader.
It does not draw the sun disc. It lights opcodes 36, 37, 40,
77, and 78. Opcodes 40 and 78 are the per-vertex Gouraud path above.
Opcodes 36, 37, and 77 store one flat color and the polygons that
follow keep it until opcode 33. 37 uses the negated shade, so that
face lights when the stored normal faces away from the sun. 77
shifts by 2. 36 and 37 shift by 1. When the base index is 16, the
high byte of the shifted shade loses 2, and a negative byte adds
nothing. That rule is not applied to opcodes 40 and 78. In the
viewer's Y-up space the light is the `6f33` vector with Y flipped,
`(0, -32767, 0)` at noon. A model's own matrix is applied first, the same
matrix that places its vertices. The film pose then rotates the
normal, so pitch and roll move the bright side. The normal draw
rotates `b93a` into object space at `7310` (`1f59:071d`) before
opcode 38 dots it. Island terrain and the scenery hung on the world
tree are still unlit.

`739c` walks the live objects. It skips one without flag bits 0 and
1 (byte `+1`) or without a shape (`+2`), draws the model through
`7057` unless it is the eye object at `922c`, and then calls the
shadow pass `6fc3` when flag bit 2 is set. The eye's own object
therefore keeps its shadow. Planes set bit 2. Cameras, most props,
and the bombs leave it clear, which is why the game's bombs cast no
shadow although their models are several times the size of a real
bomb. The game's shadow is the node whose flag bit 7 is clear.
`71c7` builds the object rotation and clears its vertical row when
object `+1e` is 0. Otherwise it rebuilds that row from the ground
plane `+1e` points at. It then sets `806c` and redraws the model,
so every pixel is color 0.

`stunt-film` follows the same flags (`--all-shadows` overrides them).
It extrudes triangles along the light direction from `6f33` and
counts shadow volume crossings behind each visible surface in the
stencil buffer. Treating each triangle as a caster lets open sheets
such as wings cast shadows. Shared edges with opposite directions
cancel before the draw. The volume sides meet at a point at infinity,
so the projection needs an infinite far plane. The sea gets depth
just for this pass. A single blend darkens pixels with a nonzero
count, even where several shadows overlap.

The game hides the far side of a wing with the facing branches,
opcodes 42 and 43. `stunt-film` walks both sides of every branch
once. For an opcode 42 whose flag an opcode 49 set, the mesh walk
keeps the flag's three points and tags what each side draws, the
guarded code with "facing" and an else part with "facing away".
Code after the branch runs once without a tag, and nested tests
chain. For each placed prop the player tests every flag with the
eye and drops the triangles whose tag fails, discs included. That
keeps a wheel's red hub, which the game draws over a black tire on
the side facing the eye, from losing to the plain disc on the other
side. The other triangles of a polygon opcode (26, 27, 40, 78) are
dropped when their counterclockwise front faces away from the eye.
The top and the underside of a wing are separate polygons with
opposite windings, so only the visible one is drawn. Other discs
and markers stay two-sided, which keeps the far wheel. Terrain,
scenery, and the props that remain are split by the same facing
test: the side facing away is drawn two depth units farther, so a
coplanar pair does not fight.

The painter ranks stop at four, so the last rank holds every polygon
that lies on three or more earlier ones, and its polygon offset can
no longer separate them. Cloud #2 (`3F10`) shows this. It is
completely flat: all of its polygons lie in one vertical plane and it
has no opcode 28 discs, which the game would draw facing the eye like
spheres. The game draws the cloud the same flat way, as dozens of
overlapping fans painted over each other. `stunt-film` draws each run
of consecutive triangles in one plane of that last rank in paint
order without depth writes, and then once more into the depth buffer
alone, so the later fan covers the earlier one as in the game.

#### Results

Over 3,030 intro flips, a prototype of the renderer drew about 149,000 flat
polygons, 37,000 Gouraud polygons, 81,000 lines, 10,000 terrain
polygons, and 8,000 sky bands at 4×. Sampling each 4× frame back down
to 320×200 matches the game's own frame exactly in most frames. In
the rest, under 1% of the pixels differ, all along polygon edges.
The game fills inclusive spans, so its thin slivers cover slightly
more pixels than an exact fill does.

These still come through the low-resolution fallback:

- Uniform sky fills (`0bb0` and `0bbd`). They are flat, so scaling
  them is exact.
- Ellipses and pixels (opcode 29 and the point form of opcode 28),
  which likely include the wheels of the intro biplane.
- The aircraft shadow, which shows stepped edges.
- Bitmaps through `f13b`, such as explosion sprites and trees, and
  font glyphs.

Discs (opcode 28, returning at `1e11`) and the sun (`0ebf`) pass a
span table to `f365`. At `[1952]` in the graphics segment, it holds
xmin, xmax, ymin, ymax, a zero word, and an inclusive (left, right)
pair per row. The renderer turns the left and right ends at each row
center into one polygon and fills it at 4×, which smooths the
outline.

The signatures were checked against the original release only. Patch
#3 was not available for testing, so `--hires` falls back to
320×200 with a message when a site is missing.

### Camera, field of view, and stereo

This section covers the in-flight views that a VR mode needs: the
first-person cockpit view and the pilot view (F9). Addresses are in
segment `1000` with `DS=2486` unless stated otherwise, from the
original release. The values were measured with `STUNT_SCRIPT` runs
that fly the A10 from the airfield's scout list.

#### Per-view call chain

`64ad` sets `BX=b698` (the camera table) and `64b0` calls `6511`
with `AX` set to the camera index (`[8ea0]`, 0 in flight). `6511`
renders one 3D view:

1. `67c3` sets up the camera.
2. `1f59:0a05` draws the sky, or `1f59:07dc` when `[91c4]` is
   nonzero.
3. `739c` draws the scene.

Afterwards `64b0` draws the overlays, for example the "PILOT VIEW"
text through `b3cd`.

`6718` sets the viewport from `AX`=x, `BX`=y, `CX`=width, and
`DX`=height. It writes the clip rectangle to `318b:41c0`–`41c6` and
`91e2`–`91e8`, and the projection center `x + w/2`, `y + h/2` to
`318b:41c8` and `41ca`. The pilot view calls it at `3de0` with
(0, 0, 320, 170). The views observed in flight:

| View | Clip rows | Center | Field of view at f = 256 |
| --- | --- | --- | --- |
| Cockpit | 0–133 | (160, 81) | 64° × 29° (17.6° up, 11.7° down) |
| Pilot (F9) | 0–169 | (160, 85) | 64° × 37° |

The cockpit center lies below the middle of its clip rectangle, so
the horizon sits low in the window above the panel. The panel is a
2D image below row 133, outside the 3D viewport. The black nose in
both views is 3D: `739c` skips the own aircraft (`[922c]`) in its
object loop, and `71c7` draws it separately as a silhouette in color
0 (`806c = ff`). It therefore gets correct parallax in stereo.

#### Camera setup and zoom (`67c3`)

The camera record is `[bx+2e+2·ax]`. For camera 0 it is `9a78`,
which is `[922c]`, the own aircraft. `67c3` reads these fields:

- The 32-bit eye position x, y, z at record `+4`. It is copied to
  `99b6`–`99c0`.
- The angles at `+10`, `+12`, and `+14`. They go to `BX`, `BP`, and
  `SI`, and `SI` is the yaw.
- The look direction `[91d4]`, set by F1–F4. Value 1 adds `4000h`
  to the yaw and swaps and negates `BX`/`BP`, 2 subtracts `4000h`,
  3 adds `8000h`, and 4 calls `5102`.

The zoom is the camera's own value `[bx+7e+2·ax]` times the global
zoom `[9204]`. Camera 0's value is at `2486:b716` and is `2000h` in
flight. `67bf` sets `[9204]` from `AX`. The flight code at `3dc1` and
`2eff` rewrites it to `7fffh` every frame, so poke the camera's value
instead. `67c3` normalizes the product with up to three left shifts
until bit 14 is set. It stores the mantissa in `91ea` and
`318b:8108`, its square in `318b:810a`, and the remaining shift count
in `91ec` and `318b:810c`. The effective focal length is

    f = 256 · (camera zoom / 2000h) · ([9204] / 7fffh),  at most 2048

and the horizontal field of view is `2·atan(160/f)`.

`1f59:04e5` builds the rotation from the angles into `318b:80d2`,
`1f59:0681` transposes it into `80ae`, and `68a3` writes the camera
matrix to `318b:80c0`. Rows 0 and 1 are multiplied by the mantissa
and row 2 is shifted right by `810c`. `6887` then builds a second
matrix at `318b:809c`. The rows are contiguous 1.15 fixed-point
words. Row 0 is camera x (screen right), row 1 is camera y (screen
down), and row 2 is the view direction. On the runway facing world
+x they were (0, 0, −32766), (0, 32765, 0), and (32766, 0, 0). World
y points down, and the eye height on the runway is y = −35998.

Projection is `sx = (x << 8)/z + [41c8]` and
`sy = (y << 8)/z + [41ca]`, and the frustum outcodes compare x and y
against z. Because the zoom is folded into the matrix, the frustum
is always 90° in scaled camera space. Culling, terrain, sky, and the
sun all follow a zoom change with no other patch. Halving camera 0's
zoom to `1000h` (f = 128, 103° horizontal) renders a consistent wider
view, including the nose silhouette. Smaller values are untested.

#### Eye position

`739c` loads the eye from `99b6`–`99c0`, as x in `DX:AX`, y in
`BP:BX`, and z in `DI:CX`. It calls `1f59:03f5`, which stores the
32-bit camera translation R·(−eye)/2 in `318b:41d4`, `41d8`, and
`41dc`. Camera-space units are half world units. The traversal also
keeps the negated eye in `b940`–`b94a`.

A code hook at the entry of `6887` (linear `16887`) can still change
the eye, because the matrix is already built and the eye copy has not
been read yet. Adding `N · row0/|row0|` to the three dwords at
`99b6` moves the eye sideways by N world units. Offsets of ±3000 and
±30000 gave the expected parallax: the nose shifts most, distant
terrain least, and the sky not at all.

At a displayed 195 mph the eye moved 3,504,078 units in 2 s, which is
about 6,100 units per foot or 20,000 per meter. The cockpit eye is
then about 1.8 m above the runway. A 64 mm interpupillary distance is
about 1,280 units, or ±640 per eye.

#### Scene traversal (`739c`)

`739c` draws everything after the sky. It first calls `735d`, which
sets the renderer's lighting globals, and passes the eye from
`99b6`–`99c0` to `1f59:03f5` and `1f59:361d`. Then it works in two
phases.

**Dynamic objects.** The scene record at `BX=b698` lists its objects
at `+2e`, with the count at `+1e`. In flight the list holds the own
aircraft `9a78` and `9ad2`. Camera *i* views from object
`[b698+2e+2i]`, with zoom `[b698+7e+2i]`. An object record holds:

| Offset | Contents |
| --- | --- |
| `+1` | Flags. Bits 0 and 1 must both be set to draw. Bit 2 adds a pass through `6fc3`. |
| `+2` | Model |
| `+4`, `+8`, `+c` | x, y, z, 32-bit 16.16 fixed point |
| `+10`, `+12`, `+14` | Angles; `+14` is the yaw, 4000h per quarter turn |
| `+1e` | Near pointer to the shadow's ground plane, or 0 for a level plane |
| `+20`, `+22` | When `+22` is nonzero, `6fc3` uses this height instead of `+1e` |

The loop skips `[922c]`, the object the camera sits in. `7057`
transforms each remaining object to camera space with `8796` and
`1f59:06b0` (matrix `318b:80c0`). It reads the model header through
`d53` (`ES` = model: radius at `es:4`, scale shift at `es:8`, flags at
`es:9`). The resource bytes start at ES:2, so those are file offsets
2, 6, and 7. Opcode 13 keeps the high word of the 1.15 product and
then arithmetic-shifts it by the count `0ec0` stored at `806f`. An
unrotated file coordinate V is `V*10/2^(file byte 6)` feet. `70d3`
culls against the frustum:

    |x| ≤ (z + r') · [91ea] · [91ee] >> …      and the same for y with [91f0]

Survivors become 16-byte nodes taken from the pool at `b94e` (`[9220]`
is the next free node) and linked into the list at `be4e`. They are
drawn later, sorted into the world tree.

**World tree.** The static island is a tree of nodes starting at
offset 0 of the world data. That data is the executable's stack
segment. Loaded at segment `1000h`, SS is `3E3Ah` and the bytes sit
at image offset `2E3A0h`. The stack and the tree share the segment;
the top of it is the `C3` fill the DOS loader uses for the stack.
`[bp+0]` is twice the node type, the byte index into the jump table
at `2e2e` (`jmp [bx+2e2e]`). The handlers are:

| Type | Handler | Node |
| --- | --- | --- |
| 0 | `7450` | Translate by x, y, z, then continue at `[bp+8]` |
| 1 | `766e` | Bounding sphere (radius `[bp+4]`), culled with `91ee`/`91f0`, then the LOD test at `76e8` |
| 2 | `7487` | Group: child `[bp+2]`, next `[bp+4]` |
| 3 | `74b9` | Split on the x axis. Partitions the dynamic list (`927c`/`927e`) and draws the far side first. |
| 4 | `74bd` | Split on the z axis, like type 3 |
| 5 | `77d2` | Model containing dynamic objects, drawn depth-sorted |
| 6 | `7927` | Sphere cull plus maximum distance `[bp+2]`, child `[bp+c]`, next `[bp+e]` |
| 7 | `7986` | Terrain patch. Drawn by `1f59:3ce3` when `normal·eye_high − d < 0`. |
| 8, 9 | `75d2`, `7620` | Diagonal splits |
| 10 | `7597` | Child list |
| 11 | `746f` | Translate by x and z |

The translation accumulates as a 32-bit camera-relative position in
`b940`–`b94a`. The x, y, and z words on a translate node are the high
half of that position, the same 10-foot unit as a 16.16 set prop.
Terrain vertices are not translated: `2c27` multiplies the int16
triple at the vertex by the camera matrix. A type 5 node places the
RES model named by `[bp+2]` (the same archive and index word as a
film shape; zero skips) at the accumulated translation, plus the
model header's Y bias. That bias is the word at `es:6` (file offset
4) negated and shifted by the byte at `es:8` (file offset 6). A
second table at `2e46` is identical
except that type 1 goes straight to `76e8`. A node's children use it
once the node's sphere is known to be inside the frustum.

**Level of detail.** `76e8` computes `[bp+6] − r/2`, multiplies it by
`[91f2]`, and compares the result with the node's depth. When the node
is far enough away, `7719` draws the coarse model `[bp+2]` through the
model interpreter `1f59:0ec0`. It copies the matrix `80c0`, or `809c`
when bit 0 of the model flags `es:9` is set, to `318b:808a` and the
camera-relative position to `8084`. Otherwise it descends into the
detailed child `[bp+8]` through table `2e46`. `[91f2]` is the zoom
mantissa times the detail word at `[2fea]` (word 0 of `GAME.VAR`)
times 2, so zooming in raises the detail. `--lod8` patches this
multiply.

**Frustum factors.** `6718` stores `91ee = max(right − cx, cx − left)
<< 8` and `91f0` the same for y. Every sphere and object cull uses
them. In the pilot view they are A000h and 5100h. They are 16-bit, so
a viewport can extend at most 255 pixels from its center in each
direction. A wider viewport, or a viewport whose clip rectangle
extends past the 320×200 buffer, needs a patch to these products.

#### Hook points for wider views and VR

- The camera matrix and the eye are final at `6887`. Changing `80c0`
  there and the eye at `99b6` moves every later stage together: the
  object cull in `7057`, the world-tree culls, the LOD, terrain, and
  the sky. Changes made after `739c` starts reach only part of the
  scene.
- The frustum is fixed by the viewport alone. To render past the
  pillarbox edges, keep the clip rectangle inside the buffer but move
  the center `41c8`/`41ca` and `91ee`/`91f0` consistently, and run
  `6511` once per strip. This keeps every cull consistent with what
  is drawn.
- `6511` reads and writes guest state (the node pool, `920a` in
  `735d`, and the overlay text at the scene record's `+fe`), so an
  extra pass has to run on a snapshot of guest memory or restore the
  state afterwards.

#### Widescreen side passes

`--wide` (`src/wide.c`) applies the hook points above to fill the
pillarbox beside full-width views (clip rectangle 0–319).

1. A code hook at `651c`, before the camera setup, saves the CPU
   context and the 1 MB address space and stops emulation.
2. The left strip uses columns `0..W-1` with projection center
   `cx + W`. The right strip uses columns `320-W..319` with center
   `cx - W`. The sky clip spans the strip and the shifted projection
   center. When every horizon line misses the clip, the sky routine
   chooses a uniform sky or water color from the camera orientation.
   Including the center lets it see horizon lines between that point
   and the strip. The VGA and high-resolution rasterizers clip the
   resulting spans and polygons to the strip throughout. At `653c`
   the host narrows the renderer clip for the scene traversal. The
   horizontal frustum factor `91ee` uses the strip's far edge. The row
   bounds and `91f0` stay unchanged. At
   `6541` the host copies the strip out of the draw buffer and restores
   the guest state.
3. Emulation resumes at `651c`, and the hook lets the main view run
   once. The strips go into the frame at the next flip.

The 3D clip of the renderer keeps |x| ≤ z, which is 256 pixels from
the center, so each strip can be at most 95 pixels wide beside a view
centered at 160. 16:9 needs 53. The code hook at `6541` stops the pass
and marks the strip ready. A pass that returns to `651c` left the view
and is abandoned.

While a pass runs, a due timer or Sound Blaster interrupt is delivered
on the guest parked at camera setup. When the handler returns, the
host saves the updated guest state and resumes the side pass at the
block where it paused. The timer handler can enable interrupts while
waiting for Sound Blaster completion, so the host also services nested
interrupts during that wait. Both passes share the original camera
snapshot, and the main view resumes with the handler's changes.

The side passes see objects that the main view culled. Their models
are not in the model cache, so the LOD code at `7719` calls the cache
lookup at `0d53`. On a miss it loads the model through `024b`, which
opens the file named by the table at `6278` (open with AX=3D00h, then
seek, read, and close). The host allows these read-only calls during
a pass, but only on the handles the pass opened itself, and closes
any left open. Any other interrupt or port access abandons the pass.
Divide faults go to the renderer's recovery handler, as in the main
view. Because guest memory is restored, the cache forgets those
models, and the next pass loads them again from the host's page
cache. The two passes add about 3.5 ms per view (8 ms at most) in the
flight scene.

With `--hires`, the high-resolution hooks stay active during the
passes. They read the clip rectangle and projection center from guest
memory, so they draw each pass into the scaled draw surface at the
strip's position. `hires_pass_begin` saves that surface (image, shadow,
and dirty map) and the primitive state first. `hires_pass_end` syncs
the pixels that the pass wrote outside the hooked primitives, copies the
scaled strip out, and restores the saved surface. Restoring guest
memory with `uc_mem_write` does not fire the write hooks, so the
restored surface and the restored draw buffer agree again. At
`--hires=4` both passes take about 6 ms (12 ms at most), and about
8 ms at `--hires=8`.

The cockpit view ends at row 133, where the 2D panel begins, so the
strips there cover only the rows above the panel.

#### VR rendering plan

These steps are a proposal. Only the zoom change and the eye offset
above were tested.

- Render each eye by running `67c3`, the sky, and `739c` once per
  eye. Offset `99b6` along row 0 by ±IPD/2 at `6887`. The `--hires`
  primitive hooks capture each pass into its own buffer.
- Set the field of view per eye through camera 0's zoom. Use the
  viewport and the center at `41c8`/`41ca` for an asymmetric
  frustum.
- Apply head tracking by composing the head rotation into `80c0`
  at `6887`, before `809c` is derived from it, and keep the scale of
  rows 0–1 and the shift of row 2.
- Draw the cockpit panel, which is 2D, as a separate textured quad
  instead of part of the 3D view.

## Native SDL3 video

`nix build .#frame-viewer` builds the native framebuffer viewer.
It accepts a 64,768-byte file with 64,000 row-major pixel indices
followed by 256 RGB triples of 6-bit VGA DAC values. The viewer uses
nearest-neighbor scaling and opens at 640×480 for the original 4:3
display aspect. Press Alt+Enter to toggle fullscreen. With an output path
it renders directly to a 320×200 BMP.

To compare with a reference BMP from the DOSBox-X capture, sample it
at native resolution and reconstruct an indexed palette. The packer
requires exact VGA colors. It preserves displayed colors and assigns
fresh palette indices.

```sh
magick capture.bmp -sample '320x200!' -depth 8 RGB:capture.rgb
python3 tools/pack-vga-frame.py capture.rgb -o capture.frame
nix run .#frame-viewer -- capture.frame
SDL_VIDEODRIVER=dummy nix run .#frame-viewer -- capture.frame rendered.bmp
magick rendered.bmp -depth 8 RGB:rendered.rgb
cmp capture.rgb rendered.rgb
```

Both the intro countdown and a 3D intro frame matched pixel-for-pixel.
This verifies the SDL3 presentation path in isolation. The executable
host still needs to supply framebuffer and DAC writes at runtime.

## SDL3 startup host

See [Controls](CONTROLS.md) for keyboard shortcuts and gamepad mappings. The
[README](../README.md) documents the host command line.

From the repository root, run the original executable from an extracted
copy of the archive.

```sh
nix run .#stunt-island -- /path/to/StuntIsl/STUNT.EXE
```

The host loads and relocates the LZEXE 0.91 image at segment `1000h`.
The interpreter in `cpu.c` executes the original 16-bit code. Linux handles early DOS
memory and file services, including resource searches. The SDL3 host
writes `GAME.VAR` to the XDG configuration directory described in the
[README](../README.md). SDL3 presents the guest's mode 13h framebuffer and
VGA DAC writes.

The original executable displays the Disney Intro Reel countdown and
plays the intro after it expires. Press Escape during the countdown to
reach the island menu. The original release asks the manual question
there. The window pointer controls the game cursor directly. Press F12
to toggle relative capture. Switching to another window releases capture.
Alt+Enter toggles fullscreen while keeping the 4:3 aspect ratio.

The game reads relative motion with `INT 33h AX=000Bh`. For uncaptured
input, the host hooks the software cursor update after the game stores
those mickeys and supplies the difference between the current guest
cursor and the SDL pointer. The game still applies its cursor axis
locks and redraws the cursor itself.

The host delivers PIT interrupts and plays 8-bit mono Sound Blaster PCM
through SDL3 using port `220h`, IRQ 7, and DMA channel 1. The Roland
music driver uses MPU-401 UART ports `330h` and `331h`. The trace showed
reset and UART commands (`FFh` and `3Fh`) and channel MIDI messages.
The host acknowledges the commands and mixes FluidSynth output through
SDL3. The default GeneralUser GS bank approximates the original music.
MT-32 custom timbres and AdLib synthesis are outside this path.

The original driver feeds the engine sound in roughly 18 ms blocks.
It starts each new transfer from the previous block's interrupt.
With `--gl` or `--vr`, a single draw and pixel readback can take 10 to 20 ms.
The host gives the hidden GL context to a worker, and the game does not wait
for it.

The game's clock runs at 50 Hz. A frame moves everything by the ticks since the
last one, while the game can make several hundred frames per second. At the
flip's final RET, `live_step` keeps a copy of the view as a step, or replaces the
last step if no tick has passed. Steps are placed on a line of time by their
ticks, which follows the guest's clock slowly, because they arrive unevenly.
When the worker is idle, `live_draw` gives it the view for the present moment
minus a small delay, with the camera and all objects interpolated between
two steps. Changes of the view, objects that jump and turns of more than 45
degrees in a step are not interpolated. The instruments are those of the last flip.
**Display → Motion → Game** shows only the steps.

In a landing with 50 ticks per second, this shows about 60 pictures per second instead of
47 on a Radeon RX 6700, and the camera is off from an even motion by 2 ms instead of 7 (root mean
square). `--fps 20` still shows more than 50 pictures.

Most of the scenery's geometry is the furrows of the fields, which are strokes:
80000 in a view of `LAND.SET` and 120000 in one of `TRAIN.SET`. The scenery
never moves, so each placement stays in a vertex buffer from when it is first
seen, and the vertex shader widens the strokes. `prepare_scenery` only
runs the facing tests and picks indices, and the GPU tells the front of a polygon from
its back. On the same machine this takes 1 ms per view instead of 6 to 9, and the
draw calls 0.4 ms instead of 3 to 4. The first view of a scene takes about 40 ms, as
does one that finds the buffer full. The stacked rank, lines, wireframe, the
tinted steps of the model viewer and the browser still place their triangles
on the CPU.

To check engine audio without microphone or speaker latency, capture SDL's
output during the approach. Run once with `--gl` and once without, keeping
the two recordings separate. SDL prints the sample format, channel count
and rate for the raw file. Check the continuous engine sound after the
flight starts for repeated silent intervals. Startup has intentional gaps.

```sh
printf '11 quit\n' > /tmp/land-audio.script
SDL_AUDIO_DRIVER=disk SDL_AUDIO_DISK_OUTPUT_FILE=/tmp/land-gl.raw \
  STUNT_SOUNDFONT= STUNT_REPORT=2 STUNT_SCRIPT=/tmp/land-audio.script \
  nix run .#stunt-island -- --gl --set ../StuntIsl/SETS/LAND.SET ../StuntIsl/STUNT.EXE
```

Set `STUNT_TRACE=1` to log software interrupts. For a bounded headless
smoke test, pass `--output` with a BMP path to capture the last visible frame.

```sh
SDL_VIDEODRIVER=dummy nix run .#stunt-island -- \
  --output startup.bmp /path/to/StuntIsl/STUNT.EXE
```

The archive's executable produces 248,460 relocated bytes and 248
relocations. It reaches `INT 21h` at `1000:61f3` with `AH=4Ah` and
`BX=3D39h`, then `INT 10h` at `1000:e6ce` with `AX=0013h`.

### Disney Patch #3

Disney's official Patch #3 removes the manual question. Download
`SIPatch.zip` from the [Stunt Island Files Archive](https://armknechted.com/sicentral/sifiles/index.html).
The installer extracts the update into a new copy of your game
directory and retains the existing `GAME.CFG` settings. It reads the
update's self-extracting archives directly on Linux.

```sh
nix run .#patch3 -- /path/to/StuntIsl /path/to/SIPatch.zip /path/to/StuntIsl-patch3
nix run .#stunt-island -- /path/to/StuntIsl-patch3/STUNT.EXE
```

The original archive's Sound Blaster configuration works with both
executables. The updated driver uses auto-initialized 8-bit transfers,
while the original driver submits single-cycle buffers.

### Extended draw detail

Pass `--lod8` before the executable path to enable Alberto Marnetto's
8× detail change. The host applies it to the unpacked memory image
after finding exactly one matching renderer instruction sequence.
The original executable stays on disk. Higher detail can slow down
complex scenes. [Marnetto's write-up](https://marnetto.net/2024/11/20/tweaking-stunt-island)

```sh
nix run .#stunt-island -- --lod8 /path/to/StuntIsl/STUNT.EXE
```

### Renderer divide recovery

The original game installs interrupt vector 0 at `1f59:03cc` with
the current load segment. For faults in its own segment, the handler
jumps to a continuation the renderer set before the calculation.
Forcing a zero divisor at `1f59:2058` resumed at the renderer's
recovery path and allowed the intro to keep rendering. This is a
CPU fault, so the interrupt frame contains the faulting IP itself.

### Joystick controls

The joystick path lives in the load segment, with data in segment
`2486`. All addresses are from the original release. `src/controls.c`
finds each routine by its instruction signature.

| Address | Observed behavior |
| --- | --- |
| `1000:066d` | Times all four port `201h` axes: BX (A X), BP (A Y), SI (B X), and DI (B Y). `2486:6240` is the mask of axes that answered. |
| `1000:06ef` | Joystick sampler. Stores the buttons at `623f`, then the converted X, Y, and throttle at `6239`, `623b`, and `623d`. |
| `1000:070e` | INT 8 hook. Loads DS and calls the sampler before chaining to the old timer. |
| `1000:0542` | Scales X and Y with the calibration triples at `2ff6` and `2ffc` (minimum, center, maximum). If `6240` bit 3 is set, scales the throttle from DI with `3002` (full power) and `3004` (idle). SI is measured but never used. |
| `1000:033e` | Interactive calibration. Runs from Alt+J, or at startup when the X center is 0 or a throttle axis exists and `3004` is 0. |
| `1000:a6b3` | Flight input. Ailerons `33d2` = X>>5 and elevator `33d0` = Y>>5. Only while button 2 is held and Independent Rudder (`2ff0`) is on does the rudder `33ce` get X>>11; otherwise it is 0. With a throttle axis, engine power `33d4` = (~`623d`)>>4 every frame. |
| `1000:3999` | Keyboard power: `+`/`=` and `-` step by `51h`, Backspace sets 0, digits n set n×`199h`, and `0` sets `fffh`. |

`GAME.VAR` is loaded at `2486:2fea`. Its bytes 12–27 are the
calibration table. `GAME.CFG` byte 0 selects the device: 0 joystick,
1 mouse, 2 keyboard, 3 joystick with throttle. Device 3 keeps
`6240` bit 3, so the throttle axis survives startup.

The game therefore has no independent rudder axis, only the
hold-button-2 mode. The host patches the image in memory so the
controller can be connected or removed during play.

- After the mouse reset, the device selector at `642e` calls the timer
  installer at `06d6` directly. This places the joystick handler in the
  INT 8 chain before the sound driver hooks it. A guard in the skipped
  selector code runs the sampler only in joystick mode. Keyboard mode
  uses the same axis and button fields and must keep its own values.
- At the first mode 13h switch the host records the configured input
  device at `91b2`. On connection the host selects mode 0, sets the
  four-axis mask at `6240` to 0Fh and supplies its calibration table.
  A late connection initializes the lever from the current power at
  `33d4`. Removing the last pad clears the samples and restores mouse
  or keyboard mode. A quickload reconciles the saved mode with the
  currently connected controller.
- The calibration routine starts with `ret`. Its body becomes a code
  cave that the INT 8 hook calls. The cave reads port `201h`, runs the
  rest of the sampler, scales joystick B X with the X calibration, and
  stores it, shifted right by 11, in a word in the code segment.
- The flight input keeps the button 2 mode. Otherwise it stores stick X
  in the ailerons and the cave's word in the rudder, with the same ±16
  scale as the button 2 rudder.

Patch #3 has not been checked against these signatures. If any of them
fails to match, the host leaves the executable unchanged.

### Flight physics and the pitch and roll dead zones

These addresses are for the original `STUNT.EXE`. At `1000:38d7` the
take setup selects the standard aircraft physics callback `1000:a979`
and stores it at `[si+30h]` at `1000:38ee`. The branch at `1000:a9b6`
selects the airborne path at `1000:ab0e` or the ground path at
`1000:a9ce`. In the airborne path, `[si+3ah]` is the current speed
in units of about 12.02 per mph.

| Address | Airborne update |
| --- | --- |
| `1000:8cd9` | Computes elapsed ticks as `[9206h] - [920ch]`, saves the current counter at `[920ch]`, and writes the difference to `[922ah]`. The timer callback at `1000:998c` increments `[9206h]` during flight. Its PIT divisor is `5d38h`, nominally 50 Hz. |
| `1000:ad0f`–`ad3b` | Computes a target pitch rate from the elevator command `[33d0h]`, aircraft coefficient `[33feh]`, and speed. Each signed multiply takes bits 8–23 of the product. The result is clamped to ±655. |
| `1000:ad3c`–`ad5f` | Computes the corresponding roll target from `[33d2h]` and `[33fch]`, clamped to ±1311. |
| `1000:ad60`–`ad7d` | Limits the change to the stored roll rate `[33d6h]` using aircraft coefficient `[3400h]`. |
| `1000:ad7e`–`ad9b` | Limits the change to the stored pitch rate `[33d8h]` using aircraft coefficient `[3402h]`. |
| `1000:ad9c`–`adbf` | Multiplies the stored pitch and roll rates and rudder command by elapsed ticks. Passes the angular increments to `1000:6ea2`, which transforms them into aircraft attitude. |

The pitch limiter has two unsigned multiplies. The first leaves the
low word in AX for the second multiply. The second leaves the integer
limit in DX. Its low word in AX is discarded.

```asm
ad7e  a1 02 34       mov ax, [3402h]
ad81  f7 26 2a 92    mul word [922ah]
ad85  f7 64 3a       mul word [si+3ah]
ad88  2b 0e d8 33    sub cx, [33d8h]
ad8c  3b ca          cmp cx, dx
ad8e  7c 02          jl  ad92h
ad90  8b ca          mov cx, dx
ad92  03 d1          add dx, cx
ad94  7f 02          jg  ad98h
ad96  2b ca          sub cx, dx
ad98  01 0e d8 33    add [33d8h], cx
```

In C, the shared limiter below reproduces the pitch and roll updates
over the normal flight range:

```c
#include <stdint.h>

static int16_t slew_aircraft_rate(int16_t current, int16_t target,
                                  uint16_t coefficient, uint16_t ticks,
                                  uint16_t speed)
{
    uint16_t scaled = (uint16_t)((uint32_t)coefficient * ticks);
    int32_t limit = ((uint32_t)scaled * speed) >> 16;
    int32_t change = (int32_t)target - current;
    if (change > limit)
        change = limit;
    if (change < -limit)
        change = -limit;
    return (int16_t)(current + change);
}
```

When `coefficient × ticks × speed < 65536`, the permitted change in
rate is zero. Each update discards that fraction, so repeated frames
can leave the rate stuck at zero indefinitely. The HUD at `1000:50b2`
uses the control command directly, upstream of this limiter. Stall
handling is separate, at `1000:ac74`–`acfb`.

#### Guest trace

The trace used a copy of `BILLBRD.SET` with a level start at 4,000 ft
and its events disabled. The 747 runs substituted shape `7f23h` from
`MIDAIR.SET` and set the indicated starting speed. A code hook
supplied fixed elevator and aileron commands of +511 at `1000:ad0f`
and read the pitch target, both limits in DX, and the resulting pitch
rate. The table shows early airborne frames at the indicated elapsed
tick counts.

| Aircraft and speed | Cap | Ticks | Pitch target | Pitch limit | Roll limit |
| --- | ---: | ---: | ---: | ---: | ---: |
| Cherokee, 90 mph | 10 FPS | 4 | 23 | 1 | 7 |
| Cherokee, 90 mph | 20 FPS | 2 | 23 | 0 | 3 |
| Cherokee, 90 mph | 50 FPS | 1 | 23 | 0 | 1 |
| 747, 250 mph | 50 FPS | 1 | 69 | 1 | 0 |
| 747, 275 mph | 50 FPS | 1 | 75 | 1 | 1 |

The Cherokee's pitch coefficient is 22. At 90 mph (speed word 1081),
the limiter starts advancing the pitch rate at three ticks per
update. At two ticks, the same coefficient needs about 124 mph to
produce a nonzero limit. At one tick, it would need about 248 mph.
The 747's roll coefficient is 20, so a one-tick frame first produces
a nonzero roll limit at speed word 3277, about 273 mph. Its pitch
coefficient of 25 crosses the same threshold at about 218 mph.

With `--fix-flight` (the default), `src/flight.c` replaces the two rate limiters
with a code hook at the start of the matched sequence. A short jump
then resumes the guest's attitude integration at `1000:ad9c`. The
replacement preserves the fractional rate for each axis in the host
and writes the whole part to the existing guest rate words. It clears
the fractions when the guest resets the rates at take setup or
landing. The quicksave captures the fractions with the rest of the
guest state.
