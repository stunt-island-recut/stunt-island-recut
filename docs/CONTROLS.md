# Stunt Island controls

These controls apply to the Linux SDL3 launcher. Game commands depend on
the current screen and on which parts of the DOS game the host supports.
Disney's reference is [Appendix F of the Stunt Island manual](https://armknechted.com/sicentral/sidocs/stuntisle.pdf#page=165).

## SDL3 window

| Keyboard | Action |
| --- | --- |
| Shift+F5 | Store a quicksave for this session. |
| Shift+F8 | Restore the quicksave. |
| Alt+G | Switch between the enhanced view (`--gl`, `--vr`, `--hires` or `--wide`) and the original 320×200 frame. |
| Shift+F11 | Toggle 4× fast-forward. Audio is muted while fast-forward is active. |
| Shift+F12 | Toggle optional relative mouse capture. Switching to another window releases it. |
| F12 | Open or close the host menu in any game renderer. |
| F11, Alt+Enter | Toggle fullscreen. |
| Escape | Close the standalone framebuffer viewer. In the game, Escape goes to the guest. |

In VR, aim either controller at the virtual screen. The laser marks the
mouse position. Pull the trigger (Select on simple controllers) to click
and hold it to drag. Moving off the screen releases the button. The
laser also works in the renderer menu. It stays off during flight while
that menu is closed. After using the gamepad, click with the VR
controller to give its pointer control again.

The host menu also opens with gamepad Start. Use arrows, WASD,
the D-pad or the left stick to navigate and change options. Enter,
Space, A or a click selects. Escape, B or a right click goes back.
Outside the menu the game keeps its right mouse button. Close the menu
before using Alt+G to compare views. Opening the menu leaves the game
running.

The quicksave slot restores guest CPU, memory, video, and read-only DOS
file positions. It lasts until the game closes. Quickload does not
undo files already written to disk, and saving is unavailable while
the game holds a writable DOS file open.

The game cursor follows the pointer inside the window by default. Use
Shift+F12 if you want continuous relative motion, for example when flying
with the mouse. The editor also uses the pointer directly in its window
and supports F11, Alt+Enter, Shift+F11, Shift+F5, and Shift+F8.

## Game shortcuts

| Keyboard | Action |
| --- | --- |
| Escape | Skip the intro countdown or back out of the current activity. |
| Enter | First button or confirm a dialog. |
| / | Second button. |
| Tab | Return control to the cursor or center the flight control. |
| Alt+D | Open the file deletion dialog. |
| Alt+J | Open joystick calibration. |
| Alt+P | Open Preferences. |
| Ctrl+Escape | Quit if Quick Exit is enabled in Preferences. |
| Digits, Backspace, Enter | Enter or correct a numeric answer in the original game's manual prompt. |
| Arrow keys | Move the cursor in the original keyboard mode. |
| Page Up, Page Down | Move through a file list one page at a time. |
| A–Z | Jump to names beginning with that letter in a file list. |
| Delete | Delete a character in an editable field. |
| C | Restart joystick calibration while it is open. |

### Flight

| Keyboard | Action |
| --- | --- |
| A, B | Toggle autopilot or brakes, respectively. |
| E | Eject. |
| F, G | Toggle flaps or landing gear, respectively. |
| P | Pause. |
| R | Record or end a take, depending on the flight mode. |
| T | Change the time of day. |
| W | Cycle the equipped weapon. |
| X | Trigger the explosion effect. |
| Enter | Fire the selected weapon. |
| Backspace | Cut power. |
| −, + | Lower or raise power in two-percent steps. |
| 1–9, 0 | Set power from 10–90%, or 100% with 0. |
| F1–F4 | Look forward, left, right, or back from the aircraft. |
| F5, F6 | Switch to the spotter aircraft view, or adjust it. |
| F7 | Switch to the bomb targeting view. |
| F9 | Toggle cockpit instruments in the forward view. |
| Ctrl+F1–F8 | Select stunt camera 1–8. Cameras 3–8 require the corresponding prop slots. |

### Editing room and theatre

