# The viewer's eyes and OpenXR

What feeds the window view (`[head]`, src/head) with a real viewer, and how the picture gets to a headset or a 3D
display. Targets: Quest (WiVRn), XREAL glasses (Monado) and Samsung's Odyssey 3D under HypXRland. "Tested" below means the stand-in game
of `tools/interop-test/xr_session_test.*` under Proton (GE-Proton11-12-x86_64) in an isolated compositor, with simulated eyes:

- on **Monado** as a service of its own (WiVRn's version, 25.1.0-513 with the cross-GPU patches), a scripted headset at 90 Hz;
- on **DisplayXR** v2.79.0-5-g9c0d5bd5a, in the game's process.

The compositor and the runtime ran on an AMD GPU (Radeon 890M), the game on the same one or on an RTX 5070 Laptop (driver 620.85.02).
Origins itself ran on that Monado in the lab ("Origins in the lab" below).
**Not tested yet: a real headset, WiVRn's own server, the Odyssey panel.**

## The ways

| | `[head] viewer=eyes` | `viewer=openxr`, headset | `viewer=openxr`, 3D panel |
|---|---|---|---|
| Eyes | HypXRland's shared page | xrLocateViews | xrLocateViews |
| Picture | Pharos's own half side by side window, woven by HypXRland | a screen standing in the room | the panel's own picture |
| Needs | `hypxr-eyes`; the game filling the panel | WiVRn or Monado, running and connected before the game | a runtime for the panel |
| HDR | yes, by design (static) | no: nothing is shown while it is on, with a log line | no |
| Extra work | none | one copy on the game's device, one on the session's | the same |

With `openxr`, `[stereo] mode=sbs` gives both eyes; `output=sbs` gives each its full resolution (`auto` means half on the desktop). Without
stereo the picture is flat, on the same screen. Frame Generation is off with `[stereo]` and this viewer. `[head] mode` makes the screen a window to lean
around in; with `off` it is a plain 3D screen.

## The page (`src/xr/eye_page.h`, `eye_source.cpp`)

`$XDG_RUNTIME_DIR/hypxr-eyes`, 112 bytes, written 120 times a second by `hypxr-eyes` (its EyePage.h): both eyes in metres
from the panel's centre, and whether a viewer is seen now. Pharos maps the file read-only as `\\?\unix<path>`; tested: the
values are the writer's, to the last digit printed, and a second `hypxr-eyes` is followed without a remap.

- Newer Wine keeps `XDG_*` from Windows programs, so the path comes from `process_env` (src/core/unix_env.cpp).
- `PHAROS_EYES_PAGE` names another file. In a Quiver lab the page is looked for at `/lab/hypxr-eyes`
  (`hypxr-eyes --page <instance>/lab/hypxr-eyes`), because the container has a runtime folder of its own (static).
- The page is panel-relative and Pharos doesn't know where its window is: right only for a window that fills the panel.
- Reading it races with the writer. `eye_page_test.cpp`: 3 million reads against a writer without pauses, none torn.

**When the viewer is lost** (`EyeHold`, both sources): the last position is held; when tracking is back the picture
eases over in 0.4 s; when the source itself is silent for 3 s it eases back to the nominal viewer. Tested for the page and
the session. DisplayXR keeps answering with the last eyes after `hypxr-eyes` stops, so there the view stays held.
The page's distance between the eyes is then replaced by a steady one ([HEAD_WINDOW.md](HEAD_WINDOW.md)); the session's is not.

## The session (`src/xr/session.cpp`, `runtime.cpp`)

**Core OpenXR**, with `XR_KHR_D3D11_enable`. It starts with the first picture and lives until the game ends or the viewer is
changed: 3D, flat, nothing to show, another picture size and lost tracking don't end it (tested).

- **Own thread, own D3D11 device.** Proton's bridge holds DXVK's submission queue during the whole of xrEndFrame (its source). On the
  game's device a slow runtime would stop its GPU work from any thread. Here the game copies its picture into one of three
  shared textures and goes on; the session takes the newest. The hand-over took at most 0.3 ms of the game's thread (tested).
- **Which kind.** A panel is a runtime with `XR_DXR_view_rig`, or a system named "HypXRland 3D Display" (proposed for a runtime of
  HypXRland's own, not decided). Everything else is a headset. `[openxr] display` overrides it.
- **Colour.** RGBA8 and BGRA8 pictures are copied as they are into an sRGB image; others (RGB10A2) are drawn into it.
  Tested: 128 comes out as 128 in all three.
- One swapchain with one layer, both eyes side by side in it: images shared across GPUs can't have layers.
- Before a swapchain is destroyed (the session's end, another picture size) the session's thread waits for its own GPU work: 2 ms at the end, at most
  33 ms at a new size under a full 5070 (measured on Monado, 94 sessions and 36 new sizes; no Xid, but none without the wait either). After one
  second it gives up and leaves the session undestroyed; there is none again until the game is restarted (tested on AMD with a queue that never finishes).
- No loader ships: Pharos asks the active runtime's library directly, so OpenXR API layers don't apply.

## A headset: a screen in the room (`src/xr/screen.h`)

The screen is placed on the first frame that is visible with a known head position: upright, straight ahead of where the player
looks (yaw only), 2 m away, its middle at eye level. `recenter_key` (F8) and the runtime's own recentring place it again.
Its width by default is 80 % of what both eyes see, at most 53 degrees: 2.0 m at 2 m in a headset with a wide view, about 1.2 m in
glasses with 42 degrees (calculated). Width, distance and height change live. A raised screen shows the seat's view, not one from below.

The eyes go to the window view relative to that screen. Tested on Monado: the stand-in draws points on the glass, 0.3 m in front of it and 1 and
20 m behind it; from the seat, leaning 40 cm and with the head turned 20 degrees, each eye saw every one within 0.6 pixels
(0.1 degrees) of where it is in the room; the same after each kind of recentring, and with the game on the 5070.

**Quads, not a projection layer.** Each eye gets its half of the picture on a quad that stands in the room. The picture is always
older than the moment it is seen, so both were tried with a game that stopped drawing, the head moving 10 cm to the right
(1 pixel = 0.2 degrees):

| moved from where it should be | frame and things on the glass | 1 m behind | 20 m behind |
|---|---|---|---|
| quad | **0** | 4.5 px | 11.9 px |
| projection layer | 13 px: they move with the head | 9.0 px | 1.3 px |

With quads the frame, the HUD and the crosshair stand still, and only the depth behind the glass follows late. With a projection layer
the whole screen swims with every movement, and Monado also showed each eye a strip of the other's picture beside the screen. Turning the head
doesn't matter for either. At a calm lean (20 cm/s) and 50 ms the far background would be 1 cm late, 0.3 degrees (calculated).

**Prediction.** The session measures how long after reading the eyes a picture is on the display, and locates the eyes that far ahead.
In the tests the eyes in the picture were then for the moment it was shown, within 0.5 ms on average. How well that fits a real head is up to the
runtime's own prediction (the scripted head has none).

WiVRn draws quads on the computer and sends the finished eye pictures; the Quest then corrects head movement for the whole picture
(HypXRland's reading of its source). So its delay adds to head turning and moving for the screen as for everything else in WiVRn.

## A 3D panel

- **DisplayXR.** Plain xrLocateViews answers for a camera rig of its own. With `XR_DXR_view_rig` a display rig one unit high at the origin
  gives each eye from the window's centre in window heights, and the raw result adds the window's size and `isTracking`.
  Tested at 3840x2160 and in a tile: exact to the last digit printed (0.01 mm). The runtime needs Xwayland, draws into
  a child of the game's window, and waits for the display in xrEndFrame (about 1 s on a hidden workspace; the game keeps its rate).
  Its views carry the same image when the picture is flat; the two rectangles then differ by a pixel, because equal ones make it
  switch to 2D, which HypXRland's `sbs always` cuts in half.
- **Any other panel runtime.** Core OpenXR gives each eye's place and four angles. The glass is where the edges of both views meet, which gives
  its size and the eyes in front of it, also when the runtime presents a larger window further away; the nominal viewer (`[head] distance`)
  moves with its size. The views go back with the picture exactly as they came. Tested: eyes and glass exact to 0.01 mm on Monado with a panel's angles
  (`display=panel`); the picture on a real panel runtime is not tested.
- Two eyes in one place mean no viewer (LeiaSR, or the display asleep): the view and the session stay (tested).

## When things go wrong

| | |
|---|---|
| no runtime, or its service or headset not there when the game starts | off, one log line; the game goes on (tested). Proton's bridge looks once, at launch: start the service first |
| the service ends under the game | the game goes on; a new session as soon as it is back, tried every 5 s (tested by ending Monado) |
| the headset goes to sleep or is taken off | the session waits, the view eases back to the nominal viewer (static) |
| closed from the headset's menu | off until the viewer setting changes or the game is restarted (static) |
| the runtime wants another GPU than the game's | off, one log line (tested) |

## Pacing

The session runs at the headset's rate and shows the newest picture again when there is no new one; the game never waits for it.
A 60 fps game on a 90 Hz headset: the screen itself stands still at 90, what is on it changes 60 times a second, every picture seen for one or two
refreshes, so moving things judder a little. Measured on Monado, game and runtime on the AMD GPU (the game on the
5070 is the same within 1 fps):

| game | headset frames/s | new pictures/s | game's worst frame |
|---|---|---|---|
| 61.5 fps | 90 | 61.5 | 16.6 ms |
| 45.5 fps | 90 | 45.5 | 22.3 ms |
| uncapped, light | 90 | 90 | 5.9 ms |
| 61.8 fps, GPU half loaded | 90 | 61.4 | 16.6 ms |
| **uncapped, GPU full, everything on AMD** | **32** | 32 | 25.5 ms |
| uncapped, GPU full, game on the 5070 | 90 | 90 | 7.6 ms |

The session only takes pictures the game's GPU has finished; before that, a full 5070 pulled the headset down to 35. When the game and the
runtime share one full GPU, the runtime itself doesn't get its turn: cap the game's frame rate there. With the GPU full, the session took
about 12 % of the game's frame rate (196 to 172 fps on the 5070, 67 to 58 on AMD; one run each).

## NVIDIA

**A headset runtime in its own process works** with the game on the 5070 and the runtime on the AMD GPU, if the runtime is set up for it: it
has to name the game's GPU to clients and share images across GPUs, as HypXRland's WiVRn does (`client-gpu`). An unpatched
runtime names its own GPU, and Pharos stays off. Tested on Monado with both GPUs visible: right pixels, 100 launches
with one session each and 51 sessions in one launch, no lost device, no hang, no Xid (100 clean launches rule out a fault in more than about 3 %).

**DisplayXR is refused there** unless `[head] openxr_on_nvidia=1`: it opens a window with a second device in the game's process, and
the game's own D3D11 device can then be lost (`VK_ERROR_DEVICE_LOST`, no Xid) or its Present never returns.

- With a new session every second it happened mostly after 1 to 22 sessions; 112 sessions on AMD had none.
- One session for the life of the game isn't safe either: HypXRland's tests lost the device in **8 of 150 launches**, always between the
  runtime's window and its swapchain. A second device without a window: 0 of 5 launches with 100 openings; a second window on the
  game's own device: 0 of 5 with 142; a session on the game's own device hung at quitting in 3 of 38, two of them with an Xid 13
  (all theirs: docs/openxr/15-displayxr.md, section 6.5, on branch displayxr-exp).
- It needs no OpenXR: a plain second window with its own device does it too (`XT_CASES=165w`: after 10 windows in one run, not in 98 in
  another). So the fault is below Pharos and DisplayXR. Two DXVK devices that both present seem to be what it takes.
- No help: pausing the game's presents, holding DXVK's submission queue, `__NV_DISABLE_EXPLICIT_SYNC=1`, a top-level window.

`viewer=eyes` opens no second window or device.

**What DisplayXR costs there**, fullscreen 3840x2160 at 165 Hz, the 5070's picture shown by the AMD GPU (3 s means, one run each):

| | nothing to draw, uncapped | capped at 165 fps | 9.7 ms of GPU load |
|---|---|---|---|
| never presented | 0.02 ms a frame | | 9.70 ms |
| presented, Xwayland | 2.52 ms | Present 0.67 ms, 160 fps | 10.00 ms |
| presented, Wine's Wayland driver | 2.87 ms | Present 0.02 ms, 165 fps | 12.71 ms |
| session | 3.90 ms; 164 pictures/s, xrEndFrame 5.95 ms | Present 0.00 ms; 154 pictures/s, xrEndFrame 5.98 ms | 10.37 ms; **23 pictures/s, xrEndFrame 42 ms** |

At 60 Hz xrEndFrame takes 16.5 ms. The copy to the AMD side is about 2.5 ms of a frame that has nothing else to do, and
0.3 ms on Xwayland when the GPU is busy. **A game that fills the GPU starves the session**: it made 96 frames/s and the
display got 23. The likely reason is that the runtime's work queues behind the game's (not established).

## Running the tests

`screen_test.cpp` and `eye_page_test.cpp` (tools/interop-test) run natively. `xr_session_test.sh` runs the stand-in in a container of
HypXRland's image: on DisplayXR, or with `XT_MONADO=<directory with a build of WiVRn's Monado>` the tests of `xr_monado_test.py` on a scripted
headset. `XT_GPU=nvidia|both` puts the game on the NVIDIA GPU. The files say how they are built.

## Origins in the lab

Lab run r106 (2026-12-26): Discovery Tour, 1280x720 for each eye, `mode=miniature`, `stereo mode=sbs output=sbs`, the game on the RTX 5070, Monado on the AMD GPU,
stock GE-Proton11-12, real clock. One launch of ten minutes, and a second one without the service.

| Check | Result (*live*, measured in Monado's picture and looked at) |
|---|---|
| Each eye's picture, start-up to world | Right. What is far lies 23 pixels of 960 further right for the right eye, what is nearer than the glass the other way |
| Leaning 150 mm | The frame stays within 1 pixel of its place in the room; the background shifts 55 pixels with the head, the player character a little against it |
| Title, main menu, loading screen, map, pause menu, stereo off and on | The same screen and one session. The fog needs a moment after stereo is switched, without the headset too |
| A tour icon on its light beam (Sphinx) | Within 3 pixels from five places in both eyes, except where the character's head hid the place from one eye: there the icon stood 12 pixels aside. `viewer=fixed` with the same eyes gives the same camera and also moves the hidden icon (STEREO.md, `stereo.markers`) |
| Frame rate, uncapped | 76.5 fps with the session, 81.2 with `viewer=fixed`; the headset kept 90.0 at 76, 60, 45 and 30 fps, no picture left out |
| Prediction (`ahead_ms`) | 24 ms at 76 fps, 23 at 60, 28 at 45, 33 at 30; the eyes in the picture were then for the moment it was shown, within 0.5 ms |
| F8, and the headset's own recentring | The screen is straight ahead again; F8 did nothing else |
| `life-size` | Runs, 67.5 % of the game's view |
| Monado ended | The game went on (30 fps cap); about 5 s after Monado was started again the session was back |
| Quit to Desktop with the session running | Ended in 3 s, no lost device, no Xid |
| Launched without the service (r107) | The game runs at its cap, one log line says to start the service first. The desktop shows what `[stereo]` asks for: with `output=sbs` two squeezed pictures side by side, two equal ones after `mode=off` |

Runs r108 and r109 (2026-12-27, the same setup, with the wait before a swapchain is destroyed): 14 new picture sizes in one session (the game's window
resized live to 1024x576, 960x540 and back), the runtime ended and restarted twice, `viewer` switched away and back six times, and two quits with the
session running, exit code 0, 3.3 and 3.5 s after the last key: no session left behind, no lost device, no Xid. Uncapped 72 fps with the session, 78 with `viewer=fixed`.

Not run in Origins: the bow's crosshair, the story, a higher resolution.

`tools/lab/openxr` does it: Monado runs in the test container, and its socket and client library go into the instance's own `lab/` folder, so Quiver, the real
prefix and the active runtime stay as they are. `head` (`quiver lab call origins head`) includes the session's numbers.

    XT_MONADO=... HYPXR_TOOLS=... DXR_IMAGE=... quiver lab gpu --for origins -- \
      tools/lab/openxr host up launch window screens icon load recentre lifesize lost quit noruntime down

F8 is free in Origins' default keys (read in the lab copy's ControlMappings.xml: of the F keys only F1 and F3 are bound).
