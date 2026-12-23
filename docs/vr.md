# 3D and VR in stunt-film

`stunt-film` can draw a film for two eyes: on the desktop with
`--stereo`, or on a headset with `--vr`. The game's own renderer is
not involved. The film player draws the island and the models
itself, so the second eye needs no help from `STUNT.EXE`.

Both `stunt-sdl3` and `stunt-film` start in the OpenXR runtime’s LOCAL
space. Use the runtime to set your preferred seated position. Recenter
VR in the game or R in the film player places the origin at the headset’s
current position and uses its horizontal heading for this session.

## WebXR playback

Open the [film player](https://stunt-island-recut.github.io/film-player/)
in a WebXR browser and pick a film. **Enter VR** appears
below the picture once the film is ready and the browser reports support
for immersive VR. Allow the headset request. Use HTTPS for a hosted site.
The local launcher also works on the same machine via `127.0.0.1`.
For another device, see [HTTPS and USB forwarding](../README.md#play-from-another-device).
When embedding the player, allow `xr-spatial-tracking` in the iframe
and the site's [permissions policy](https://www.w3.org/TR/webxr/#permissions-policy).

If **Enter VR** is missing during playback, check the message below the
keyboard shortcuts. A film can play in 2D over plain HTTP on a LAN
while Chrome withholds WebXR. The local launcher serves HTTP unless
you pass `--cert`. On a secure page, compare the result with the
[Immersive VR Session sample](https://immersive-web.github.io/webxr-samples/immersive-vr-session.html)
in the same browser. On the Mirage Solo, Daydream-era Chrome used
[Google VR for WebXR](https://m-blix.github.io/immersiveweb.dev/chrome-support.html).

On Linux with a working OpenXR runtime, try
`chromium --enable-features=OpenXR http://127.0.0.1:8000/` with
[Chromium 157 or newer](https://github.com/utzcoz/chromium-webxr-linux#run-upstream-chromium-no-patches).
Quit any running Chromium instances first so the flag takes effect.

Look straight ahead when you enter. The film camera supplies the seat
and follows the cuts. Each eye uses the headset's position, rotation and
field of view. The horizon stays level by default. Titles, menus and
the timeline appear on a panel in front of you.

| Action | Control |
| --- | --- |
| Pause or resume | Select (usually the trigger) away from the timeline, or Space |
| Seek | Select on the timeline and drag, or push the stick left or right |
| Open or close the menu | A or X, or M |
| Recenter position and heading | Squeeze the grip or press R |
| Follow camera pitch and roll | H |
| Grow or shrink the world | Page Up or Page Down |
| Return to the page at the current film position | **Exit VR** or the headset's exit control |

See [VR controllers](#vr-controllers) for the laser pointer.

During immersive playback the page shows **Playing in headset**.
**Open film** in the menu, or O, lists the page's films on the panel.
Pick one to switch without leaving VR. The view can pause for a moment
while the film loads. Choosing a film on the page, stopping or opening the
model viewer ends the session. Use **Enter VR** again afterwards.

The browser and native players share the scene and panel renderer.
The browser draws directly into the [WebXR layer](https://www.w3.org/TR/webxr/#xrwebgllayer-interface)
inside the session's animation callback. Run `node tools/test-webxr.mjs`
to check frame scheduling and session changes without a headset. The
WebAssembly build runs this check too.

## Native headset settings

In both programs, **VR → World** defaults to **100%** (life size).
The two cameras use the eye positions reported by OpenXR, including
your headset’s interpupillary distance (IPD). Use left and right or
the **−** and **+** buttons to adjust the scale. Select the percentage
to reset it to 100%.

A smaller world increases the virtual camera spacing and head movement
by the same factor. At 50%, for example, a 64 mm IPD gives 128 mm
between cameras in the scene. The panel and controller pointer keep
their physical dimensions.

Open **VR** in the renderer menu to change the panel width (2.4, 3.2 or
4.0 metres) and distance (2.0, 2.5 or 3.5 metres). The defaults are
3.2 metres wide and 2.5 metres ahead. The controller laser follows the
panel as you adjust it.

The game and film player remember their settings separately in `vr.conf`
and `film-vr.conf` under `$XDG_CONFIG_HOME/stunt-island` (normally
`~/.config/stunt-island`). The game also remembers cockpit options.
The film player remembers whether the camera follows pitch and roll.
Recentring lasts for the session.

In `stunt-sdl3`, **Filter** controls the DOS screen and instruments.
**Sharp** (default) keeps the middle of each enlarged pixel solid and
blends across its edges. **Soft** uses ordinary bilinear filtering.
Both use mipmaps as the screen gets smaller. **Pixel** uses nearest
sampling, which can shimmer with head motion.

**MSAA** smooths geometry edges in both headset views. It starts off.
The menu offers 2× and 4× where the driver supports those sample counts.
Higher settings use more GPU time and memory. If the full eye buffer
cannot be allocated, rendering continues with MSAA off.

## Desktop stereo

```sh
nix run .#film-player -- --stereo anaglyph ../StuntIsl/VAULT/PLANES.FLM ../StuntIsl
```

| Mode | Picture |
| --- | --- |
| `anaglyph` | Red for the left eye, cyan for the right, for red and cyan glasses. |
| `sbs` | Left eye on the left half, for 3D displays and parallel viewing. |
| `cross` | Left eye on the right half, for cross-eyed viewing. |

The two eyes sit `--eye-distance` feet apart (5 by default) on the
camera's x axis. Their frustums are sheared, not turned, so that they
meet at `--convergence` feet (150 by default). Something at that
distance shows in the plane of the screen, and anything nearer stands
out of it. A human eye distance is about 0.2 feet. The island is miles
across and the chase camera sits 140 feet behind the plane, so a wider
base is needed to see depth there.

The 3 key cycles the modes, PageUp and PageDown change the eye
distance, and Home and End change the convergence. Titles are drawn
once per half in the side-by-side modes, and once in the plane of the
screen for anaglyph.

## VR

```sh
nix run .#film-player -- --vr ../StuntIsl/VAULT/PLANES.FLM ../StuntIsl
```

`--vr` needs a running OpenXR runtime: SteamVR, Monado, or WiVRn. It
creates a desktop OpenGL context on X11 (the OpenXR OpenGL binding
takes GLX, or EGL through `XR_MNDX_egl_enable`), so SDL is told to use
the x11 driver unless `SDL_VIDEO_DRIVER` says otherwise. Each eye is
drawn into a framebuffer of its own at the runtime's recommended size
and copied into the runtime's swapchain. The window shows the middle of
the left eye.

The film's camera becomes the seat. The head looks around from there,
and the headset's field of view replaces the shot's zoom.

| Key | Action |
| --- | --- |
| R, gamepad Y | Center the view where the head looks now. |
| H | Let the film's camera pitch and roll the view. It is level by default, which is easier on the stomach. |
| PageUp, PageDown | Grow and shrink the world. At 1 the island is life size; smaller makes it a model on a table with more depth. |

Title cards, the timeline and the menu appear on the adjustable panel.
The timeline shows for one second at the start and after a seek or
frame step. Hover along the bottom of the desktop window to keep it
visible. The window still takes the mouse and keyboard.

### VR controllers

These work with either hand, on OpenXR and in WebXR browsers.

| Control | Action |
| --- | --- |
| Trigger on the timeline | Seek there. Hold and drag to scrub |
| Trigger elsewhere | Pause or resume |
| Stick left or right | Seek two seconds, repeating while held |
| A or X, or the menu button | Open or close the menu |
| Trigger in the menu or film browser | Pick the row under the laser |
| Stick up or down | Scroll the film browser |
| Stick left or right in the film browser | Turn a page |
| Trigger on the film browser's scroll bar | Jump there |
| Grip | Center the view where the head looks now |

Point at the lower quarter of the panel to bring up the timeline and the
laser. A red mark shows the time under the pointer. A drag continues when
the laser leaves the bar, and the sound pauses until you let go. The laser
stays hidden while you watch and point elsewhere.

On controllers with a trackpad instead of a stick, click its edge. If that
click is also the select action, as on Daydream, use the timeline to seek
and the scroll bar to move through the film browser.
Browsers offer the menu on A or X only, because WebXR reserves the
controllers' own menu buttons.

### NixOS and SteamVR

SteamVR's `vrclient` is built for other distributions. It loads
`libuuid`, `libEGL`, `libGL`, and the Vulkan loader by name, and fails
inside `xrCreateInstance` without them. The Nix package adds them to the
binary's RUNPATH, and `vr_preload` opens them before the runtime does.
For a build outside Nix, set `LD_LIBRARY_PATH` to those libraries'
directories. SteamVR writes the reason for a failure to Steam's
`logs/xrclient_*.txt`.

### Testing without a headset

`STUNT_VR_SIM=1` replaces the runtime with a simulated headset: two
square 800×800 eyes, 100 degrees across, 64 mm apart, looking straight
ahead. The window shows both eyes side by side by default, and `--frame` works:

```sh
STUNT_VR_SIM=1 nix run .#film-player -- --vr --frame 900 /tmp/vr.bmp \
  ../StuntIsl/VAULT/PLANES.FLM ../StuntIsl
```

Add `STUNT_VR_SIM_AIM=X,Y,Z` to aim a right controller at a point in the
seat's space, in metres. A fourth value of 1 holds its trigger. With the
default panel, `0.5,-1.16,-2.5` is on the timeline.

Monado's null compositor runs the real OpenXR path with no headset
and no display. Its IPC socket lives in `XDG_RUNTIME_DIR`, which must
be a short path, and it wants a stdin it can poll:

```sh
monado=$(nix build --no-link --print-out-paths nixpkgs#monado)
sleep 60 | XRT_COMPOSITOR_NULL=1 $monado/bin/monado-service &
XR_RUNTIME_JSON=$monado/share/openxr/1/openxr_monado.json \
  nix run .#film-player -- --vr ../StuntIsl/VAULT/PLANES.FLM ../StuntIsl
```


## Desktop mirror

In both the game and film player, open **VR → Mirror**. **Eye** selects
Left, Right or Both (side by side). **Framing** fits each eye inside its
part of the window with black bars or crops it around the center to fill
that space. Both modes preserve the aspect ratio. A headset starts with
Left and Crop. The simulator starts with Both and Fit. The game and film
player remember these choices separately in `vr.conf` and `film-vr.conf`.

The mirror copies the resolved eye images, including the cockpit, without
drawing the scene again. In flight, you can click the menu in either
displayed eye. Flat DOS screens and embedded previews keep their desktop
layout. When no headset frame is rendered, the game uses its desktop
renderer.