| Screen | Keyboard | Action |
| --- | --- | --- |
| Editing room | D, E, F | Delete the marked clip, exit, or open effects. |
| Editing room | L, P | Open the load dialog or save the loaded footage. |
| Editing room | R, U | Record the marked clip or undo the last edit. |
| Editing room | 1–8 | Select the corresponding deck. |
| Theatre | E, F, L | Exit, toggle the theatre view, or open the load dialog. |

## SDL3 gamepad

Connect an SDL-mapped gamepad at launch or during play. The host
selects the first mapped controller. Disconnecting it selects another
available controller or returns to the mouse or keyboard configured in
`GAME.CFG`. A joystick-only configuration falls back to the keyboard.
Connecting during flight picks up the current engine power.

The host patches the game in memory to support hotplug, a separate
rudder and analog throttle.

- The right stick X drives the rudder while the left stick keeps
  ailerons and elevator. Holding B with Independent Rudder on still moves
  the left stick X to the rudder, as in the original game.
- The triggers move a throttle lever: hold RT to add power and LT to
  reduce it. A fully pressed trigger covers the whole range in 1.5
  seconds. The keyboard power keys (`+`, `-`, Backspace, `0`–`9`) set the
  same lever, so both stay in sync. Digits and Backspace typed in menus
  also move the lever.
- Joystick calibration is skipped. The host supplies calibration values
  that match its emulated stick, so Alt+J does nothing.

If the game executable doesn't match the expected joystick routines, the
host prints a warning and falls back to the plain joystick. In that case,
connect before launch for analog input. Use Alt+J or the right shoulder button to run the game's calibration.
Follow the upper-left, center, and lower-right prompts and press A or B
at each position.

Button labels below use the Xbox layout. For other controllers, use
the same physical positions.

| Gamepad | Action or keyboard equivalent |
| --- | --- |
| Left stick | Analog DOS joystick X/Y: ailerons and elevator. |
| Right stick X | Rudder. |
| Right trigger / left trigger | Increase / decrease throttle. |
| A / south | DOS joystick button 1. |
| B / east | DOS joystick button 2. |
| X / west | Escape. |
| Y / north | Enter. |
| View / Back | Escape. |
| Menu / Start | Open or close the host menu. |
| Left shoulder | Alt+P. |
| Right shoulder | Alt+J (only without the rudder and throttle patch). |
| Left stick click | Tab. |
| Right stick click | P. |
| D-pad up | Toggle brakes (B). |
| D-pad down | Toggle landing gear (G). |
| D-pad left | F. |
| D-pad right | W. |

### Playing from the gamepad

Press **Start** to open the menu. Navigate with the D-pad or left stick,
select with **A**, go back with **B**, or press **Start** again to close
everything. The game keeps running. Click the right stick to pause
before opening the menu if needed.

| Menu | Actions |
| --- | --- |
| Views | Look forward, left, right or back. Select or adjust the spotter, switch to target view, or open Stunt cameras for cameras 1–8. The scene determines which cameras are available. |
| Flight | Toggle instruments or autopilot, record or end a take, change time of day, cut power, set full power, eject or exit flight. |
| Keyboard | Type names, numbers, editing shortcuts and other game keys. |
| Debug | Exit Flight sends Escape. Quicksave and Quickload use the session slot. Quit game opens a confirmation before closing the host. |
| Fullscreen | Toggle fullscreen. In `--gl` and `--vr` this option is under Display. |
| VR | Select the desktop eye and framing under **Mirror**. Switch the 3D cockpit on or off. Cockpit options controls the cutout, backface culling and cabin. These settings persist between runs. |

In **Keyboard**, move with the D-pad or left stick and press **A** to
type. Hold **LT** for Shift or **RT** for Alt while pressing **A**.
**X** erases a character and **Y** sends Enter and closes the
keyboard. **B** returns to the menu. Either shoulder moves the keyboard
between the top and bottom of the screen so you can see the prompt.
Tab or a click on the keyboard title does the same. Press **Start**
to return to the game without sending Enter.

## stunt-film

`stunt-film --help-input` prints these tables. Alt+Enter toggles
fullscreen in the film and in the model viewer.

