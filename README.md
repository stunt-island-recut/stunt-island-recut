# Stunt Island on Linux

An SDL3 host for the original 1992 DOS release of Stunt Island. Its
own CPU emulator runs the original x86 code while the host provides Linux file access,
SDL3 video, mouse and gamepad input, Sound Blaster PCM, and MPU-401
MIDI playback. Some DOS services are still pending.

You’ll need the original game. Pass either an extracted game directory’s
`STUNT.EXE`, or the GOG installer `setup_stunt_island_*.exe`. That
installer is Inno Setup. The host unpacks the `app` tree with
`innoextract` (no Wine) into `$XDG_CACHE_HOME/stunt-island` and runs
`app/STUNT.EXE` from there. The same command by hand is:

```sh
innoextract -e -m -d /tmp/stunt-island -I app setup_stunt_island_2.0.0.3.exe
```

| SDL3 host files | Directory | Default directory |
| --- | --- | --- |
| Settings (`GAME.CFG` and `GAME.VAR`) | `$XDG_CONFIG_HOME/stunt-island` | `~/.config/stunt-island` |
| Savegames, pilots, and other files written by the game | `$XDG_STATE_HOME/stunt-island` | `~/.local/state/stunt-island` |

Unset, empty, or relative XDG home paths use the defaults above.
The host uses existing settings and saves from the extracted game when
there is no user copy. Settings can also come from
`stunt-island` in `$XDG_CONFIG_DIRS` (default `/etc/xdg`), in search
order before the extracted game. The DOSBox-X launchers use the
original game directory for settings and saves.

## Run and build

```sh
nix run .#stunt-island -- /path/to/StuntIsl/STUNT.EXE
nix run .#stunt-island -- --help
nix build .#stunt-island
```

Without a game, the port uses `$STUNT_ISLAND_DATA`, or asks for `STUNT.EXE` or the
GOG installer in a window and remembers it.

See [Controls](docs/CONTROLS.md) for keyboard shortcuts and gamepad mappings.
[Reverse-engineering notes](docs/REVERSE_ENGINEERING.md) cover the startup
trace, original executable, and reference capture workflow. File
formats from the original game are listed in
[docs/formats/OVERVIEW.txt](docs/formats/OVERVIEW.txt).

## Watch films in a browser

