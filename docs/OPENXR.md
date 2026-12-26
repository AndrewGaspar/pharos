# The viewer's eyes and OpenXR

What feeds the window view (`[head]`, src/head) with a real viewer, and how the picture gets to a 3D display.
Target: Samsung's Odyssey 3D (3840x2160, half side by side) under HypXRland. "Tested" below means the
stand-in game of `tools/interop-test/xr_session_test.*`: DisplayXR v2.79.0-5-g9c0d5bd5a under Proton
(GE-Proton11-12-x86_64 and -hypxr) in an isolated compositor, simulated eyes, an AMD GPU. **Not tested yet: Origins itself,
the panel, NVIDIA.**

## Two ways

| | `[head] viewer=eyes` | `[head] viewer=openxr` |
|---|---|---|
| Eyes | HypXRland's shared page | xrLocateViews |
| Picture | Pharos's own half side by side window, woven by HypXRland | two views submitted to the runtime |
| Needs | `hypxr-eyes` running; the game filling the panel | an OpenXR runtime with `XR_DXR_view_rig`; Xwayland; `[stereo] mode=sbs` |
| HDR | yes, by design (nothing in the way of the present path) | no: refused with a log line (static) |
| Pacing | the game's own Present and Reflex | the runtime's window paces itself; the game's Present goes on unseen below it |
| Extra work | none | one copy on the game's device, one on the session's |

Frame Generation is off in both, because it is with `[stereo]`. Both need the window rule `depth = 0` in HypXRland (else
the compositor shifts the eyes again), with `stereo = 'hsbs always'` for `eyes` and `'sbs always'` for DisplayXR's window.

`eyes` is the simpler one for the desk display. `openxr` is the start for headsets, which v1 refuses: they need a pose and
a frustum per eye and per frame instead of a window.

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

## The session (`src/xr/session.cpp`, `runtime.cpp`)

- **Own thread, own D3D11 device.** Proton's bridge holds DXVK's submission queue during the whole of xrEndFrame
  (its source), and DisplayXR waits for the display there: 12-14 ms a frame, about 1 s on a hidden workspace. On the
  game's device that would stop its GPU work from any thread. Here the game copies its picture into one of three shared
  textures and goes on; the session takes the newest. Tested: 124 fps shown and 124 fps on a hidden workspace while the
  session did 0.8 frames/s; the hand-over took at most 0.16 ms of the game's thread.
- **Eyes.** Plain xrLocateViews is not a window on this runtime: it answers for a camera rig of its own (HypXRland's
  measurements). With `XR_DXR_view_rig` a display rig one unit high at the origin gives each eye from the window's
  centre in window heights, and the raw result adds the window's size and `isTracking`. The view state's flags don't
  change when the viewer is lost. Tested at 3840x2160 and in a tile: exact to the last digit printed (0.01 mm).
- **Colour.** RGBA8 and BGRA8 pictures are copied as they are into an sRGB image; others (RGB10A2) are drawn into it.
  Tested: 128 comes out as 128 in all three.
- **2D.** The session only runs while the picture is side by side. When both views show the same image, DisplayXR goes
  2D after 0.5 s and fills the window with it, which `sbs always` then cuts in half (seen in a test).
- **Failures.** No runtime, a refused session, Wine's Wayland driver (-6): one log line, the game goes on (tested). Proton's bridge
  waits for ever when it found no runtime at launch; Pharos checks its registry value first. A single xrEndFrame
  failure (-2, a frame without an image) is not the end (tested with `DXR_VK_ACQUIRE_TIMEOUT_MS=50`).
- The runtime has to be on the game's GPU; otherwise the session is refused (static).
- DisplayXR draws into a child of the game's X11 window. Overlays on the game's own swapchain are below it.

No loader ships: Pharos asks the active runtime's library directly, so OpenXR API layers don't apply.

## Running the tests

`tools/interop-test/eye_page_test.cpp` runs natively. `xr_session_test.sh` runs in a container of HypXRland's
image with only the AMD render node; both files say how they are built.