In the WebAssembly player, click the canvas to give it keyboard focus.
O or **Open film** opens the [film browser](#film-browser), which lists
the films on the page. You can also click a film's thumbnail to play it. The page also has **Close**, **Full screen**,
**Copy link** and **Copy link at current time** buttons. Browsers can reserve keys such as Escape and the function keys.

On a compatible headset, start playback and choose **Enter VR**.
Click the button while it is greyed out to see why VR is unavailable.
The controllers work as described under [VR controllers](#vr-controllers). Choose **Exit VR** or end the
session from the headset to return to the page.

### Film

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| Space, click the picture | A | Pause and resume |
| Left, Right | D-pad | Seek two seconds |
| Comma, Period | LB, RB | Step one frame and pause |
| Hover at the bottom |  | Show elapsed and total time and frame counts |
| Click the timeline |  | Seek (not with the free camera) |
| W |  | Toggle 4:3 and full window in film view |
| C |  | Toggle film / last external view |
| F1 to F5 | Click right stick | Film, chase, orbit, lock, flyby (stick cycles) |
| Tab, Shift+Tab | Click left stick | Next / previous target (stick advances) |
| Left drag, WASD | Right stick | Orbit the target except in flyby |
| Wheel, = / - | RT / LT | Move closer / farther (zoom in flyby) |
| Shift+wheel, Z / X |  | Zoom in / out |
| 0 |  | Reset external view |
| F | Back | Toggle the free camera |
| L |  | Toggle the wireframe |
| B |  | Hold full brightness |
| O |  | Open a film |
| M, right button | Start | Menu |
| Escape |  | Quit |

The timeline appears for one second when a film starts or you seek
or step. Hover along the bottom to keep it visible, even when paused.
It hides one second after the pointer leaves.

A click pauses or resumes when the button is released. Dragging does not.

### External cameras

Start with **F2**. The player prefers the first aircraft and skips camera
props. Tab also reaches other objects. The HUD shows the mode, target slot
and lens zoom. Pause to frame a shot, then resume or step through the stunt.
External views hide title cards. Press B to see through a film fade.

- **F2 Chase** follows the aircraft's heading while keeping the horizon level.
- **F3 Orbit** follows position alone. The plane can turn under the camera.
- **F4 Lock** attaches the view to the aircraft. Drag to a wingtip or nose
  view and the camera will pitch and roll with the plane.
- **F5 Flyby** holds the eye still and tracks the target as it passes.
  For a runway shot, use F to fly to the runway, then press F5 to stay
  there. Press 0 to place the camera near the target again.

Use the wheel to change distance and Shift+wheel to change lens zoom.
**F1** returns to the film's cuts. In VR, H enables pitch and roll.

### Free camera (title cards stay off)

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| Mouse | Right stick | Look around |
| W, A, S, D | Left stick | Move |
|  | LT, RT | Lower, raise |
| Shift | X | Move faster |

While the free camera is on, title cards stay off and a click on the
timeline pauses or resumes instead of seeking.

### 3D (`--stereo`) and VR (`--vr`)

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| 3 |  | Cycle the 3D modes |
| PageUp, PageDown |  | Eye distance; in VR, world size |
| Home, End |  | Convergence nearer, farther |
| R | Y | VR: center where the head looks |
| H |  | VR: follow camera pitch and roll |

### VR controllers

Either hand works, with OpenXR and in WebXR browsers.

| Control | Action |
| --- | --- |
| Trigger on the timeline | Seek, drag to scrub |
| Trigger elsewhere | Pause and resume |
| Stick or clicked trackpad, left or right | Seek two seconds while watching |
| A, X or menu button | Open or close the menu (A or X in a browser) |
| Trigger in the menu or film browser | Pick |
| Stick or clicked trackpad, up or down | Scroll the film browser |
| Stick or clicked trackpad, left or right | Page through the film browser |
| Grip | Center where the head looks |

Point at the lower part of the panel to show the timeline and the laser.

### Menu

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| Up, Down, W, S, mouse | D-pad, left stick | Pick a row |
| Left, Right |  | Pick a choice |
| Enter, Space, click | A | Step the choice, open a submenu |
| Escape, right button | B | Back (or press OK or Back) |
| M | Start | Close |

The film's menu opens the Display, Effects, and Debug submenus, the
model viewer, and the film browser. Display holds Aspect ratio, Pixel
shape, and Fullscreen; Effects holds Haze, Ambient occlusion, Dithering,
Speckles, and Shadow style; Debug holds
Wireframe, Brightness, Camera models, and Shadows.

Films start in 4:3 with black bars as needed. **W** switches between
4:3 and Full, which follows the window's aspect ratio. In external
and free camera views, W controls movement, so use **Display → Aspect
ratio** to switch. Pixel shape Square draws the scene
undistorted, and Game stretches it up by 1.2 like the game, which
projects as if its 320x200 pixels were square (`--pixels`). Camera
models Shown draws the camera props, which the game leaves out of a
film (`--show-cameras`). **Shadows → Game** lets objects with flag bit 2,
such as planes, cast shadows. **Shadows → All** (`--all-shadows`) extends
this to all film meshes. Both settings use the sun position and let
objects cast shadows on each other. **Effects → Shadow style → Flat**
(`--flat-shadows`) instead drops each shadow flat onto the ground under
its object like the game, ignoring the sun's direction; Volume is the
default. Haze On fades distant land, objects, and
sea toward the sky color of the time of day, which the game does not
do; Off draws the scene like the game (`--haze`). Speckles On scatters
small dots over the ground and sea near the camera to show movement,
which the game does not draw either (`--speckles`). Fullscreen switches the window, like
Alt+Enter. Model viewer opens the model viewer at the followed object.

### Film browser

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| Up, Down, wheel, mouse | D-pad, left stick | Pick a file |
| PageUp, PageDown | LB, RB | Page |
| Drag the scroll bar |  | Scroll |
| Enter, Right, click | A | Open |
| Backspace, Left | X | Up a folder |
| Escape, O, right button | B, Start | Cancel |

[Game vault] and [Saved takes] jump to the game's `VAULT` and to the
takes the game saved under `$XDG_STATE_HOME`.

In the WebAssembly player the browser has no folders. It lists the title
and length of every film the page can play, in the page's sort order, and
shows the director and year of the selected one. The search on the page
does not narrow it. The current film keeps playing while the next one
loads, and stays if that fails.

### Model viewer

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| PageDown, PageUp, \] \[ | LB, RB | Next, previous shape |
| Shift+PageDown/PageUp | D-pad left, right | Next, previous archive |
| Home |  | First shape |
| G, hex digits, Enter |  | Jump to a shape |
| P | Y | Model alone or in place |
| Tab, Shift+Tab | D-pad up, down | Pick a placement |
| Arrows, left drag | Right stick | Orbit |
| Wheel, +, - | Left stick, LT, RT | Zoom |
| F | Back | Toggle the free camera |
| L |  | Toggle the wireframe |
| I |  | Toggle the pilot seat on models 7f02 through 7f38. Arrows or dragging look around. Use F to move freely from the seat. |
| C |  | Toggle the cockpit cutout in pilot view |
| B |  | Toggle additional OpenGL backface culling on the exterior in pilot view |
| J |  | Toggle the cabin geometry in pilot view |
| K |  | Tint the painter steps |
| H |  | Toggle the bounding box |
| R | A | Reset the view |
| O |  | Open a film |
| M, right button | Start | Menu |
| V | X | Overview of all shapes |
| Escape | B | Back to the film, or quit |

### Model overview

The overview shows every shape in a grid like an image gallery, each
one spinning in its own cell with its id and name under it. The
current shape has a yellow frame.

| Keyboard, mouse | Gamepad | Action |
| --- | --- | --- |
| Arrows, click | D-pad | Pick a shape |
| PageUp, PageDown, wheel | LB, RB | Page, scroll |
| \] \[, Shift+PageDown/PageUp |  | Next, previous archive |
| Home, End |  | First, last shape |
| G, hex digits, Enter |  | Jump to a shape |
| L |  | Toggle the wireframe |
| Enter, double click | A | Show the shape alone |
| V, Escape | X, B | Back to the single view |

Use **View → Cockpit** on aircraft to change the pilot seat, cutout,
backface culling and cabin with a gamepad. These viewer experiments
are independent of the saved settings under **VR → Cockpit options**
in the game.

The model viewer's menu opens a View submenu with Cockpit, View, Overview,
Free camera, and Fullscreen, and a Debug submenu with Wireframe,
Bounding box, and Paint steps. View shows the shape alone or at its
first island placement. Shapes without a placement stay alone.