Open the [online film player](https://stunt-island-recut.github.io/film-player/)
or run `nix run .#film-player-wasm` and open [the local player](http://127.0.0.1:8000/).
Run `nix run .#film-player-wasm -- --help` for server options.
Both `--port 8080` and a single `8080` change the port.

Click a thumbnail to play a film. Each one shows the film's length,
director, year and description. Search by any of these or by filename,
and sort by title, year or length.
When the [archive mirror](https://github.com/stunt-island-recut/stunt-island-archive)
is available, the player loads its index automatically and fetches only
the selected film and resources, checking their SHA-256 digests.
The thumbnails and film details come from the mirror's `catalog.json`.
Films you open yourself get them too if the archive has the same file.
Others show their filename and length.
The films in [`films/`](films/README.md) come with the player. Search
for `recut` to list them. The build contains no game data, so they need
the archive's `GAME.ALL` or a game folder for the island and its models.

The address names the film that is playing, so it can be bookmarked or
shared, and the back button returns to the previous film. **Copy link at
current time** adds the position. Times can be written by hand too, as
in `#film=Recut/PELICAN.FLM&t=54`, `t=1:05` or `t=1m5s`. A film opened
from a link waits for a click, since browsers keep a page silent until
then. Links to films from a local ZIP or folder work once it is open.

Use **Open ZIP or files** to select the original
[Stunt Island Archive 2026](https://armknechted.com/sicentral/newpage/SIArchive.html)
ZIP instead. The player extracts individual entries locally. No files
are uploaded. **Stunt Island Archive** returns to the hosted collection.

For the same default library locally, check out the mirror alongside
this repository and run `python3 ../stunt-island-archive/library.py --symlink`
once before starting `nix run .#film-player-wasm`. The launcher serves
the generated library at `/stunt-island-archive/files/`. The standalone
Nix build remains independent of the mirror.

- The archive has 566 films. 286 have matching MAKEONE packs, and
  two takes also share those packs. The other films and takes use packs
  built with [`tools/make-pack.py`](#building-packs). All of them appear
  immediately, with identical copies listed once. A few lack custom
  sounds or models that the archive does not have.
  The player finds the closest `PLAYONE.EXE` and `PFONT.BIN` in the
  collection, falling back to the shared NewPLAY files. The archive's
  `BRIEFING.ALL` has a truncated final cue, which the player skips.
- For loose files, select the film, matching `.ALL`, `PLAYONE.EXE`
  and `PFONT.BIN` together. See [MAKEONE films](#playing-makeone-films).
- **Add game folder** makes unpacked films and takes available too.
  Choose an extracted game directory containing `STUNT.EXE` and
  `RES/PLANES.RES`. A film's `.ALL` pack beside it adds custom models.
  Without the pack, models or sounds absent from the game may be missing. The browser cannot unpack a GOG installer.

Click the picture or press Space to pause and resume. A click also
returns keyboard focus to the player. The arrow keys seek, M opens the menu and O opens the player's
own film list, which switches films in fullscreen and in VR too. It holds
every playable film with its length, in the page's sort order. Films start in 4:3. Press **W** in film view to switch between
4:3 and the window's aspect ratio. Hover along the bottom to see times
and frame counts, or click there to seek. The timeline hides after one
second. Use the page's **Full screen** button for browser fullscreen.
The browser build uses SDL3, WebGL, the portable digital sound decoders
and TinySoundFont for XMIDI. A film with XMIDI loads the 31 MiB
GeneralUser GS SoundFont from the same site.

On a WebXR headset, open the player over HTTPS, start a film and
choose **Enter VR**. Look around from the film camera, use the trigger
to pause or resume, point at the timeline to seek, and squeeze the grip
to recenter. A or X opens the menu, where **Open film** switches to
another film without leaving VR. **Exit VR** returns
to the same film on the page. The button is greyed out while VR is
unavailable; click it to see why. See [WebXR playback](docs/vr.md#webxr-playback).

### Play from another device

The local server listens on `127.0.0.1:8000` by default. To share the
player and any local archive on a trusted network, run

```sh
nix run .#film-player-wasm -- --host 0.0.0.0 --port 8080
```

Open the computer's LAN address on the other device, for example
`http://192.168.1.42:8080/`. To listen on just one interface, give
`--host` that interface's IP address. Anyone who can reach the server
can download the files it serves.

WebXR needs a secure context. For Wi-Fi, add
`--cert cert.pem --key key.pem` and use an HTTPS address that matches
a certificate the headset trusts. For an Android headset connected
over USB with debugging enabled, keep the default server settings,
run `adb reverse tcp:8000 tcp:8000` and open `http://localhost:8000/`
on the headset.

### Static hosting

For static hosting, `nix build .#film-player-wasm` produces the site in
`result/`. Serve its contents over HTTP with `.wasm` files served as
`application/wasm`. Deploy `index.html` together with its `assets-*`
directory. Each build has distinct asset URLs so browsers keep the
JavaScript and WebAssembly versions together. Serve a fresh `index.html`
on reload. Nix store timestamps are identical across builds.

No game, player executable or archive film is included, only the films
from `films/`.
Emscripten, esbuild, SDL3 and GeneralUser GS come from the flake's
nixpkgs. The sources of [zip.js](https://github.com/gildas-lormeau/zip.js)
and [TinySoundFont](https://github.com/schellingb/TinySoundFont) are
pinned in `wasm.nix`.

### Project website

Build the [project website](https://stunt-island-recut.github.io/) with
`nix build .#website`. Preview it with
`python3 -m http.server 8000 --bind 127.0.0.1 --directory result`.
The build combines the homepage in `website/`, sample films and sets in
`/downloads/`, and the browser build in `/film-player/`.

The [Pages repository](https://github.com/stunt-island-recut/stunt-island-recut.github.io)
checks this repository’s `master` branch hourly and deploys new revisions.
For immediate updates on push, set the Actions secret `SITE_DISPATCH_TOKEN`
in this repository to a fine-grained token with **Actions** read and write
access to the Pages repository.

## Command-line reference

Everything after the first `--` in a `nix run` command goes to the app.
Use `-h` or `--help` for application help. The app itself also accepts
`--` to end option parsing, which lets you pass paths beginning with a
hyphen.

| Nix app | Arguments |
| --- | --- |
| `stunt-island` | `[--original] [--gl | --vr] [--lod8] [--hires[=N]] [--wide] [--fullscreen] [--fps N] [--fix-flight \| --no-fix-flight] [--set FILE.SET] [--no-fail] [-o\|--output FILE.bmp] STUNT.EXE`. `STUNT.EXE` may be the executable inside the game directory, or the GOG Inno Setup installer. |
| `patch3` | `GAME_DIRECTORY SIPatch.zip NEW_GAME_DIRECTORY`. Install Disney's official update into a new copy. The destination's parent must exist. |
| `frame-viewer` | `FRAME [OUTPUT.bmp]`. Display an indexed VGA frame or export a 320×200 BMP. See the [frame format](docs/REVERSE_ENGINEERING.md#native-sdl3-video). |
| `film-player` | `[--dump] [--frame N FILE.bmp] [--pixels square|game] [--stereo MODE] [--eye-distance FEET] [--convergence FEET] [--vr] [--show-cameras] [--all-shadows] [--flat-shadows] [--haze FEET] [--speckles FEET] [--ao] [--dither] [--game GAME] FILM [GAME]`, or `--model ID [--cockpit] [--place N] [--orbit YAW,PITCH,DIST] [--steps] [--shot FILE.bmp] [GAME]`, or `--overview [--model ID] [--shot FILE.bmp] [GAME]`, or `--list-models [GAME]`, or `[--game] GAME` alone, which opens the model viewer with the film browser. Play a `.FLM` or `.TKE` with SDL3 and OpenGL ES 2. A film tick is 1/50 s, the same clock the game uses, so the intro countdown lasts 15 seconds. The program name is `stunt-film`. `GAME` is the game directory or the GOG `setup_stunt_island_*.exe` installer, unpacked with innoextract into the same XDG cache as `stunt-island`. Shapes come from that tree's `RES`. The sky is the game's horizon bands, colored and lit for the take's time of day, and the island's terrain and scenery come from `STUNT.EXE`. The view follows the film's camera cuts. F2–F5 switch to chase, orbit, aircraft lock and stationary flyby views. Tab selects the next target and F1 restores the cuts. Sound effects, the spoken lines, and the music play in step with the film. With a native game tree, the digitized cues are decoded by the game's own Sound Blaster driver from `STUNT.EXE`, run in `cpu.c`, and the music goes through FluidSynth like `stunt-island`; `STUNT_SOUNDFONT` works the same way. Title cards are drawn with `PFONT.BIN`, centered on the frame: the intro countdown on its black fade, and lines such as "The Highway" and "The End". The keyboard, mouse, and gamepad controls are listed by `stunt-film --help-input` and in [CONTROLS.md](docs/CONTROLS.md#stunt-film). The game projects with the same focal length on both axes, as if its 320×200 pixels were square, so on its 4:3 screen the scene is stretched up by 1.2. `stunt-film` draws it undistorted by default; `--pixels game`, or Pixel shape Game in the menu's Display submenu, stretches it like the game. `--stereo anaglyph|sbs|cross|off` draws the film in 3D: anaglyph for red and cyan glasses, `sbs` with the left eye on the left for 3D displays and parallel viewing, and `cross` with the left eye on the right for cross-eyed viewing. The eyes are `--eye-distance` feet apart (5 by default, since the island is large) and meet at `--convergence` feet (150 by default), which lies in the plane of the screen. The HUD shows the mode and both values. `--vr` shows the film on an OpenXR headset through SteamVR, Monado, or WiVRn, with the head looking around the film's camera; the window mirrors the left eye by default. The view is level by default. Title cards, the timeline and the menu appear on a panel ahead. `STUNT_VR_SIM=1` replaces the headset with a simulated one that shows both eyes by default and also works with `--frame`. See [vr.md](docs/vr.md). The game draws no camera props in a film and casts shadows only for objects with flag bit 2, such as the planes; `--show-cameras` and `--all-shadows`, or Camera models and Shadows in the menu's Debug submenu, override that for debugging. Shadows are stencil volumes cast along the sun onto terrain, water, scenery and other objects; `--flat-shadows`, or Shadow style Flat in the menu's Effects submenu, drops each one flat onto the ground under its object like the game. Beyond the game, `stunt-film` draws atmospheric haze: distant land, objects, and sea fade toward a pale sky blue that follows the time of day, from the sky colors at dusk to a dark tint at night. `--haze FEET` sets the sea-level distance over which the haze covers about two thirds of a color (20000 by default); it thins with height, so a view down from high up stays clear. `--haze 0`, or Haze Off in the menu's Effects submenu, draws the scene like the game. Ground speckles help show motion at low altitude. The renderer uses the original palette colors to distinguish grass, dry fields and pavement. Grass keeps pronounced light and dark flecks, dry ground has softer variation, and roads and runways get fine grain that fades sooner and leaves bright markings clean. Water catches short glints. The speckle cells grow with the camera's height, so they show from the ground up to a few thousand feet and fade out with distance. `--speckles FEET` sets how far they reach (6000 by default), and `--speckles 0`, or Speckles Off in the menu's Effects submenu, leaves them out. `--ao` or Effects → Ambient occlusion adds soft shading where surfaces meet, such as a wing joining a fuselage or wheels touching pavement. It samples visible geometry within 12 feet before applying haze. Objects outside the view cannot contribute. Two extra geometry passes per eye provide depth and surface normals for 64 rotated samples per pixel. A 5×5 bilateral filter smooths the shading while preserving edges between surfaces. It defaults to off and requires high-precision fragment shaders, standard derivatives and a 24-bit depth buffer. For a retro look, `--dither` or Effects → Dithering applies a fixed 4×4 Bayer pattern to film scenes after lighting and haze. It blends neighboring shades from 32 levels per color channel while keeping polygon edges sharp. It defaults to off and leaves titles, menus, and wireframes alone. `--dump` prints the packet count, length, per-object shape id, each camera change, and each title card. `--frame N FILE.bmp` draws that frame at 640×480 and exits; repeat it for several frames. With no display it uses SDL's offscreen driver and Mesa llvmpipe, then Xvfb. `--model ID` opens a model viewer at the hex shape id (the high byte is the archive, the low byte the model index; `0` is the first shape). `--place N` starts at the Nth island placement, `--orbit` sets the orbit in degrees, and `--steps` tints each painter step. `--shot FILE.bmp` draws one view and exits, printing the HUD lines on stderr. `--overview` opens the model viewer on its overview, a gallery grid of every shape spinning in its own cell, with `--model` as the current one; V toggles it in the viewer. The HUD's top line is the library title and the model's name from the archive's name table, such as "Planes: Pitts Special"; the scenery archives have none. `--list-models` prints each shape's id, archive, index, vertex, line, circle, and sprite counts, size, bounding box in feet (x right, y up, z toward the nose), placement count, and that title and name. See [film.txt](docs/formats/film.txt). |
| `stunt-extract` | `[-c] GAME_DIRECTORY OUTPUT_DIRECTORY`. Unpack RS archives into numbered resources. `-c` also writes PNG for IFF ILBM images, raw indexed sprites, and `PFONT.BIN`; text for `.SET` scenes, pilots, `GAME.CFG`, `GAME.VAR`, film and take commands, and contest briefings; WAV for Creative Voice files; and `.xmi` for XMIDI cues. `0x02` cues in `.SMP` and `DIALOG.RES` and granular `0x01` cues in `.SMP` and `.ESS` are decoded to unsigned 8-bit mono WAV at 6944 Hz. Raw `0x00` engine loops in `.SMP` are written the same way. PC-speaker cues in `.ZCR` become 22050 Hz WAV. Opcode listings also cover `ANIMS.RES` animations, 3D model programs, granular sound commands, and XMIDI events. `.ALL.txt` lists embedded scripts by resource key. Film and take listings keep their extensions (`.FLM.txt` and `.TKE.txt`) so both can share a base name. Sound banks extract to directories that keep their extension (`RES/MUSIC1.ESS/`), since several share a stem. Sprite PNGs use the 240-color table in `SPRITES.RES`, or the first 16-color scheme in `FASTSPR.RES` for cockpit art stored at palette indexes `0xF0`–`0xFF`. Span-coded sprites (third header word 2) are written as RGBA PNGs with the uncovered pixels transparent. Each cockpit script in `PLANES.RES` (members 55–109, named `<plane> cockpit`) becomes an opcode listing and a 320×200 RGBA picture of its panel with the 3D view left transparent. 3D objects that decode become glTF (`.glb`) meshes with X and Y negated, so the result is Y-up and text reads left to right, colored from the 240-color table in `SPRITES.RES`. Opcodes 56 and 90 use the first or fixed `FASTSPR.RES` frame, drawn as a square at the default flight zoom with palette index 0 transparent. Opcode 28 and 30 discs are 32-sided polygons. Opcode 81 is a view-plane square. Opcode 80 is a colored point. A resource that is not fully decoded prints a warning on stderr. Opcode 29 ellipses are still omitted. Live scene references add no vertices. |
| `stunt-map` | `[--set FILE.SET] [--center WE,SN] [--size FEET] [--pixels N] [--grid FEET] [--travel SECONDS] GAME_DIRECTORY OUTPUT.bmp`. Draw a top-down map of the island in `.SET` coordinates (feet, north up) as a 24-bit BMP with a labeled grid: the terrain and scenery from `STUNT.EXE` and the shapes from `RES`. With `--set`, the scene's props are drawn at their place and heading, props 1–8 (the ones that can be cameras) are marked with a red cross, each prop is listed on stdout, and moving props get a yellow line to where they will be after `--travel` seconds (60 by default). `--ground WE,SN GAME_DIRECTORY` prints the terrain altitude at a point, and `--shape ID GAME_DIRECTORY` (a hex id such as `3e03`) prints a shape's name and its extent in feet, which gives the altitude that puts a hull on the water. Both options can be repeated. |
| `stunt-island-dosbox`, `playone-dosbox`, `makeone-dosbox` | `[GAME_DIRECTORY [DOS_ARGUMENTS...]]`. Run the corresponding original executable through DOSBox-X. The directory defaults to `./StuntIsl`. Additional arguments are simple DOS tokens containing letters, digits, underscores, periods, slashes, backslashes, or hyphens. |
| `stunt-editor` | `[EDITOR_DIRECTORY [DOS_ARGUMENTS...]]`. Run the original Stunt Island development editor (`SD.EXE`) through DOSBox-X. The directory defaults to `../sitools`. |
| `stunt-editor-sdl3` | `[-o OUTPUT.bmp] [SD.EXE]`. Run the same editor with the SDL3 host. The executable defaults to `../sitools/SD.EXE`. |
| Default (`nix run .`) | `stunt-island` |

Run `nix run .#stunt-editor` from the checkout, or pass a different
editor directory with `nix run .#stunt-editor -- /path/to/sitools`.
DOSBox-X mounts that directory as a writable `C:` drive, giving the
editor access to its companion files and keeping saved work on disk.
The editor's original instructions are in `EDITOR.DOC` in that directory.

Run `nix run .#stunt-editor-sdl3` to use the SDL3 host. Pass a path to
`SD.EXE` to use a different installation. The host gives the editor read
and write access to the directory containing the executable and its
companion files. The editor uses the mouse directly in the window.
Alt+Enter toggles fullscreen.

### Live OpenGL and VR views

The film player's renderer draws the takes by default. Alt+G switches between
this enhanced view and the original frame, and `--original` starts with the
original. Without OpenGL the game falls back to it. `--hires` and `--wide`
select the improved DOS renderer instead. Add `--fullscreen` to start fullscreen, or
press Alt+Enter to toggle it during play.

```sh
nix run .#stunt-island -- --set ../StuntIsl/SETS/LAND.SET ../StuntIsl/STUNT.EXE
nix run .#stunt-island -- --vr --set ../StuntIsl/SETS/STALL.SET ../StuntIsl/STUNT.EXE
```

The enhanced view draws the live island, aircraft, props and sky at window resolution using
the game's camera, zoom and viewport. The host draws cockpit sprites,
gauges, crosshairs and text on a separate transparent layer at the
original pixel resolution. The game still runs its cockpit scripts and
draws the comparison frame for Alt+G. The aircraft's own 3D nose silhouette
is missing. DOS menus and unsupported views use the original frame.
`--gl` and `--vr` require a GL-capable SDL video driver and exclude `--hires`
and `--wide`.

Press **F12** or gamepad **Start** in any game renderer. Choose **Views**
for the spotter and stunt cameras, **Flight** for aircraft commands,
or **Keyboard** to enter a name or answer a prompt. **Debug → Exit Flight**
sends Escape to the game. Use **Debug → Quit game** to close the host.

With the enhanced view, the menu also has the film player's Display,
Effects and Debug options. The desktop starts in a resizable
960×540 window. The Full option extends the world to the sides and
keeps the original instruments centered. Choose 4:3 to frame the scene
like the DOS game. Resolution scales both dimensions of the desktop
render target to 25%, 50% or 100% of the available pixels. Try 50% if
fullscreen is slow. Motion is smooth between the steps of the game, of which there
are up to 50 per second, or as in the game. The headset keeps its OpenXR resolution.

Toggle haze, ambient occlusion, dithering, speckles and the shadow
style under Effects.
Debug offers wireframe, full brightness, camera models and shadows.
Display, Effects and Debug settings last for this session. The game
continues while the menu is open. See [controls](docs/CONTROLS.md)
for navigation.

`--vr` includes `--gl` and sends live 3D views to OpenXR. The headset
follows the aircraft's attitude. The desktop mirrors the finished
eye images, avoiding an extra scene draw. Under **VR → Mirror**, choose
**Left**, **Right** or **Both** and use **Fit** to see the entire image
or **Crop** to fill the window. Flat DOS screens retain their usual
mouse layout. The game saves VR settings in
`$XDG_CONFIG_HOME/stunt-island/vr.conf` (normally under `~/.config`).
Recenter VR applies only to the current session.

The 3D cockpit starts enabled for all 55 `PLANES.RES` models. Use
**VR → 3D cockpit** to switch to the flat instrument panel.
**VR → Cockpit options** controls the experimental cutout, backface
culling and cabin. `STUNT_VR_COCKPIT=0` or `1` overrides the starting
choice. For example, fly the Fokker through the barn with

```sh
nix run .#stunt-island -- --vr --set ../StuntIsl/SETS/BARNSTRM.SET ../StuntIsl/STUNT.EXE
```

With instruments visible, the headset uses the original exterior, a
simple cabin and the live VGA gauges mapped onto the dashboard. The
five panel families cover light aircraft, jets, airliners, biplanes
and fighters. The hang glider, Curtis June Bug, paraglider, duck and
pterodactyl keep an open view with no dashboard.

Use head tracking to look around. The cockpit stays fixed to the
aircraft. Screen size and distance settings apply
to the flat panel used for menus and other cameras. The seat positions
and cutouts are approximate. Expect gaps around wing roots and some
missing surfaces when leaning or looking back.

Inspect the same geometry without a headset with
`nix run .#film-player -- --model 7f04 --cockpit ../StuntIsl`.
Use PageDown and PageUp to browse the aircraft from `7f02` through
`7f38`. Try `7f06` for the Mustang, `7f09` for the Falcon, `7f11` for
the Cessna or `7f23` for the 747. The viewer leaves dashboards blank
because only the running game supplies instruments.
See [model viewer controls](docs/CONTROLS.md).

The view starts in the runtime’s LOCAL space. Recenter VR in the renderer
menu uses your current head position and heading.
DOS menus, location screens and embedded previews appear on a 4:3 virtual
screen ahead of you. Point either controller at the screen and pull the
trigger to left-click. Open **M → VR → World** to adjust world scale. The default
of 100% uses the headset’s physical eye spacing. Smaller values increase
virtual eye spacing. The VR menu also controls screen width,
distance, pixel filtering and headset MSAA. Sharp filtering is the
default and MSAA starts off. Head tracking continues on static screens.
Full-width 3D views follow game flips. Headset updates stop while Alt+G
selects the original view. `STUNT_VR_SIM=1` exercises both eyes
without a headset. See [VR setup](docs/vr.md).

### Other display and launch options

`--lod8` enables the optional 8× level-of-detail patch in memory.
Numbered scene takes are stored as `VAULT\SCN00.TKE` instead of
`VAULT\SCENE00.TKE`. See [Filenames](docs/FILENAMES.md).
`--hires` draws the 3D view at 4× (1280×800), and `--hires=N` at N
times 320×200 for N from 2 to 8. Menus, bitmaps, and text keep their
original pixels. It slows emulation by roughly a quarter to a half. See
[Higher-resolution renderer](docs/REVERSE_ENGINEERING.md#higher-resolution-renderer).
`--wide` fills the pillarbox beside full-width 3D views with more of
the scene when the window is wider than 4:3. It opens at 16:9 and
follows the window's aspect up to 95 extra columns per side. Menus and
2D screens keep their black sides. In both `--wide` and the default view's
Full mode, all five cockpit families have extended side panels and
window frames. The original instruments stay centered. The new fittings
are decorative. The airliner windshield is off-center, so `--wide` can
draw up to 92 extra columns per side in that view.
With `--hires`, the strips are
drawn at the same scale. Alt+G switches between the enhanced view (`--hires` or `--wide`) and
the original frame. See
[Widescreen side passes](docs/REVERSE_ENGINEERING.md#widescreen-side-passes).
`--set FILE.SET` skips the intro and the menus and starts take 1 of
that scene as free play. The file is any `.SET` on the host, such as
`StuntIsl/SETS/STALL.SET` or a scene saved in the XDG state directory.
After the take, the director's screen works as usual: Action flies the
scene again, and Set Design edits it. The game reads the file in place
of `SETS\TEMP.$$$` until it saves its own. The file itself stays
unchanged. See
[Starting a take from the command line](docs/REVERSE_ENGINEERING.md#starting-a-take-from-the-command-line).
Add `--no-fail` to skip scene events that end the take in failure, such as
time limits and missed marks. The game uses an in-memory copy of the scene.
Success events, other scripted events, and the aircraft's crash physics remain active.

```sh
nix run .#stunt-island -- --set ../StuntIsl/SETS/STALL.SET --no-fail ../StuntIsl/STUNT.EXE
```

`--output FILE.bmp` (or `-o`) puts the SDL3 game in capture mode and saves the last
visible frame, at 320×200, 960×540 with `--gl`, at the `--hires` size, 426×200 with `--wide`, or both scaled together, from a bounded run of up to five seconds. Set
`SDL_VIDEODRIVER=dummy` when there is no display server. Set
`STUNT_TRACE=1` to log startup registers and guest interrupts.
Set `STUNT_REPORT=1` to print the game's state to stdout: each change
of mode (the main loop's idle and key handlers, named for the original
release) and each change of a 3D view's camera, zoom, or viewport.
`STUNT_REPORT=2` adds a once-per-second line with the 3D views per
second and the camera's eye position and angles. See
[Game modes](docs/REVERSE_ENGINEERING.md#game-modes).
Use `--fps N` to cap the DOS game's frame flips at `N` per guest
second (1–1000, uncapped by default). For example, `--fps 20` makes
the game wait at the end of each frame while the BIOS clock and hardware
interrupts continue to run. This caps the game loop wherever it flips
the VGA buffers, so it can also slow down animated menus.

By default, `--fix-flight` preserves fractional pitch and roll rate changes
in airborne flight. This restores control when short frames cause the
original rate limiter to round its permitted change to zero. The patch
requires a matching executable. Use `--no-fix-flight` to keep the original
rate limiters. See the
[flight physics notes](docs/REVERSE_ENGINEERING.md#flight-physics-and-the-pitch-and-roll-dead-zones).

Set `STUNT_SCRIPT=FILE` to drive the game from a script of
`SECONDS COMMAND [ARGUMENTS]` lines, timed in guest seconds since
start. Blank lines and lines starting with `#` are skipped. A script
disables the five-second capture limit, so end it with `quit`. Guest
time follows the wall clock, so on a busy host the game can fall
behind the script. Leave a few seconds between menu steps.

| Command | Effect |
| --- | --- |
| `key NAME` | Types an SDL key name, optionally prefixed with `shift+`, `ctrl+`, or `alt+` |
| `mickey DX DY` | Moves the mouse by relative mickeys, which is what the menus read |
| `move X Y` | Sets the absolute mouse position |
| `down [right]`, `up [right]` | Presses or releases the left (or right) mouse button |
| `shot FILE.bmp` | Saves the presented frame with its palette: the 320×200 VGA frame, the current `--gl` render size, or the `--hires` frame, with the `--wide` strips beside it |
| `dump FILE` | Saves the 1 MB guest address space |
| `poke SEG:OFF VALUE` | Writes a hexadecimal word into guest memory |
| `quit` | Ends the run |

The menus track the cursor from relative motion, so a click is most
reliable after `mickey -2000 -2000` pins the cursor to the top-left
corner and a second `mickey` moves it to the target.
Set `STUNT_SOUNDFONT=/path/to/soundfont.sf2` to replace the default
GeneralUser GS bank, or `STUNT_SOUNDFONT=` to mute MIDI music, in both
`stunt-island` and `stunt-film`. The game’s
original Roland driver sends notes to FluidSynth, which uses SoundFont
instruments and does not reproduce the MT-32's custom timbre messages.

```sh
nix run .#stunt-island -- --lod8 /path/to/StuntIsl/STUNT.EXE
nix run .#stunt-island -- --hires /path/to/StuntIsl/STUNT.EXE
nix run .#stunt-island -- --wide /path/to/StuntIsl/STUNT.EXE
nix run .#stunt-island -- --set /path/to/StuntIsl/SETS/STALL.SET /path/to/StuntIsl/STUNT.EXE
SDL_VIDEODRIVER=dummy STUNT_TRACE=1 nix run .#stunt-island -- \
  --output startup.bmp /path/to/StuntIsl/STUNT.EXE
nix run .#frame-viewer -- capture.frame
```

For the official release without the manual question, download
[SIPatch.zip](https://armknechted.com/sicentral/sifiles/SIPatch.zip)
and run:

```sh
nix run .#patch3 -- /path/to/StuntIsl /path/to/SIPatch.zip /path/to/StuntIsl-patch3
nix run .#stunt-island -- /path/to/StuntIsl-patch3/STUNT.EXE
```

### Custom scenes

`tools/make-set.py GAME_DIRECTORY SCENE.json -o OUTPUT.SET` builds a `.SET`
scene from a JSON description of its props and timed events. Shapes are
named by library and member, such as `MILITARY:Battleship`. Run
`python3 tools/make-set.py --help` for the arguments; the format is
described at the top of the script. `sets/normandy.json` is an example: a fleet
of carriers, battleships, destroyers, and landing craft heading for a
beach full of tanks, with a circling flight of Corsairs and no goal.
It is free flight with a gun. Prepare it and fly it with:

```sh
python3 tools/make-set.py ../StuntIsl sets/normandy.json -o sets/NORMANDY.SET
nix run .#stunt-map -- --set sets/NORMANDY.SET --center 85000,79000 --size 20000 ../StuntIsl map.bmp
nix run .#stunt-island -- --set sets/NORMANDY.SET ../StuntIsl/STUNT.EXE
```

To pick it from the game's own menus, copy it to
`~/.local/state/stunt-island/SETS/`. Cameras 1–3 are fixed on the beach, the bluff, and the
water. Cameras 4–6 ride the lead Corsair, the carrier, and the
battleship.

`sets/monster.json` (`sets/MONSTER.SET`) is a second free-flight scene
at dusk with missiles. A giant stone beast, the Sphinx model, wades out of the bay
south of the city and walks into the downtown plaza. As it walks, a gas station,
a bank, a police station, and a fire house blow up in its path and leave
ruins behind. Shells land around it. A ring of tanks, artillery, and a
SAM launcher waits in the plaza, and helicopters and an F-15 circle
overhead. Cameras 1–3 watch it from the plaza, the plaza's edge, and the
bay. Cameras 4–6 ride the monster, the Black Hawk, and the F-15.

### Playing MAKEONE films

With an extracted film collection, pass the film itself to the player.

```sh
nix run .#film-player -- Films/NewPLAY/Vault/AIRSHOW.FLM
```

Without an explicit game directory, a matching `.ALL` beside the film
supplies its models, sprites, palette and audio cues. Keep `PLAYONE.EXE` and
`PFONT.BIN` alongside the pair, one or two levels up, or in a sibling
`Playone` directory for multipart films. The player reads the island
from the executable as data and the title font from the BIN file.
With a game directory, the game supplies the models and the pack only
adds the ones the game lacks. A pack without a palette holds nothing but
such models, so it always needs the game.
Digital cues use the portable PCM decoders and XMIDI uses FluidSynth.
Without the player or font the island or titles may be missing. A film without a
pack still needs the game resources for its models.

### Building packs

`tools/make-pack.py GAME_DIRECTORY FILM... -o OUTPUT.ALL` replaces the
original MAKEONE. It packs the models, sprites and sounds the films use,
the palette and the island's scenery. Name the pack after its film to
play that film without the game. Several films can share one pack, which
is how the film library covers its films without packs. RS archives
beside a film, such as `USERSND1.SMP`, supply its custom sounds, and the
film's own `.ALL` its custom models. Ids that neither those nor the game
have are listed on stderr. The original `PLAYONE.EXE` needs such a
complete pack: one with only custom models, as `make-film.py` writes,
garbles its screen.

### Custom films

`tools/make-film.py GAME_DIRECTORY FILM.json -o OUTPUT.FLM` builds a
`.FLM` film from a JSON description of objects on smooth paths, camera
cuts, title cards, sounds, explosions, gun bursts, and smoke trails.
Shapes and sounds are named by library and member, such as
`VEHICLES:Gas Truck` and `SNDFX2:Machine Gun #1`. The format is
described at the top of the script, and `--list` prints the slot each
object gets. The models are built around their center, so make-film
places each one by its lowest point. It reads the bounds from
`stunt-film --list-models`: the `stunt-film` on `PATH`, the one
`--film-player` names, or else this flake's `film-player` through
`nix run`. `films/cropdust.json` (`films/CROPDUST.FLM`) is an
example: a three-minute crop-duster chase at a prairie bus stop. A man
waits by the highway, a biplane dusts crops where there are none,
strafes him, chases him into a cornfield and out again, and flies into
a gas truck. Build it and watch it with:

```sh
python3 tools/make-film.py ../StuntIsl films/cropdust.json -o films/CROPDUST.FLM
nix run .#film-player -- films/CROPDUST.FLM ../StuntIsl
```

A film can bring its own 3D models. `"models": "SCRIPT.py"` names a
Python script next to the JSON file that builds them with
`tools/model.py`, and objects use them as `CUSTOM:NAME`. make-film
writes these shapes to a pack, `OUTPUT.ALL`, which has to stay beside
the film. `films/PELICAN.json` and `films/pelican-models.py` are an
example: a pelican rides a bicycle past a jury and over a ramp.

```sh
python3 tools/make-film.py ../StuntIsl films/PELICAN.json -o films/PELICAN.FLM
nix run .#film-player -- films/PELICAN.FLM ../StuntIsl
```

Set `"shadow": true` on an object to let it cast a shadow. The player
uses stencil shadow volumes that follow the sun and fall on other
meshes, scenery, terrain and water (Effects → Shadow style Flat, or
`--flat-shadows`, restores the game's flat ground shadows). Shadows fade near sunrise and
sunset and disappear at night. To see the train shade the bridge
and the bridge shade the water, enable shadows for all film meshes.

```sh
nix run .#film-player -- --all-shadows films/TRESTLE.FLM ../StuntIsl
```

`nix build .#capture-reference` builds the DOSBox-X capture shim.
The [reference capture instructions](docs/REVERSE_ENGINEERING.md#reproduce-the-reference-capture)
document the emulator flags and the optional `STUNT_REFERENCE_ESCAPE`
environment variable. Run `python3 tools/pack-vga-frame.py --help` for the
capture converter.

## Credits and related work

- Alberto Marnetto traced the renderer's level-of-detail calculation in
  Ghidra and DOSBox and developed the original 8× detail patch used by
  `--lod8`. [800% detail: Tweaking Stunt Island’s 30-year-old 3D engine](https://marnetto.net/2024/11/20/tweaking-stunt-island)
- Fabien Sanglard interviewed Stunt Island co-programmer Adrian Stephens
  about the game's development, rendering engine, and tools. [The Making of Stunt Island](https://www.fabiensanglard.net/stunt_island/index.html)
- Doug Armknecht's Stunt Island Central collects manuals, maps, films,
  official updates, and community research. [Document archive](https://www.armknechted.com/sicentral/sidocs/index.html) · [Files and Patch #3](https://armknechted.com/sicentral/sifiles/index.html)
- The community's research includes Chris Phillips's SODParse tools,
  Neil Halelamien's SET format notes, and Rich Nagel's MIDI extraction.
  [Hacking Stunt Island](https://armknechted.com/sicentral/newpage/hacksi.html)

## License

GPL-3.0-or-later, see [LICENSES](LICENSES). The original game is not part of this
repository and stays under its own license.

## Development shell

In `nix develop`, `stunt-island-build` builds, `stunt-island-run` builds and starts it and `stunt-island-run-gdb` does so in
the debugger; the files go to `/tmp/stunt-island-build` or `$STUNT_ISLAND_BUILD_DIR`.
`stunt-film` is built next to it. `nix flake check` builds everything.
