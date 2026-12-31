# Stereoscopic 3D (`[stereo]`, experimental)

Both eyes are drawn from the same simulated frame and shown side by side. **This is the standard for 3D in every
game: a second view that is really rendered**, decided by the person on 2026-12-27. A second eye guessed from the
first one's depth is not a goal in any port. The plan for the newest games is in [STEREO_PLAN.md](STEREO_PLAN.md).

The aim is XREAL glasses in
3D mode under HypXRland, at 1080p60 per eye with DLSS Performance. Code: `src/stereo/`. The idea
comes from torchbearer (Alan Wake Remastered), which renders twice by calling the engine's frame
function again. Origins can't be done that way. Its engine has separate simulation and render threads
and nine recording threads, and Denuvo/VMProtect rule out patching its code. So Pharos does it at the
Direct3D 11 level.

"live" = observed in the lab (t1, 2560x1600, Discovery Tour), "measured" = numbers from logs or
captures.

## How it works

### 1. Record the frame, submit it twice (`record.cpp`)

The render thread issues each frame on the immediate context (live, capture cap-001):

- about 53 `ExecuteCommandList`s, holding about 14,500 indirect draws recorded on deferred contexts;
- about 120 draws, dispatches and copies of its own.

While stereo runs, every immediate-context call the game makes between two Presents is recorded,
with its arguments, COM references and uploaded data:

- state setters, draws, dispatches, copies and clears;
- `Map`/`Unmap` uploads and `UpdateSubresource`;
- `ExecuteCommandList`.

At Present the frame's image (the left eye) is copied out, the recording is replayed (the right eye)
and the two images are composed. Command lists are re-executable in D3D11, and the data mapped into
them is baked in, so replaying a list costs DXVK's CS thread the same work again but no game CPU.

The replay leaves some things out or reproduces them differently:

- **Queries and readbacks are skipped.** Map READ, copies into staging and Begin/End are left out;
  the game keeps the left eye's results.
- **Calls from the mod itself aren't recorded.** These are recognised by the return address being in
  our DLL.
- **Uploads into resources the GPU never writes are skipped.** That means texture/mesh streaming
  (no render-target, depth or UAV binding, and not a constant buffer). Re-running them is pointless,
  and wrong when the source ring has been refilled since. That refill was the green/magenta texture
  corruption seen while bisecting, which turned out to be a broader problem with copies (next item).
- **Copies whose source the CPU writes (dynamic or staging) read a GPU snapshot.** The source region
  is copied into an arena of ours when the game issues the copy, and the replay copies from the
  arena. Bisected live: replaying immediate-context copies alone corrupted textures (green/magenta
  surfaces), because the game had refilled their upload ring by the time of the replay.
- **Map data goes through a cached shadow.** Reading back what the game wrote into a mapped dynamic
  buffer means reading write-combined memory, measured at ~20 MB/s. Even 0.3 MB a frame cost ~20 ms,
  and 31 MB at the title screen cost seconds. So while recording, `Map` hands the game a cached
  shadow, and `Unmap` copies it into the real mapping. A WRITE_NO_OVERWRITE map copies, and records,
  only the bytes that changed.

**Check: with zero separation the replayed eye must match the original.** It does exactly
(0 of 4 M pixels differ) at the title and in the world, once the per-eye state below is in place.
With only DLSS shared the mean difference was 0.2/255. With everything per eye it's 0–0.5/255: fine
noise over textured surfaces, likely the two DLSS instances (live).

### 2. Per-eye camera (`camera.cpp`)

The camera reaches the GPU through constant buffers (names from the shaders' reflection data):

- **`PassParams` (cb1, 2 KB pool buffers)** carries the eye position, view, projection, view-projection
  and their previous-frame versions, `viewTranslation` (the engine renders camera-relative: 79 of 100
  vertex shaders compute `(pos - viewTranslation) x viewNoTranslationProj`), the frustum planes and
  the reverse projections.
- **`InstanceParams` (cb3, 512 B)** carries a per-draw `worldViewProj`, used by 9 of 100 vertex
  shaders.

These buffers are written on deferred contexts and baked into command lists that both eyes execute.
So while stereo runs:

1. **Each bind is redirected.** On any context, every bind of a `PassParams` that describes a
   perspective, non-square view (cube faces and shadow views are square or orthographic), and of an
   `InstanceParams` whose `worldViewProj` equals that view's `viewProj x world`, goes to a slot in a
   32 MB pool buffer of ours.
2. **Each slot holds two versions, computed at bind time.** Each eye's camera is moved along the
   camera's right vector by +/- separation. Convergence is an NDC shift, `x += k w` with
   `k = m00 d / Zc`, giving zero disparity at Zc.
3. **Uploads pick the eye.** Before a command list executes, its slots get the version of the eye
   being drawn: the left eye for the game's own submission, the right eye for the replay.
   Binds made on the immediate context itself don't use the pool: each binding point (stage and
   slot) has a dynamic buffer of ours, written with `Map(WRITE_DISCARD)` at the bind (the left
   eye) and again by the replay (the right eye). See Performance for why.

The data comes from the same kind of cached shadow (`Map(WRITE_DISCARD)` of those buffer sizes, any
context).

**Which write a bind reads** (`written.h`, `writes.h`; *test* `written_test.cpp`, `writes_test.cpp`; *live* in the menus and on a story save). A context's own write counts
within its command list; otherwise the newest write of any context does. Until 2026-12-28 the context's own last write was
used however old it was. A new buffer at a released one's address starts with nothing known, or its first contents.

- **"Newest" is by the order of recording**, which is all a bind on a deferred context can know. The GPU gets the writes in the
  order the lists run. The two differ when a list is recorded early and runs late, or when the newest write is in a list that
  runs after the reader: then the choice is wrong. The immediate context knows more: it keeps its own write until a newer
  one's list has run.
- **What the engine does is known in part.** In 38 captured frames (menu and world) each of the 22,230 camera buffers bound at cb1 and
  cb3 was bound in one command list only, or only on the immediate context, never in two lists (*live* captures, up to
  December 2026). That fits lists that write what they bind, where the rule is exact, but the captures don't show who
  wrote, nor the order of recording. Nine buffers in ten come back in the next frame.
- **The log counts it**: "the context's own write not the newest", "with other contents", "only written on another context" for the
  camera binds, and "constants written outside the command list that reads them", with how many of those were "read before its
  writer ran" or had "another write ran after it", judged when the list runs. The last two should be 0.
  In eight launches (main menu and Options, 3D and head window on, *live*, build 4a817716) both were 0.00 in every line, with up to 132 such
  reads a frame. `PassParams` and `InstanceParams` were never older than the newest there; the effect cameras' own copies were, up to twice a frame around Options.
  In the world too (*live*, `tools/lab/world-look`, build bc8f8d0c, 3840x2160, head window on and off, 18 minutes: Alexandria, Giza, the
  buried hall near Siwa, map, inventory, pause menu with Options, teleports) both were 0.00 in every line, with up to 645 such reads and 6,900
  `InstanceParams` binds a frame, and neither those nor `PassParams` were ever stale. Not run: a ride, a cutscene, the night.
- **What it costs** (*measured*, once each, the same view from a fresh start, 3840x2160 half side by side, head window off): 16.25 ms a frame
  over 20 s with this rule, 16.41 ms with the build before it; the spread within a run is 0.1 to 0.2 ms, so no cost shows. Offline, threads that do nothing else but
  4,300 writes and reads a frame need up to 0.5 ms each.
- **Creating a buffer takes no context's lock** (*static*, and *test* `writes_test.cpp` under ThreadSanitizer). Buffers are created with other
  locks held, D3D's own among them (`marker_history_filter`), so `created` only notes the time under a lock that nothing else is
  taken under; a context's older write then doesn't count. What `read` returns is a copy or the context's own entry, which only
  that context's lock holder changes and nobody removes.

Measured in the world: per frame, ~480 main-view `PassParams` and ~3,800 `InstanceParams` binds are
redirected, and ~5 MB of slots are uploaded per eye.

Check, measured on screenshot pairs:

- **Title:** the 3D logo comes out of the screen (−19 px) and the background is behind it (+10 px).
- **World:** far walls show +20 to +24 px, against +22 px predicted for 30 m at 4 m convergence,
  2560 px wide.
- **Anaglyphs** of the Alexandria courtyard and Giza show consistent geometry, shadows and lighting.

### 2b. Effects with their own camera copies (`camera.cpp`, "effect cameras")

Some effects don't read the camera from `PassParams` but from a copy in a constant buffer of their
own. Left alone, both eyes use the left eye's copy. Found in capture cap-001 (Alexandria harbour)
from the shaders' reflection data and CB dumps:

| Effect (`[stereo] effects` name) | cbuffer (slot) | Fields | Form |
|---|---|---|---|
| SSR (`ssr`) | `NewSSLRShared` (PS cb7, 512 B) | `worldToProj`, `prevWorldToProj` | viewProj, linear-depth row 2 |
| Volumetric fog (`fog`), 16 CS | `VolumetricFogAllParamsCustomLayout` (CS cb5, 4 KB) | `SSToWS`, `EyePositionWS` | (x z, y z, z, 1) → world; position |
| Near clouds' ray march (`cloudmarch`) | `CloudsRayMarch` (CS cb6, 8 KB) | `Camera[0].PlaneTopLeft`, `PlaneRight` | ray = TL + u R − v U |
| Cloud composite (`clouds`) | `CloudsCompositeViewCache` (CS cb6, 16 KB) | `Proj2World` | (cs.x, cs.y, 1) → sky direction |
| Shadow mask stabilisation (`shadow`) | `ShadowMaskStabilization` (CS cb6, 256 B) | `SSToWS`, `LastSSToWS` | as above |
| Sun flare occlusion (`flare`) | `SunFlareOcclusion` (CS cb6) | `ViewProj` | viewProj |
| GPU occlusion tests (`cull`), Origins | `HZBConsts` (CS cb7) | `ViewProjectionNoTranslation`, `ViewTranslation` | world minus position → clip |

The clouds are drawn in three steps (cap-001): the near clouds are ray-marched into a 742x464
texture in screen space (`CloudsRayMarch`), blended with the previous frame's (`CombineCloudsTexture`),
and the composite (`CloudsCompositeViewCache`) maps each pixel to a sky direction to read the far
clouds from a 1280x1024 view cache and puts the near ones over them. The sky pass reads the result.
With both copies mono, the clouds came out at mixed depths in front of the mountains.

**How:** shaders whose reflection data names one of these cbuffers are classified `CamEffect` when
the game creates them, and the fields' offsets are read from the reflection data (RDEF). At each
draw/dispatch of such a shader, the buffer bound at that slot (read back with
`*GetConstantBuffers1`) is copied into the camera pool with the fields moved to each eye, the slot
is pointed at the copy for that one call and then given back. Deferred contexts use the per-command-
list slots of §2; the immediate context uploads the eye being drawn (the replay runs the hook again
for the right eye). The data comes from the cached shadow of the buffer's last `Map(WRITE_DISCARD)`
on that context. If that context didn't write it, the latest write from any context is used. Live,
the fog's buffer is always written on another deferred context than the one that dispatches (16 of
the 26 buffers moved per frame). The buffer sizes involved are learned at the effects' draws (live:
256 B, 4 KB, 8 KB, 16 KB, plus the 512 B already shadowed for `InstanceParams`), so only maps of those
sizes are shadowed. A shadow is dropped once the buffer is written another way (`WRITE_NO_OVERWRITE`,
a partial `UpdateSubresource`).

**No D3D call while one of our locks is held.** The per-context state has a lock, because the
immediate context's maps come from several game threads. The uploads and binds that follow from it
happen after the lock is released. (A build that uploaded under the lock hung before its first
Present once, live. It wasn't seen again after the change, but the host was heavily loaded then, so
that's suggestive, not proof.)

Each field is first checked against the main view (the latest main `PassParams` of the command
list, else of any context). A field that isn't a copy of the main camera is left alone. Live, that's 2 per frame: the cloud
view cache's ring cameras, whose `PlaneRight` can line up with the main view's right vector. So the
ray-march planes must also span the screen (2 NDC per unit of u, centred). Per eye:

- **viewProj copies:** the same as `viewProj` in §2: translation by the eye offset, then `x += k w`.
- **screen-to-world (`SSToWS`):** the input x is NDC, and the eye's NDC is the centre's + k, so
  column 2 −= k × column 0. Then the position column += the eye offset.
- **directions (`Proj2World`, the ray-march planes):** the eye's pixel sees the centre's direction
  at NDC − k. The shift in the matrix's own units is measured on the matrix (the NDC of two
  directions it produces), and the constant column (or `PlaneTopLeft`) moves by it.
- **positions:** + the eye offset.

**Measured** (t1, 32.5 mm, 4 m convergence, render 1484x928; expected disparity at infinity +31.2 px).
Disparities are taken from one hsbs frame (both eyes at once, ×2 for the half-width squeeze).
Captures a few seconds apart can't be compared: the clouds, the time of day and the camera move.
Only patches at 0 px with all effects off (the volumetric clouds) are counted:

| `[stereo] effects` | Giza, volumetric clouds (median) |
|---|---|
| none (the bug: clouds at screen depth, in front of the mountains) | 0.0 to +0.2 px |
| `clouds` (composite only) | +0.6 px: these clouds are all near-layer |
| `cloudmarch` | +30.8 px |
| all | +29.4 px |

- **Composite on far clouds: not verified.** No far clouds were visible during the runs, and the
  composite alone doesn't move the near layer. Its matrix maps 1.00 NDC per unit, as expected.
- **2D cloud layers already correct:** the sky pass's own layers (Alexandria at dusk) were already
  at +31.5 px with effects off, because they take the camera from `PassParams`.
- **SSR, Alexandria quay, water region:** with `ssr`, 45 patches match between the eyes, at +28.4
  to +29.0 px (reflected buildings behind the surface). Without it, 24 match, spread up to +34 px
  (beyond infinity: inconsistent eyes). Visibly, the right eye's reflections were smeared, and are
  now as sharp as the left's.
- **Fog:** no colour artifacts or ghosts (all effects on, Giza and Alexandria).
- **Zero separation, all effects on:** L/R difference 0.24/255 mean, the same as before.
- **Frame rate (Giza, uncapped, GPU to itself):** 52.7 and 52.8 fps with all effects, against 53.0
  and 52.6 with none. Cost: ~26 buffer copies of ≤16 KB per frame.

Not moved (deliberately): the temporal reprojection matrices (`SSToLastFrameSS` of the fog and of
`CombineCloudsTexture`). They map an eye's screen to its own previous screen. That's the same
matrix for both eyes when the camera is still, and only second-order different while it moves.
Under the head window they do need its off-centre term, for both eyes alike ([HEAD_WINDOW.md](HEAD_WINDOW.md)).
Also not moved: the fog's light-culling view matrices (`VolumetricFogLightCullMask`), GI and the water's particle projection (VS stage).

### 3. Per-eye temporal state (`temporal.cpp`, DLSS in `upscaler.cpp`)

**DLSS** has one NGX feature, and so one history, per eye.

**The game's own temporal state is learned at run time.** For 4 frames, every draw, dispatch, copy
and clear on every context reports what it reads (PS/CS SRVs, copy sources) and writes (RTVs, DSV,
UAVs, copy destinations, clears). The lists are kept in execution order: per command list, merged
when the immediate context executes it. A resource whose first access in a frame is a read, and that
this frame or the previous one wrote, carries state across frames. That covers ping-pong pairs.

Live, in the world: 39 such resources. Each gets a handling:

- **Per-eye twins, swapped with GPU copies around the right eye's pass.** These are the ones laid out
  like the screen (render resolution and its fractions with the screen's aspect ratio, froxel
  volumes), plus small buffers and 1x1 values. 31 resources:
  - render-resolution RGBA8/RGBA16F/R32F/R8 histories;
  - 742x464 and 371x232 SSAO/volumetric buffers;
  - 93x58x252 froxel volumes;
  - exposure (1x1);
  - small buffers.
- **Shared between the eyes:** world-space data, i.e. the 128x128x300 GI volume, cached shadow
  cascades (512x512x3) and square maps.

**Cost: about 3 ms of GPU copies a frame at 1484x928.** The swaps take 4 copies per resource per
frame.

**Relearning:** at start, and again when the size of the frame changes by more than 25% for 90
frames (title → world, other areas), and when the render or window size changes (static, not run).

**Cost of a round.** Up to v42 each of its four frames took 45 to 127 ms in the world, one after the other.
A 13-minute session (2026-12-27, v42, its log) had 18 rounds, and 8 of its 11 worst pauses were these. The
learner kept every access in a list, 1 to 3 million a frame because each draw reports all bound views, and
hashed them all on the render thread at the end of the frame. Now it keeps one entry per resource
(`src/stereo/access_set.h`) and skips a view its slot already reported. Offline
(`tools/interop-test/access_set_test.cpp`): the same result as the list in 200 random frames, and 1.1 ms
instead of 78 ms for the end of a frame with 2.6 million accesses. Not yet run in the game; reading the
bound views on every draw still costs something. The log's `stereo: learning frame` lines say how much.

Measured at zero separation in the world: the L/R difference went from 0.2/255 mean (DLSS shared)
and visible lighting patches that differed between the eyes, to 0.5/255 of uniform noise with no
structure.

### 4. Output (`stereo.cpp`, `core/hyprland.cpp`)

- **`hsbs` (and `auto`):** each eye squeezed to half the window's width in the window's own
  swapchain.
- **`sbs`:** the swapchain is created twice the game's width. `GetDesc`/`GetDesc1` report the game's
  width, and `GetBuffer(0)` returns a one-eye back buffer of ours. Each eye is then copied 1:1 into
  its half. Live: the game kept rendering 2560x1600, and the swapchain was 5120x1600.

Under DXVK, `sbs` can't reach full resolution in a 1920 window yet:

- DXVK sizes its Vulkan swapchain from the surface's `currentExtent` whenever the surface defines one
  (`Presenter::pickImageExtent`, DXVK 3.1.1).
- The user's GE-Proton11-12-hypxr (`WINE_VULKAN_ALLOW_LARGER_SWAPCHAIN=1`) only raises
  `maxImageExtent`. `currentExtent` stays the window, which suits vkd3d-proton, whose separate patch
  creates the swapchain at the buffer size (confirmed by the torchbearer session).
- So under D3D11, `sbs` is scaled down to the window. It's a filtered half side by side until DXVK
  gets the same change, which is why `auto` = `hsbs`.

**`eye_size=half` (Origins, `hsbs` only, off by default; run in the lab, r28 and r29).** With `hsbs` on a
3840x2160 display each eye was drawn at 2562x1440 and upscaled to 3840x2160, then squeezed to 1920x2160. A
display that shows each eye 1920x1080 (HypXRland averages the rows down when its weave has `view_scale` 0.5)
throws three quarters of those pixels away. With `half`:

- `render_scale.cpp` halves the game's PixelDensity, so Quality draws 1280x720 and Native 1920x1080. Pixels stay
  square, so the camera, culling and the screen-space effects need nothing. The ini keeps the unhalved value.
  With the game's own Resolution Scale (`quality=custom`, `render_scale=0`) nothing is halved in the game, because
  the game would save it; the upscaler then filters a larger render down to its output.
- `upscaler.cpp` upscales to half the window's width and height. The composite stretches that over the window
  under the UI texture, which stays at the window's size: 1920x2160 per eye after the squeeze, as before.
  The composite's sampler (s2) is a point one for that draw, so each scene pixel becomes 2x2 equal ones and
  squeezing gives it back unchanged; the linear sampler would blur it by 1/8, 3/4, 1/8 on each axis. The UI is
  read 1:1 either way.
- Frame Generation needs the scene without the UI at the finished picture's size, so it gets a stretched copy.
- The texture LOD bias follows render size / upscaler output.
- It switches while the game runs. The eyes' own histories (section 3) are then learned again, as now after any
  change of the render or window size in 3D: they are kept per texture, and the game makes new ones.
- `tools/lab/half-check` compares it with `window` at 3840x2160, as rendered and averaged to 1920x1080 per eye, and
  switches it, quality and 3D during play (`--help`; `--mod` names the package).

Measured (r28, RTX 5090, 3840x2160 `hsbs`, one standing view in Discovery Tour with crowd density 40, no caps; GPU time = use x frame time):

| each eye | GPU ms | fps |
|---|---|---|
| window Quality, 2562x1440 to 3840x2160 | 12.9 | 71 |
| window Performance, 1920x1080 to 3840x2160 | 10.7 | 84 |
| half Native, 1920x1080 | 10.2 | 88 |
| half Quality, 1280x720 to 1920x1080 | 8.7 | 101 |

So half Native costs 21 % less GPU time than window Quality, and half Quality 33 % less; window Quality measured again at the
end was within 1 %. A tour's panel was open over the half Native step. The time of day moved between the steps, so the
pictures don't tell which looks sharper. Every size came within 2 s, also with 3D off and on again during play, both eyes stayed complete
and the log had no fault (r29). In `half` 99.9 % of the scene's rows were equal pairs, as the point sampler should give; the
pause menu was the same as in `window`. Not run: `half` with Frame Generation or with FSR, and on a real display.

Full side by side and OpenXR never use it.

**The window is tagged for HypXRland.** The tag is `stereo-hsbs` or `stereo-sbs` (the user's
`hyprland-xr.lua` maps `stereo-<layout>`). It's set over Hyprland's IPC socket from inside Wine,
ported from torchbearer. `mode = auto` turns stereo on while HypXRland reports the game's monitor as
`"stereo": "sbs"`. At swapchain creation Pharos briefly marks its window title and checks which
mapped client reports that marker. It uses that client's monitor, including when another output
has focus. A headless game with no matching desktop window selects mono and can use frame generation.

An eye-tracked monitor (`"stereo": "sr"`, Odyssey 3D) counts for `auto` only when Quiver started the game for its 3D
display (below, "The display Quiver started the game for"): it's as often meant for 2D, and the monitor doesn't say
which it is this time. `mode = sbs` works there without Quiver.

**3D starts when the display can show it** (`stereo/show_gate.h`, `core/shown_display.*`; Origins and Odyssey, `hsbs`). A half
side-by-side picture is right only while the compositor splits the window. Until then, and whenever it doesn't, the
window has no tag and shows the game's own flat picture at full resolution:

- until 15 complete frames in a row, with everything a pair needs made before the tag is asked for. (v42 tagged first.
  In the person's trial on the Odyssey 3D, 2026-12-28, the tag was on at 00:24:12.675 and the eye textures were made
  at 13.723, so for a second the flat picture was split.)
- on a flat monitor, in a window that isn't split within 3 s of the tag, or in one the game has misplaced (below).

`stereo.shown` in Quiver's options ("3D on this display") and `pharos.log` say why, or what each eye gets and what it
would get at the monitor's own size. Once on, 3D stays through loading screens (the same picture for both eyes); a
fault must last a second to end it, and it comes back after 3 s without one, twice as long each further time.
Where no compositor splits windows (gamescope, another desktop, a stream) `sbs` still means always.

Tested offline (2026-12-28; HypXRland 5b400c468 nested headless with a 5120x1440 and a 3840x2160@165 scale 1.5
`stereo = "sr"` output, GE-Proton11-12, a stand-in for the game that shows red left and green right, the monitor captured
all the way from the splash on):

| | Seen |
|---|---|
| 3840x2160, the 3D monitor is X's main one | Every capture right; tag to split to first pair 7 ms; `on, 1920x2160 for each eye` |
| 1920x1080 | The same, `on, 960x1080 for each eye; 1920x2160 if the game is set to 3840x2160` |
| The other monitor is X's main one, also with two 3840x2160 monitors | Never tagged. `the window's shape isn't the picture's` while the window is a strip, then `the game thinks it's on another monitor` |
| On the 2D monitor | Flat: `this isn't a 3D display` |
| No window rule for the tag | Flat after 3 s, tag taken off once: `the display doesn't split this window` |
| `mode = auto` on `"sr"` | Flat (when Quiver hasn't said otherwise, below) |
| `mode = auto` on an `"sbs"` output | Stereo splash, then 3D, as before |

Setting or removing the tag sent the window no size, move or display-mode message (12 switches). Not tested: the lens,
Origins itself, and anything in Odyssey. The rules alone: `tools/interop-test/show_gate_test.cpp`.

**The splash** is packed for two eyes only where the compositor confirms it splits that window, which needs an `"sbs"`
output, or where there is no such compositor. Up to v42 `mode = sbs` packed it anyway: on the Odyssey 3D it stood there
as two squeezed halves for 7 s (the trial's log, 00:24:05.3 to 12.3).

**Which monitor.** Under XWayland a game's place, size, mode list and pointer come from X's main monitor
(`xrandr --primary`; without one, the first), until Wine learns that its window is on another one. Origins switches through
DXGI: SetFullscreenState on the output it chose, ResizeTarget, ResizeBuffers, with its window at 0,0 (static, 0xba8a30 and
0xba9ee0). `game4.cpp`, a stand-in outside the repo, makes the same calls. Measured with it (GE-Proton11-12, HypXRland
nested), the window opening on the 3840x2160 monitor while X's main one is the 5120x1440 one:

| | The game ends up with | In the 3840x2160 surface |
|---|---|---|
| In front from the start, as in the trial at 00:24 | 1920x1080, on the main monitor | the picture is 2560x1440 at 1280,0: Wine enlarges it for the 5120x1440 monitor and centres it there |
| Given the focus some seconds later, as at 01:19:50 | 3840x2160, on the 3D monitor | the picture fills it |
| The 3D monitor is the main one | 3840x2160 | the picture fills it |

**The first row is the trial of 2026-12-28, 00:24**, by its log: the same modes and window sizes in the same order. Hyprland
makes the window fullscreen because the game asks. With the tag on, the left eye would get two thirds black and then half of
the left eye's picture, and the right eye the other half and the whole of the right eye's; nothing in the lowest third. The
person saw a menu that was doubled, not around the middle, different for each eye and only in the top half. That the picture
lay there in the trial is inferred: its log has no rectangle for it.

**The second row is the trial at 01:18.** The game had started off every screen at 1920x1080, without the focus. Focusing it
at 01:19:50 made 3D work, with the main monitor still the wrong one. The stand-in goes through the same window sizes and
modes and ends the same way, also if the window had the focus before. So the focus isn't what counts: Hyprland tells the
window its real place again (WM_SIZE 1280x2160), Wine then has it on the 3D monitor, and the game goes fullscreen *there*,
where 3840x2160 is in the mode list. At 00:24 it switched again while Wine still had the window on the main monitor. That
Origins switches because of that message is inferred from the 0.1 s between them; the stand-in is told to.

The mod can't move a picture that is in the wrong place, but it can move the window (`[display] move_to_shown`, on; Origins; built on 30 December 2026). In a player's session the
game started on *Automatic*: X had no main monitor, the first was the 5120x1440 one, whose list has no 3840x2160, so the game chose 1920x1080 and its picture
filled a corner of the 3840x2160 monitor until they refocused the window (reported, with the log). That made Wine move the window, and Origins sets its
display up again when its window has come to another monitor (static: WM_MOVE and WM_WINDOWPOSCHANGED, 0xa60f4c and 0xa60f00, to 0xa6c690 and 0xa4c520). So when the game
covers the monitor Wine has it on, the compositor shows it on another one and both sides know that for 1.5 s on end, Pharos puts the window onto the shown monitor
itself. Only while it is the foreground window, without activating it, at most twice a start and 5 s apart, never for a smaller window, also in 2D; each time `pharos.log` has a line. With a stand-in that makes Origins' display calls and answers a move as described (nested HypXRland on the AMD card, monitors side by side as
the player's, 30 December 2026): without it the game stays at 1920x1080 in a part of the 3D monitor for the whole run (14 s) and flat; with it one move, 2 s after the game's window came up, and the picture fills the
monitor at 3840x2160 with 3D on 1.2 to 1.5 s later (4 runs). A terminal that had the keyboard focus kept it. Wine still named the game as the foreground window then, so
that condition is only as good as Wine's knowledge. Not run in the game yet, nor with one monitor. The monitor and
size for a launch are still Quiver's to set (its DISPLAY-PROFILES.md).

An older stand-in changed the main monitor's mode itself, which Origins doesn't do. Its pictures sat unscaled at 0,0, or up
to 8,60 pixels off with the right main monitor. `game4` shows the first for a moment only, and the second not at all.

`window_fault()` compares, at least every 0.25 s and at once when the compositor says something new:

- which monitor from the left Wine has the window on, and which one the compositor shows it on; then their sizes. With two
  monitors of one size only the order differs. That is no fault if the picture has the monitor's own size and fills it: it
  is whole in the stand-in. An enlarged one stays flat, because Wine can choose the wrong size there: right with `game4`,
  too small with the older stand-in.
- the window's surface with the monitor. A game that covers its monitor has to fill the shown one; a smaller window is fine,
  as the compositor splits the window and not the monitor, unless more than a tenth of it is outside.
- the window's shape with the picture's, and the game's size with the monitor's shape: bars at the sides move the middle.

With the mod in `game4` 3D stays off in the first row of the table. In the second it stays off for as long as the window is off the
monitors or laid out for the other one, comes on 1.3 to 2.0 s after the focus, and stays on to the end of the run (20 s).

With `force_zero_scaling` X offers the scaled monitor's real 3840x2160 at 165 Hz; the other monitor's list doesn't have it.

If Quiver stays open across a compositor restart, a new game can inherit the retired
`HYPRLAND_INSTANCE_SIGNATURE`. Pharos first tries that instance. If the connection fails,
it checks the instance locks in `$XDG_RUNTIME_DIR/hypr` for the game's `WAYLAND_DISPLAY`
and connects there before choosing a swapchain. A successful fallback writes
`hyprland: recovered compositor` in `pharos.log`. In Odyssey, if a previous launch already selected
the frame-generation back buffer, a fresh game launch is required to switch to stereo.

**Frame Generation.** In Origins, DLSS Frame Generation runs in 3D and `mode` can change during play
in both directions (FRAME_GENERATION.md, "Side-by-side 3D in Origins"). In Odyssey an explicit
`[stereo] mode=sbs`, or auto mode that detects a stereo output at swapchain creation, still disables
frame generation for the session.

### The display Quiver started the game for

With "Play on", Quiver names the display in the game's environment (its design/DISPLAY-PROFILES.md, "The contract with
the mod"). `core/launch_display.h` reads it once; Origins and Odyssey use it, Valhalla and Mirage only log it:

| Variable | Used for |
|---|---|
| `QUIVER_DISPLAY_STEREO` | `hsbs`: `mode = auto` is 3D, half side by side, with the window tag; also on an `"sr"` monitor. `mono`: `auto` stays 2D, whatever the monitor. `sbs`: a stream, below |
| `QUIVER_DISPLAY_MODE` | `2d` or `3d`/`xr` stand for `mono` and `hsbs` where `_STEREO` is missing |
| `QUIVER_DISPLAY_SIZE`, `_HZ` | the monitor, until HypXRland has said where the window is; a game of another size is logged and drawn at its own |
| `QUIVER_DISPLAY_EYE`, `_TRACKING` | the log line `display: Quiver started this for …` |

- `mode = sbs` and `off` win over all of them, and so does a variable the person set: Quiver leaves those alone.
- `hsbs` doesn't make the window right. Where it really is, HypXRland says, and the rules above hold: the picture is
  flat on another monitor.
- Unset, everything is as before: *Automatic* in Quiver, an older Quiver, or none. `auto` is then flat on `"sr"`.

**What Quiver is told while the picture is flat** (`quiver_set_stereo_layout_reason`, SDK 3.7; the layout is `mono`):

| Code | When | Quiver |
|---|---|---|
| `wrong-monitor` | the game thinks it's on another monitor; the window is on a display without 3D | a notice |
| `not-filling` | part of the window is outside, it doesn't fill the display, or its shape or the game's is off | a notice |
| `not-split` | HypXRland doesn't split the tagged window | a notice |
| `failed`, `restart` | the pictures for two eyes couldn't be made; Odyssey was started with Frame Generation on | a notice |
| `not-ready` | starting, logos, changing over | nothing |
| `off` | 3D was switched off during the game, or the launch was for 3D and `mode = off` | nothing |

Quiver shows a notice at once, and a game's window goes through wrong sizes while it starts, so a reason with a notice
is told only after it has lasted five seconds; until then it's `not-ready`. No code when `auto` finds a flat display:
nobody asked for 3D there. `wrong-monitor` is told only when the launch was for 3D or XR, or when 3D has been on screen in
this session; otherwise (`mode = sbs` left on, played on a 2D monitor) it's `not-ready`. Up to v43 a switch to `off` during the game left Quiver at `hsbs`. Unity and Syndicate send
`off` and `not-ready` only.

Tested offline on 2026-12-28 in the nested HypXRland described above, with the stand-in for the game:

| Launch | `[stereo] mode` | Seen |
|---|---|---|
| `3d`, `hsbs`, the `"sr"` monitor is X's main one | auto | 3D, 1920x2160 for each eye; also with Odyssey's build |
| the same | off | Flat, `mono (off)` |
| the same | sbs, then off and sbs again during play | 3D, flat with `off` and the tag gone, 3D again |
| the same, the other monitor is X's main one | auto | Flat, `wrong-monitor` 5 s after the first look |
| the same, no window rule for the tag | auto | Flat, `not-split` 5 s after the tag is taken off |
| `2d`, `mono` | auto | Flat, not tagged, no code; also on an `"sbs"` output, and with Odyssey's build |
| `2d`, `mono` | sbs | 3D |
| nothing | auto | Flat on `"sr"`, 3D on `"sbs"`, as before |
| `sbs` (a stream) | auto | As with v43's DLL |

The profile of the trial (`sbs`, `hsbs`, head window and Frame Generation off) from an *Automatic* launch, so without
variables, was run on the AMD GPU of the laptop with v43's DLL and this one: the other monitor is X's main one, the
window opens beside every screen without the focus and is focused and made fullscreen 10 s later, as at 01:18. Both go
to 1920x2160 for each eye 2 to 4 s after the focus and stay there to the end (37 s in the longest run), and Quiver gets
no notice. With Quiver's preload answering for the main monitor and a window that may go fullscreen, both are in 3D 2 to
3 s after the first frame. In one of these runs a capture of the changeover showed the flat picture split for a moment:
the game's first pair comes a few frames after the display splits the window.

**Both games, live in the lab** (2026-12-28, rayblaster, RTX 5090, 3840x2160 at 165 Hz, `tools/lab/marker-look entry-3d entry-2d`). The lab
sets the variables as Quiver does; its compositor is gamescope, which can't say whether it splits a window, so 3D starts at once there.

| Launch | Origins v44 (a9430f98c6ad) | Odyssey, Aegis dev.53 (4a29a2462cbf) |
|---|---|---|
| `3d`, `hsbs` | 3D by itself, 1920x2160 for each eye, Quiver told `hsbs`; `off` gives one flat picture and `mono (off)`; `auto` gives 3D again | the same; Frame Generation, on in the ini, stays out by itself |
| `2d`, `mono` | flat, never in 3D before, `mono`; `sbs` gives 3D, `auto` flat again | flat with Frame Generation on; `sbs` stays flat and tells `mono (restart: …)`; `auto` tells `mono` again |

Not tested: Quiver's own "Play on" with either game, HypXRland with either game (the tag, the split, the notices), and the lens. The variables and
the five seconds: `tools/interop-test/show_gate_test.cpp`.

### A side-by-side stream: Quiver's display hint

A game streamed from another machine to XREAL glasses runs in the host's headless gamescope, where
there is no Hyprland to ask. Quiver tells the game instead (its design/MOD-CONFIG.md, "The display
hint", and design/REMOTE.md §16): a launch into a side-by-side stream gets
`QUIVER_DISPLAY_STEREO=sbs`, its display is both eyes (3840x1080 for 1920x1080 eyes), and Quiver sets
ACO.ini's size keys to one eye. Pharos reads the variable once (`display_hint_sbs`,
`core/hyprland.cpp`). `hsbs` and `mono` are launches on this desktop (above); a value it doesn't know is logged and
ignored.
With `sbs`:

- `mode = auto` counts the display as stereo: the swapchain-creation check, the per-present check and
  the startup splash answer stereo without asking Hyprland. `mode = off` stays off; `sbs` is
  unchanged. (Until v38 this also turned Frame Generation off for the session.)
- `output = auto` is full side by side (a 2x-wide swapchain, each eye 1:1). The stream's window is
  the display's width, so DXVK's buffer is the whole 3840x1080 and nothing is scaled. On the desktop
  `auto` stays `hsbs`. An explicit `hsbs` or `sbs` is kept.
- No Hyprland window tag (the stream client tags its own window). Sight is still told
  `quiver_set_stereo_layout("sbs")`, so it draws in each eye.
- The game's window is one eye wide to the game (`core/display.cpp`, `g_eye_split`). gamescope forces
  the window to the display's 3840x1080, and Origins follows its window. Without this it changed the
  display mode to 2560x1080, 1920x1080 and 3840x1080, created a probe D3D11 device, and called
  ResizeBuffers 3840x1080. That would give a 7680-wide swapchain with 3840x1080 per eye. With the hint,
  while the window covers the whole display, the game's own `GetClientRect`/`GetWindowRect` of its
  window and its `WM_SIZE` report half the width. Its display mode changes are answered as successful
  without changing the mode. Wine's, DXVK's and Pharos's own queries see the real size. The window is
  watched from swapchain creation, since the game's resize comes before its first Present.
- `pharos.log`: `stereo: display hint QUIVER_DISPLAY_STEREO=sbs (a side-by-side stream): mode auto =
  stereo …, output auto = sbs …`, then `stereo: mode=auto, display at swapchain creation: stereo
  (hint QUIVER_DISPLAY_STEREO=sbs)` and `display: side-by-side stream: …`.

**The black-scene risk** (REMOTE.md §10: a probe device made after an outside resize took DLSS) no
longer applies here. Since v24 Pharos binds its upscaler and stereo to the first presenting engine
device (`renderer: bound presenting device`), not to the newest one. The probe device in the hint-less
run above (r66) stayed unbound. With the hint the game is never resized from outside, so it made
no device after its swapchain (r73, r74).

Verified live in the lab, `origins` instance (GE-Proton11-12, gamescope headless with
`display=3840x1080@60+fs` as in a stream, ACO.ini 1920x1080, `env.QUIVER_DISPLAY_STEREO=sbs`,
`stereo.mode=auto stereo.output=auto`):
- **Hint-less baseline** (r66, `mode=sbs output=sbs`, what Quiver's session values give an older
  Pharos): the resize chain above, `game sees 3840x1080`.
- **With the hint** (r73, r74): `ResizeBuffers 1920x1080`, `full side-by-side swapchain`, DXVK
  `Buffer size: 3840x1080`, `Frame Generation off for this session (stereo)` (v38 and older), no `hyprland:` line,
  `quiver SDK: stereo layout sbs`. Screenshots show two 1920-wide eyes side by side at the title and
  in Discovery Tour, with DLSS on.
- **With the hint, in the world** (r74): Discovery Tour at Giza, DLSS 1114x626 -> 1920x1080 per
  eye, 300/300 frames replayed, 30 fps at the lab cap, the scene lit in both eyes. `tools/lab/dt`
  can't read a side-by-side screen. Its screen check worked on the left eye's crop, with the click
  at half its x.
- **Without the variable** (r75, same display and ini): no hint or `side-by-side` line.
  `mode=auto` reports `unknown` (no Hyprland), the swapchain isn't widened, and nothing blocks FG.
  Sight is told `mono`. The game follows its window to 3840x1080 as before.
- Two attempts, kept as notes. Showing the game a 1920-wide *monitor* as well (the `portrait=full`
  hooks) made it put its window at 1920x1080. DXVK's surface then stayed 1920 wide even with the
  window held at 3840, so both eyes were squeezed into the left half (r67-r72). The first hint build,
  without the one-eye window, hung once before its first Present (r65), and didn't recur.
- A real stream to glasses: the person played Origins v40 in 3D this way on 2026-12-27, with the Deck as the
  client. The log shows the hint, `full side by side` and 1920x1080 per eye. Repeated pictures were seen with
  frame generation ([FRAME_GENERATION.md](FRAME_GENERATION.md)). Not measured: the picture itself. The ports
  declare the hint too (`dist/options/catalogue.toml`). Aegis shares this code. Bifrost (D3D12) reads it for
  mode, output and the tag, but it has no one-eye window. Neither port is checked in a stream.

## Performance (measured, t1, Discovery Tour courtyard, GPU to itself)

| render → output | mono | stereo | GPU busy (stereo) |
|---|---|---|---|
| 1484x928 → 2560x1600 | 97 fps | 50.6 fps (twins on) | ~60% |
| 960x600 → 2560x1600 (≈ DLSS Performance) | 100 fps | 60 fps | 82% |

**The replay's CPU cost is small:** ~1 ms on the render thread, ~0.7k replayed calls. The second
eye's cost is GPU work plus DXVK's CS thread executing the lists again. At 1080p output, DLSS costs
about half of the 2560x1600 numbers per eye, so 1080p60 at DLSS Performance holds where mono runs
~100 fps. In dense crowds (CPU-bound mono ~55 fps) it won't.

### Odyssey (Aegis): stereo at a fifth of mono, and why

The user's RTX 5070 Laptop ran Odyssey's built-in benchmark (High, 1920x1080, 58% render scale,
hsbs) at 26 fps average in stereo against 133 fps in mono, with the GPU 23–39% busy at half
clocks. Reproduced on rayblaster (RTX 5090, 1280x720, 66.7% render scale, real clock, no fps cap),
same session, stereo toggled live: benchmark 35 fps stereo (game CPU 32 ms, GPU 23 ms) against
193 fps mono (5 ms, 5 ms). Three causes, found with live A/B toggles and a temporary per-hook TSC
profiler (thread time summed per frame, not kept in the tree):

1. **The stereo cursor's check at every indirect draw (CPU, the largest).** With `cursor=depth`,
   `cursor_prepare` ran at all ~18,000 `DrawIndexedInstancedIndirect` calls per frame, on every
   recording thread. Each read the bound VS and PS and looked up two shader hashes under the
   registry's shared lock: ~3 µs a lookup with eight threads contending, **91 ms of thread time per
   frame**. Live in the world: 37 fps with `cursor=depth`, 70 fps with `cursor=game`. Now the hook
   asks only when the bound pixel shader is classed `UiSprite` (the cursor's) or `UiMenu` (Odyssey's
   menu background, the flat-menu test), and `shader_hash` is a lock-free table: 0.02 ms per frame.
2. **Immediate-context camera uploads split the GPU work (GPU).** Each redirected `PassParams` /
   `InstanceParams` bind on the immediate context was an `UpdateSubresource` into the pool: ~800
   binds per eye per frame in Odyssey, ~2,500 transfers a frame counting the replay's (Origins'
   immediate context does far less), each between draws, so DXVK ends the render pass and adds a
   barrier. Stereo with the replay skipped entirely (`[stereo] skip=draw,dispatch,copy,clear,
   upload,execute`) was still GPU-bound at 69 fps against 112 fps mono. These binds now go to one dynamic buffer per binding point, written with
   `Map(WRITE_DISCARD)` (renamed by DXVK, no GPU copy): the same skip test became CPU-bound at 86 fps,
   and full stereo went from 37 to 53 fps with mono at 112–115 (same session conditions).
   Command lists keep the pool (~80 uploads a frame, between lists).
3. **Recorded uploads held the recorder's lock while copying (CPU).** `rec_unmap` copied each
   mapped upload into the real mapping, a mirror and a fresh heap block under the lock the render
   thread takes for every recorded call; Odyssey uploads two 3–4 MB buffers a frame. The copies now
   run outside the lock, discards no longer refresh the mirror (it's refreshed lazily before a
   `NO_OVERWRITE` map), the changed range of a `NO_OVERWRITE` upload is found a block at a time, and
   large blocks are reused: 4.5 → 1.2 ms of thread time per frame. Learning frames (temporal state)
   also read the bound views before taking their lock (they cost 100–170 ms each in the benchmark).

Zero separation after the changes: L/R difference 0.21/255 in Odyssey, 0.31/255 in Origins (Giza,
Discovery Tour), the same noise level as before.

**Measured after** (rayblaster, Kassandra standing on the cliff path of the user's story save,
1280x720, uncapped, real clock; another Odyssey lab instance shared the GPU for most of the session,
so pairs were taken back to back and mono varies with its load):

| build | GPU | mono | stereo | stereo / mono |
|---|---|---|---|---|
| before | shared | 135–144 fps | 35.5–36.6 fps (CPU-bound, Reflex sleep 0.3 ms) | 0.25 |
| after | shared | 110–122 fps | 51–57 fps (GPU-bound, Reflex sleep 4.5–6.4 ms) | 0.46 |
| after | to itself | 183–187 fps (Reflex sleep 0.2–0.3 ms) | 82–83 fps (Reflex sleep 0.2 ms) | 0.45 |

`cursor=game` and `cursor=depth` now run at the same rate (81.7 and 82.4 fps). With the GPU to itself both modes are CPU-bound at this resolution on the 5090; on the laptop GPU
(mono GPU 8 ms a frame) stereo should land near half of mono, GPU-bound. Not yet re-measured on
the laptop or with the benchmark.

`perf: reflex sleep` in the log tells the two limits apart: near 0 ms the frame is CPU-bound, several
ms means the GPU is the limit. The remaining stereo cost on the CPU is the replay (~2.9 ms for ~5,000
calls) and the camera redirection on the recording threads (~5 ms of thread time spread over them).

**"PassParams main 0" in Odyssey's log** appears only on the benchmark's results screen, where the
game caps itself at 10 fps (Reflex sleep ~83 ms in mono too) and the scene behind the panel isn't a
main view. During the benchmark itself ~570 main-view `PassParams` and ~5,000 `InstanceParams` binds
are redirected per frame (the user's log, 23:05).

## Predator Bow and tracked markers

`stereo.aim_eye` selects the eye that looks down the Predator Bow sight. The selected eye takes
the native first-person camera position. The other eye moves by the full eye separation.
`left` is the default. `right` mirrors the arrangement and `center` keeps the native sight line
between the eyes. The activation check uses both the narrow perspective and the camera's proximity
to the player's head. In the Alexandria story save the vertical projection scale changed from
2.40 to 6.19. At two headings the sight camera was 0.18 m to Bayek's right and 1.85 m above the
player origin. This measures the camera rig. The model's eye dominance cannot be inferred from it.
Lab run r29 showed the dot inside the selected aperture for each setting at 32.5 mm separation
and 4 m convergence.

Pharos samples the centre depth while the Predator Bow HUD draws in the sight eye and projects
that point into the other eye. If the bowstring or another surface blocks the target there, only
the sight eye sees the dot. The left eye renders first. For right-eye aim the left view uses the
previous right-eye sample and checks its projection against the current scene within two render
pixels. The first frame of right-eye aim uses a single dot until that depth is available.
The bow and Senu reticles
sample the centre ray independently of tagged world icons. The ordinary bow draws its
spread marks with two separate 32×16 sprites. Each uses the same ray as the center dot,
preserving the spread the game displays as the bow is drawn.

`stereo.markers` reads the world positions returned by the game's position, entity, custom
marker and dynamic location icon controllers on Origins 1.62. Sprite positions are compressed
by the UI. At the Sphinx a 53 m tour label had a native billboard depth of 9.27 m. The marker
shader associates the sprite with a projected world target and limits its depth to the first
visible obstruction. It places an obstructed marker just in front of that surface. A marker
for a target off the screen stays on the HUD plane (below). An unrecognised target uses the visible surface.
Transparent objects without depth writes cannot be identified from this buffer.
If the controllers report more than the shader's 192 positions, each marker pass keeps the
nearest 192 (established in code; the Odyssey port exceeded the limit in Athens, see PORTS.md). The centered
compass distance uses the native HUD plane. At 1280×720 in Alexandria, its left-to-right
displacement matched the compass icon and city name at −4 packed pixels.

With the head window (`[head]`), the scene is drawn from beside the game's camera, but the game
still lays its icons out on a plane about 2.3 m from its own camera (inferred live from how far they
slid) and aims from there. `src/head/camera.cpp` publishes each frame's offset and frustum
(`stereo_note_head_view`); a UI pass finds its frame by the camera position in its PassParams. The
marker shader then takes an icon back to the game's view, matches its target there and moves it by
the way that target moved between the two views. Labels follow their icon. The crosshair, its spread
marks and icons without a known target march along the game's own line of sight through the drawn
depth to the first surface it meets. If something hides that point from the moved camera, the scene
last seen beside the obstacle stands in. The flat HUD lies on the glass (next paragraph). `tools/interop-test/head_markers_test.sh` checks the shader against exact projections
(offline: icons within 0.001 NDC, the crosshair within 0.006).

**Origins' flat HUD lies on the glass** (built on 30 December 2026; *live* the same day: the same place in both eyes within 0.1 pixel, and 6 pixels from v45's in each eye). The game draws it with a camera of its own at the origin and
everything on a plane 2.5 m ahead. Through v45 that camera got the eyes' offsets like the scene's, so the HUD stood in front of the glass: with
32.5 mm and 4 m by 6 of 1920 pixels in each eye. With the head window the offsets are larger and follow the viewer: 128 mm and 5.05 m, from a
player's log, give 34 pixels (computed), and the level badge at the right edge was partly outside the left eye's picture (reported). Now that camera
is the same for both eyes, except with `convergence=0`: parallel eyes put the whole scene in front of the display, where a HUD on it would look farthest away. The crosshair still takes the scene's depth by itself. Odyssey's HUD camera was always left alone.

A quarter-resolution history holds newly visible foreground depth for 120 ms and eases back
as an obstruction clears. Stereo replay uses the same history for both eyes. The icon batch
records its resolved depths during rasterization. Senu's name and distance labels reuse their
icon's depth.

The number in an enemy's level badge reuses the badge's depth. The badge is two plain 128×128 layers
drawn just before the number (captures r36 and r38). Through v38 Pharos also asked for a particular
texture in the slot after the badge's own, but the plain shader never samples that slot (read in its
disassembly), so it holds whatever the previous UI draw left: under plain draws in captures r36 to r42,
five kinds of texture or none. With another leftover the badge moved and its number stayed on the game's
icon plane. Live on v38 (lab instance pharos-head, run r37; full side by side, 32.5 mm, 4 m) the number
sat on the badge's edge, inwards in both eyes, while sneaking and in open combat. In the combat capture
the slot held a 64×64 BC3 texture, already bound for the screen-edge arrow drawn before the badge. It was
empty in combat with markers off (pharos-head r33) and above an unaware guard with the fix (pharos-head
r38). In a
player's side-by-side screenshot of v35 (32.5 mm, 4 m) the number sat 9.5 px of 1920 off centre in each
eye, in opposite directions: about 2.6 m away, in a badge at about 6.5 m (computed from the measured
positions, assuming the projection scale 1.35 the offline test uses). The badge is now recognised by its own texture alone.
`tools/interop-test/head_markers_test.sh` checks this rule against those leftovers, and that badge and
number stay within 0.0005 NDC of each other in both eyes, with enemies at 3 to 80 m, behind a wall, and
with the head window (offline: 707 checks in all). Live with the fix (pharos-head r38, same scene and settings,
read from screenshots): the number is centred in both eyes above unaware guards, in open combat while
standing and moving, for a guard behind a wall, and from Senu at 69 and 80 m. In combat the badge, number
and health bar line up, also with a door edge behind part of the bar. Only one-digit levels were seen in
the world; two digits are checked offline.

The rest of an enemy's group takes the badge's depth too: the health bar, the icon in the badge, and a
prompt's key plate and its text ("Assassinate"). Through v39 each part took its own, and text one per
letter. In a dump of the draws in combat (lab instance pharos-head, r43) the badge got 11.5 m and its
health bar 17.4 m; letters spread where the text crossed a depth edge (live, v38, r37). The game draws one
enemy after another, each badge followed by its own number and icon (live dump with two guards in view,
r44), and the bar and prompt come after the badge (capture r38, r43). So the owner is the last badge drawn before
a part, and only if the part lies close to it on screen (0.07 by 0.1 NDC) at the same distance on the
game's icon plane. Another icon keeps its own depth, and a neighbour's badge can't be taken before it is
drawn. Text takes the depth of the icon drawn before it, if that lies to its left on the same line. That
also covers prompts without a badge, which have a key plate. A marker's distance stands 0.05 to 0.08 below its icon, so
it was left out: over a bush its "64 m" read "6 4m" in one eye (live, pharos-hang r21, the head window on). Now an icon
right above leads the text too: "64 m" stays whole and under its icon in both eyes over bushes, posts and Bayek's head (live,
pharos-hang r23, and r25 with the head window on). World text without an icon took a depth per letter through v45.

**A text in the world decides once for the whole word** (built on 30 December 2026; *live* the same day with one quest marker: the distance stays beside it). A player with the head window saw a distance fall apart and drift
away from its marker. Every recorded distance of a marker *set on the map* is drawn after its icon and lies within the limits above, also from where that
player sat (computed); a *quest's* marker is in no recording with its distance, so its order isn't known. Now each such draw is issued twice: first the
letters' places go into a buffer and nothing is drawn, then every letter reads the box around the word. The word takes the icon drawn before it, if that is
to its left or right above; else the tracked target its icon would find; else it lies on the glass where the game put it. `head_markers_test.sh`
holds text and icon together in both orders, with and without the head window, over a depth edge (2136 checks in all).

An icon is two triangles and 62 empty ones at its corner (live dump, r43). They draw nothing, but used to
record the depth behind the corner, which a label could pick up. Origins' marker shader now drops them.

`tools/interop-test/head_markers_test.sh` runs a whole group through the shader (offline, 1142 checks in
all): it moves as one in both eyes, also in the head window, with depth edges through the lettering and
beside the badge; two enemies side by side keep their own depths; an unrelated icon moves as it does alone.
Live with the fix (pharos-head r45, read from side-by-side screenshots): badge, number, bar, key plate and
"Assassinate" line up in both eyes in three views with depth edges behind the text, and badge, number and
bar in open combat with a pillar's edge behind them.

**Known: a prompt near the edge of the screen.** Close to an enemy at the bottom left, "Assassinate" and its key plate stood together,
but about 5 pixels of 1920 off their shield between the eyes (r26). The game puts the prompt 6 % nearer than the badge there, and a
part only takes the badge's depth within 2 %. Nearer the middle of the screen the two line up.

Prompts without a badge use the same rule: "Interact" over a ferryman stayed whole in both eyes with the
sky and a head behind its letters (live, pharos-head r54).

**The "!" of an alerted enemy** takes the badge's depth too. On v42 in 3D a player saw the red "!" beside its shield instead of
in it. Two guards alerted by an arrow (live, pharos-hang r20, `uidump`) show why: an alerted enemy's group is badge, number,
icon, and then the "!", a second text of the number's shader, which flashes white, then red, in turn with the rest. A label
was moved only straight after a badge, so the icon between them left the "!" on the game's icon plane, right of the shield's
middle in the left eye and left of it in the right. Now a text of that shader (f4b81a7a) takes the depth of the last badge drawn,
as the bar and the icon do; without one it stays. Names and distances (6d0fb2ea) keep the old rule. The offline test has two
alerted enemies close together; the old rule fails it. Live with the fix (r26, three alerts at the same post, 3840×2160): all 72
texts after an icon were moved, and in the enlarged pictures the "!" stands in the middle of its shield in both eyes, for a guard
beside the player and for farther ones. Only its white flashes were in view, not the red ones. **Odyssey: not seen.**
Two walks through Athens on 2026-12-28 (below, r2 and r4) met nobody that showed a "!", even after murders in the street. Its label shaders are others, so this change doesn't touch it.

**Odyssey's enemy label doesn't stay together** (live, Aegis dev.53, lab instance aegis-entry r2 on rayblaster, 1920x2160 per eye,
32.5 mm, 4 m; 104 recorded frames of one level 52 enemy in a fight on the Akropolis, with `tools/lab/marker-look`). The shield, the
number and the health bar follow three rules:

- The shield is two 128x128 layers of the shader that also draws the bow's dot, and the mod takes it for the dot. So it moves only within
  0.12 NDC of the screen's middle, to the depth in the middle of the screen, and stays on the game's icon plane elsewhere.
- The number (d0a1f529) was never moved. Outside the middle it stands right in its shield (94 frames; 77 of the 104 could be measured,
  within 1 pixel). In the 10 frames with the shield near the middle it is about 10 pixels of 1920 off centre,
  right in the left eye and left in the right (5 frames measured).
- The health bar (8040438b) always takes a depth of its own. Against its shield it is on average 11 pixels of 1920 to the left in the left
  eye and 10 to the right in the right one (measured in 77 frames).

**Odyssey's flat texts can lose letters sideways.** In the same run the map read "GAMEP LAY ICONS", "Leader ship" and "15000" with a zero out of
line, and the death screen "D esynchronized", with the letters moved the opposite way in the right eye. A label on the flat HUD moves where it
lines up with a tracked target, and each letter asks for itself (mode 5 of the marker shader; read in the code), so letters near a
target's place on the screen leave their word. Both rules date from November (6a93f37, e241dc3), so dev.53 didn't bring them.

**Aegis dev.54 gives each label and each word one depth** (measured in the game, below; an alerted enemy's "!" is still unseen). Odyssey draws an enemy's
health bar first, then the shield, then the number, and a marker's distance before its icon: the other way round from Origins. So the first
part of a group finds its depth, and each later part takes it from the part before (`OdysseyGroup`, marker_label.h; `CHAIN` in the shader).
It does so only when the two are at the same distance on the game's icon plane, within 0.5 %, and close together on the screen.

- In the world the shield is no longer taken for the bow's dot. The dot and its spread bars are on the flat HUD camera, so nothing in the
  world can be the sight. Level shields on the map stay with their numbers.
- A text decides once, by the origin of the whole text. In the world it follows the part before it, or the tracked target it stands under,
  or stays on the game's plane, as damage numbers do.
- On the flat HUD only the two sprite shaders of tracked things and pointers can move, and a text only with such an icon drawn right before it.
  Art of the shield's shader there (health, abilities, quests, menus) now always stays flat.
- An icon or "!" drawn after a shield follows the shield, as in Origins. That is a guess at Odyssey's draws: no recording has a "!".

`tools/interop-test/odyssey_markers_test.sh DXVK_DIR [FRAMES]` runs the real shader and the group rules on made-up labels across depth edges, and
on the triangles recorded in r2, with made-up depth and targets. On lavapipe and on an AMD GPU none of 21487 checks failed: parts of a group stay
within 0.02 of 1920 pixels of each other in all 104 frames with the enemy. A stand-in for the old rule, each part by itself and the number
left alone, tears all of them. The recording doesn't say where a text's origin lies in it, so the test tries left, middle and right; `uidump`
now writes it. Origins' nine marker shaders compile to the same bytes as before.

**The map with dev.54** (live, build 77fc42804ce1, aegis-entry r3 on rayblaster, 3840x2160, 2 frames, measured in both eyes). All 23 measured texts of
the flat HUD are whole and stand at the same place in both eyes; with dev.53 three of the same 23 were torn, with letters 19 of 1920 pixels off
("GAMEP LAY ICONS", "150000"). On the map itself the ground, 8 level numbers, 4 shields, 45 parts of place names and 39 icons are all
19 pixels apart between the eyes, so none has a depth of its own. The start ended there through an error of the lab script. The enemy, the "!"
and a marker's distance came with the next start.

**The labels with dev.54** (live, Aegis 0.1.0-dev.54, 1e09fa906ba0, aegis-entry r4 on rayblaster, 3840x2160, 1920 wide per eye, 32.5 mm, 4 m,
2026-12-28; 405 recorded frames, positions compared between the two eyes in the pictures). "Apart" is how far a part's shift between the eyes
differs from its neighbour's, in pixels of 1920:

| Parts | Measured | Apart, median | Apart, most |
|---|---|---|---|
| Enemy: shield and number | 60 of 60 frames | 0.0 | 0.1 |
| Enemy: shield and the bar's frame | 60 of 60 frames | 0.1 | 1.2 (one frame) |
| Enemy: shield and the bar's red end | 56 of 60 frames | 0.1 | 2.7 (above 0.6 in 3 frames) |
| Quest marker in the world: icon and distance | 325 | 0.0 | 0.1 |

- With dev.53 the bar stood 10 to 11 pixels off its shield in each eye, that is about 21 apart, and the number about 10 off in the middle.
- The labels were those of two level 52 citizens, never far from the middle of the screen (0.08 NDC at most). The shield itself is 18 to 19 pixels apart
  between the eyes, the quest marker 11 to 26. In 4 more frames a letter's panel covered the distance, and 3 others couldn't be measured.
- No word in the world was torn: in 178 texts looked at, all letters agree within 1.5 pixels.
- The pointer to a target off the screen (arrow, icon and distance) stays flat: 338 icons and 343 distances, at most 0.1 pixels between the eyes. The
  arrow is thin and lets the background through; it could be measured in 284, and two of those show the background.
- The flat HUD's words are whole. The few the measurement flagged are compass texts that were faded out and the world behind them.
- The parts of the bow's sight agree within 1.2 pixels in 205 frames.
- A damage number ("28768", 4 frames) is whole. Whether it stands exactly at its target's depth wasn't measured.
- Every rich text now has an `origin` in the dump. It is the bottom, middle or top of the text at its left, middle or right end, and for some HUD texts outside them.

Not seen: an alerted enemy's "!", a soldier's label, and a label at the side of the screen or across a depth edge.

**dev.54 still has gaps in an enemy's label, and its health bar can tear from the shield at a depth edge. dev.55 closes two of them** (found by replaying r4's
triangles in `odyssey_markers_test`, 2026-12-28), but not the most common one: next paragraph. In r4 the parts mostly agreed because each found the same depth, not because each followed the one before:

- The red end of the bar, there after a hit, is a sprite of its own (atlas 16x16 BC1, mask 128x16 BC4) that dev.54 doesn't know as part of the bar. It
  finds its own depth, and the bar's frame and the shield after it start again with theirs. At a depth edge they can stand 11.7 pixels of 1920 apart.
- Parts count as close together within a distance that shrinks with the label's own distance on the icon plane (w). But the game keeps labels at one size on the
  screen from about w 2 on: bar and shield are 0.063 apart at w 2.1 (r2) and at 3.8 (r4), where dev.54 allows 0.053. So past w 3.2 the shield doesn't follow the bar.

With dev.54's rules 264 of the replay's 52435 checks failed and with both changes none, but that replay left out the sprites without a size, and so missed the next fault.

**The labels with dev.55** (live, 7e24f00eac52, aegis-entry r5 on rayblaster, 3840x2160, 2026-12-28: soldiers and a captain, level 48, at the Port of Nisaia;
1190 recorded frames, measured in the pictures of both eyes, pixels of 1920). The bar's red end stands at most 0.3 from its shield (14 measured), a marker's or
pointer's distance at most 0.5 from its icon (868), a suspicious soldier's sign at most 0.1 from its text (254), the number 0.0 in the median from its shield (6 of
1038 over 1.5). But the health bar was more than 1.5 pixels, at most 10.8, off its shield or flame in 65 of 358 labels. Four causes, found in the draws of those frames:

- A piece of the bar without a width (the lost or the full part) is a sprite of empty triangles. The shader dropped it and recorded nothing, so the next piece found no
  leader and looked for its own depth. Every measured bar had such a piece. dev.54 does the same (replay).
- A captain's name is drawn between bar and shield, and a shield followed only a bar.
- A burning soldier has a flame in five layers instead of the shield, and it didn't follow the bar.
- A sign above the shield is 0.103 above the number, and the limit was 0.1.

**dev.56 closes these** (seen in the game: next paragraphs): an empty sprite hands on the record of the part before it, a shield follows a captain's name, a flame the bar, and the limit is
0.13. The replay now keeps the empty draws and uses each text's recorded origin where there is one (r4, r5). Labels torn, with made-up depth edges through them, so far more
often than in the game (six looks at each frame, lavapipe; the last row on AMD for r5 too):

| Rules | r4 | r5 |
|---|---|---|
| dev.54 | 129 of 360 | 297 of 2808 |
| dev.55 | 119 of 360 | 297 of 2808 |
| dev.56 | 0 of 360 | 12 of 2808 |

r2 has none of 624 with dev.56. A traced one of r5's 12 is a single frame of a fast turn in which the game draws the bar and the name over it with different cameras
(w 1.807 and 1.841). Not seen in r5: a red "!", and enemies past w 2.8, so the far labels are still checked only without the game.

**The labels with dev.56** (live, 3ce39bb40d2b, aegis-entry r6 on rayblaster, 3840x2160, 2026-12-28: two fights at the Port of Nisaia from the lab save
`odyssey-fort-nisaia`, up to four soldiers at once, some burning; 1298 recorded frames, no driver error, measured as with dev.55). The health bar stands 0.1 pixels of
1920 in the median and 0.4 at the 95th percentile from its shield (1336 measured), the number 0.0 and 0.2 (716). Four measured bars were over 1.5; in the pictures of these
frames every label is whole, and the script had compared two enemies' overlapping labels. Two things didn't move with the enemy, in this and every earlier version:

- The white countdown ring around a burning soldier's flame, about 22 pixels off it (39 frames).
- The yellow dot on the enemy the player fights, about 8 pixels off the body under it (one frame measured, visible in four looked at).

Both are drawn with the game's shader for shapes (vertex shader 071ebcc4), which also draws HUD panels and menus and which the mod left alone.

**dev.57 moves both** (both seen in the game: next paragraph): told by their art, the ring takes the depth of its flame and the dot that of the surface under it; other shapes stay with the game.
It also takes a sprite's centre from its diagonal, so the first piece of a label stays whole when the camera tilts in a killing blow. In the replay of r6, with made-up
depth edges, none of 234 rings and 1782 dots is off, and none of 2874 labels and 70170 texts is torn; r2 and r4 have no torn label and r5 6 of 2808 (lavapipe). The replay
now tells two enemies who stand close together apart by the order of the draws; before, it counted them as one torn label.

**dev.57 in the game** (live, 620ed4f60c86, aegis-entry r7 on rayblaster, RTX 5090, 3840x2160, 2026-12-29, from `odyssey-fort-nisaia`: about 9 minutes in the
world, several fights, two deaths and reloads, no driver error). Measured in the pictures of both eyes, px of 1920:

| | Measured | Median | 95 % | Over 1.5 |
|---|---|---|---|---|
| Yellow dot against the surface around it | 257 | 0.1 | 0.7 | 5, each with flames, a damage number or a second surface beside the dot |
| Whole health bar against its shield | 264 | 0.1 | 0.5 | 6: five under the HUD's "Alt" prompt or a damage number; 0125 looks whole |
| Level number against its shield | 671 | 0.0 | 0.2 | 6 values in 3 frames, all at the HUD's prompt |

The bar's pieces one by one, away from that prompt, are at 0.4 at the 95th percentile. The same script gives r6 2.5, because the two close enemies are in it.
**The white countdown ring** came in a second start the same day (r8, 3.5 minutes in the world, no driver error), once the flame ability (key 2) set a soldier burning.
It was in 11 recorded frames; in the 10 that could be measured it stood on its flame within 0.2 px of 1920 (median 0.0; about 22 in dev.56). Only frame 0089 of these
pictures is left, the rest was deleted by mistake after measuring. The red ring that flashes while the fire builds up is another draw, which the mod already
moved: it stood on its flame within 0.1 px in the two frames of r7 measured. A captain's shield, crown and
number are whole in both eyes in the three frames looked at. The alerted "!" was not seen.
![The yellow dot on an enemy, left and right eye](img/aegis-dev57-dot.jpg)
![The white ring around the flame, left and right eye](img/aegis-dev57-ring.jpg)

`marker-look` didn't know the roles of ring and dot and lost the draw lists of 328 such frames; it keeps them now.

**Odyssey lays its texts out in x and z.** No text of r3 had an `origin`: the shader looked for it in x and y, as in Origins, where Odyssey's letters
have no area, and then each letter decided for itself again (r3; the vertex shaders 09703824 and d0a1f529 scale the atlas by the local x and z).
On the flat HUD that doesn't show, in the world it can tear a distance. The build after r3 takes the letter's own plane, whichever it is; the offline
test now has the texts in x and z, and the build of r3 fails 922 of its checks. In r4 every text had an origin. Whether Origins' names (6d0fb2ea) lie
in x and z too isn't known. If they do, Origins' shader finds no origin either, and a name's letters each decide for themselves. One `uidump 1` answers it, at
the story save right after loading (`tools/lab/marker-look markers` or `alert` write one there anyway): the tracked quest's text at the top left is drawn by that
shader in every recorded frame of six Origins runs (`build/marker-look`, 58 triangles, w 2.5). The dump must say which plane the letters lie in; `origin` alone
no longer tells, as it is found in any plane. For that the build needs the field `plane` (not in Aegis dev.54).

**The black strip at the map's edge is the game's** (measured in recordings; nothing was launched for it). In 3D the map ended 73 of 1920 pixels before the right
edge in the left eye and 54 to 55 in the right one, the same in dev.53 (r2) and dev.54 (r3), with the centre at x 4287. Two things add up:

- The map ends there. Its square reaches to x = 8192, and the game's own centre and zoom show ground past it. Worked out from 15 icons whose world positions
  the dump has, x = 8192 stands 50 to 58 pixels from the edge at the icons' height, a little more at the ground's, which lies lower. Flat pictures of November
  (1280x720, no 3D, aegis-perf r27 and r28, before Aegis steered the map) show the same black strip at the same east edge, 48 and 75 of 1280 pixels wide, that is 72
  and 112 of 1920, depending on where the map was scrolled; flat ones from the west edge have it at the left (43 of 1280, aegis-touch2 r13, with the touch map loaded).
- The 19 pixels between the eyes are the shift that everything on the map has (above). Without 3D the strip would be about 64 wide at this place. That is
  inferred: there is no flat picture with the same centre.

The view was 16:9 (measured: 1.778), so 21:9 has no part in it; how wide the strip gets there wasn't looked at. A mod could hold the centre so that the edge stays off the
screen, as Aegis does for a finger's gestures (`map_touch.cpp`, `clamp_c`), but that would change how the game's map scrolls with a mouse or a controller.

**A marker whose target is off the screen stays on the HUD plane**, as everything on Origins' flat HUD does but the
crosshair. The game draws it there in parts: an arrow, an icon, for a marker set on the map also a frame of two brackets,
and the distance. Through v42 the mod moved some of them. The arrow (vertex shader 8495d24f) and the distance (d8d8858e)
took the depth of the scene behind the arrow, a 64×64 sprite after the arrow that of the scene behind itself, and the
rest stayed. A player saw the brackets in another place relative to the marker in each eye. Their screenshot (v42, one
eye, 32.5 mm, 4 m) has the brackets beside the icon instead of around it. The old rule with such parts moves arrow,
brackets and distance by 19 and 21 of 3840 pixels in the two eyes and the icon by none (offline). A set marker is
drawn as arrow, icon (a 64×64 sprite), distance, brackets (another 64×64 sprite; dump r23 on pharos-hang). Live, 34 looks all
round with the marker off the screen at every edge, over depth edges: no part moved, and all stand together in both eyes
(r23; r21 with the head window on).

The target's depth isn't used, because it isn't sure for any part. In a live dump of a marker 4810 m away (r53) no part
found its target, so arrow and icon took the scene at 8 to 9 m, and the icon jumped between two depths from one eye and
frame to the next. Odyssey's pointers stay flat for the same reason (PORTS.md). When the target comes into view its marker
should jump to the target's depth as a whole, by at most 21 of 3840 pixels in each eye at these settings (computed): icons
in view are drawn with the scene's camera and take the target's depth (same dump). That moment hasn't been watched yet.

This also covers two older faults, from the same two shaders drawing other HUD parts: a completed quest's name took a
depth per letter ("Lost and Found" read "Los tand Found" in the left eye), and the adrenaline bar slid off its frame in
combat (live, r53 and r54).
Live with the fix and Frame Generation on (r57, read from screenshots of both eyes): the quest's name is whole
and centred in a generated and a rendered frame, and the bar sits on its frame. That was v42's rule, under which these
already stayed on the HUD. "Assassinate" with its badge, number and bar lines up in three generated frames, and so
do badge, number and bar in combat. Senu's "Resting" and "Talking" with their distance are whole at 160 m.

`tools/interop-test/head_markers_test.sh` checks (offline, 1180 checks in all) that the parts of both markers in the
screenshot stay where the game put them over a depth edge, in several orders, with two markers drawn mixed, and next to
the compass, a quest's name, the bar and the level badge. Everything else the shader does is unchanged: 6000 random
triangles, half with the head window compiled in, came out the same to the last bit before and after. Not yet seen in the game.

For Aegis nothing changes: no Odyssey capture at hand draws these two shaders, and on Odyssey's flat HUD only what lines up
with a tracked target moves (PORTS.md).

The Discovery Tour photo viewer draws its image at zero disparity, with the title, credit and
body text on a nearer plane. The animated panel on the tour introduction also covers the
viewport edge in each eye. The live landscape behind that panel retains its stereo camera.
Main-menu and Tours controls and their mouse or left-stick cursor share the screen plane.
The map continues to use terrain depth.

## Interrupted right-eye replay

Senu's flight, and moving through a crowd, can leave a mapped resource open across Present while the
game streams scenery. In a v40 session that cost 1458 of 47400 frames (the user's log). Since then
a dynamic buffer mapped by another thread than the presenting one is written in a cached copy, as in
rig capture, and committed at the game's Unmap: nothing is physically mapped at Present, and the
replay sees the contents this frame drew with. A commit that would fall into the second eye's replay
waits for its end. Present waits up to 4 ms for uploads that are just being committed. `pharos.log`
names each kind of map found open once (`stereo: Map open at Present`) and counts them every 300 frames.

Measured in Alexandria (3D, 2x, 90 Hz, `npc_units=8`, the same scripted route on both builds):

| | v40 (r60) | with the cached copy (r58) |
|---|---|---|
| Senu, 2700 frames | 142 held pairs, 4 to 27 per 300 | 0 |
| On foot, 10800 frames | 59 held pairs, 4 mono | 0 |

The map found open was a 10 MB dynamic buffer (bind flags 0x8, shader resource) that another game
thread fills. In r58 and r61 a buffer was kept apart 1055 times; neither Present nor a commit had to
wait once. r61 (the build after the merge with master) held one pair while the save was loading, and
showed one mono frame at startup and one after each of two switches back to 3D. The held pair is a
known gap: the first time the presenting thread itself leaves a buffer open isn't caught, only the
following ones.

**What it costs without Frame Generation** (measured on an RTX 5090, 2026-12-27): 1.4 % at equal crowds,
which is within the noise. Each run was a fresh start of the same save, spot and view, with 3D on, no cap,
VSync off and no other game running; three stretches of 30 s from 4 min after loading, once the crowd had settled.

| | v40 (r62) | cached copy (r63) | v40 again (r64) |
|---|---|---|---|
| fps, each stretch | 70.7, 69.6, 70.2 | 67.9, 69.2, 66.4 | 68.5, 69.5, 68.4 |
| fps, mean | 70.2 | 67.8 | 68.8 |
| frame time, median / p99 (ms) | 13.9 / 27.4 | 14.4 / 27.6 | 14.2 / 27.1 |
| GPU time per frame (ms, from GPU use) | 11.6 | 11.7 | 11.7 |
| CPU time per frame, all threads (ms) | 128 | 132 | 130 |
| extra units / people | 5910 / 1051 | 5790 / 1140 | 5730 / 1124 |

r64 is the fair comparison; r62 had fewer people. The two v40 runs are 2 % apart, so a cost of 1 to 2 % can't be
ruled out. An earlier pair of readings, 72 fps on v40 (r60) and 60 on the merged build (r61), came from
runs of different length with a third more extra units in r61, and did not come back here. By the code
there is no further copy: v40 already passed every recorded map through one, and only the time of the
real Map has moved. While the save loaded, v40 showed 3 held pairs and 36 mono frames in both runs, the
new build one held pair.

For a map that is still open (a texture, say), Pharos skips the unsafe replay. For up to three
consecutive missed presents it displays the last complete stereo pair. A longer interruption shows the
live scene in both halves until replay resumes. The frame statistics record held pairs and mono
fallbacks separately.

## Half width for each eye (design, 30 December 2026; Origins is built and not run)

Half side by side gives each eye half the picture's width and all of its height: 1920x2160 on a 4K display. Every port draws each eye at
the full width by default and squeezes it at the end (Origins' `eye_size=half` halves both sides, `width` is the new one). The person's decision, for all games: on the
Odyssey 3D each eye is 1920x2160 from the start; XREAL glasses, which take full side by side, keep each eye at its full size.

**What it needs.** The picture gets half as wide, the *view* stays 16:9: each pixel then covers twice as much sideways as upwards. DLSS allows
that, if rendered and finished size have the same shape (NVIDIA's DLSS guide, 310.9, on aspect ratios: the projection comes from the
display's shape, not from the render size). Quality is 1280x1440 to 1920x2160. Three ways, for Black Flag Resynced:

| | What changes | Saves | Can go wrong | Work |
|---|---|---|---|---|
| **a. The game draws 1920x2160 with a 16:9 view** | render, DLSS and everything after it: half the pixels | 7 to 10 % of a frame (below) | the game may take its view from the picture: then it sees half as much to the sides. The HUD is laid out for the picture or for the window, unknown which. Passes that take their shape from the pixels (screen-space reflections and shading, bloom, light tiles) stretch sideways by up to two | small if the game keeps window and picture apart, see below. If not: scaling the projection in every block of both eyes, and wider culling. Then I would leave it |
| **b. Only DLSS's output and what follows** | output pixels | less than a | 2560 rendered to 1920 finished: DLSS doesn't make a picture smaller. Only with 1920 or less rendered across, and that breaks the shape rule. The buffers after it are the game's | large, not worth it |
| **c. Only the render width** | rendered pixels | less than a | 1280x1440 to 3840x2160 breaks the shape rule (3 times across, 1.5 times up); full cost after DLSS | like a, for less |

So **a**. Our own part of it is small: with generated frames the game draws into buffers of ours already and the swapchain is ours. The two
halves are then copied side by side, not squeezed, and frame generation works on 1920x2160 per eye as today, so it costs what it costs now.

**Whether the game goes along is one short start away.** Mirage did it by accident (live, r36, FANOUS.md "Full side by side needs the one-eye window"): with 1920x1080 in its ini and
a window 3840 wide it drew 1920 across and took its *view* from the window. That was a fault for full side by side, and is what is wanted here. Whether
Resynced, a later branch of the engine with the same settings (`FullscreenWidth`, `FullscreenHeight`), does the same was open until 31 December 2026. **It doesn't** (live, the game alone on the laptop): it replaces a size that isn't on its list, and at 1440x960 in a window of 1920x1080
its view followed the picture, with black bars at the sides ([BLACK_FLAG_PERFORMANCE_PLAN.md](BLACK_FLAG_PERFORMANCE_PLAN.md), section 6). So way a is parked there. The start as it was planned: the game alone,
display 3840x2160, 1920x2160 in the clone's ini. To read: the size of the swapchain, the size of the DLSS call, whether a round thing is round after stretching, the HUD.

**What it saves in Resynced.** The game's own *Performance* setting is a ceiling: it draws 1344x756 and lets DLSS write 2688x1512, so it has fewer rendered pixels
than half width would have (1.02 against 1.84 million) and as many finished ones (4.06 against 4.15). It brought 50.7 pairs a second to 56.4 (r22, 3840x2160, photo mode, the ship): 2.0 ms of 19.7.
Half width saves 1.4 to 2.0 ms of those (calculated; it depends on how much is rendering and how much is output): **54.6 to 56.4 pairs, 8 to 11 % more**. The HUD and the squeeze
may add a few tenths of a millisecond, not measured. As in Mirage, resolution matters little here: most of the frame is work that doesn't depend on it, done twice. Only the ship was measured.

**What it saves in Origins,** which the person plays on the same monitor. The four sizes measured in r28 fit one straight line: 7.2 ms, plus 1.36 ms for each million rendered pixels, plus 0.08 ms for each million finished ones
(fitted to three, and the fourth, 8.7 ms, comes out as 8.6). Half width at Quality is then 10.1 ms instead of 12.9: **22 % less, about 91 instead of 71 fps** (calculated). `half` at Native costs the same (10.2 ms, measured), with half as many lines.
It takes one change right after the engine's camera builder, which halves the render rect's width while projection and culling stay right, and one pass that needs its shape corrected, the fog's light masks ("Half width in Origins" below).
Then the upscaler's output, the composite and the UI texture as `half` has them, for the width alone. It is built that way.

**One option for all ports.** `stereo.eye_size` is in the shared catalogue; only Origins has it yet. It got two values, and the saved ones keep their meaning:

| value | label | each eye on a 4K display |
|---|---|---|
| `auto` (new) | As the display shows it | half side by side: 1920x2160. Full side by side, a 3D stream, XREAL glasses: full size |
| `width` (new) | Half the width | 1920x2160, only with half side by side |
| `window` | Full | 3840x2160, squeezed at the end, as today |
| `half` | Half | 1920x1080 (Origins only) |

`auto` follows what `stereo.output` has already decided, so it needs no display detection of its own. A port lists the values it can do, and until it can do `width`, its `auto` is `window`.

The default stays `window` in each game until that game's own lab check of `width` has passed; then `auto` becomes its default. In Origins it is the default since v45. Saved values aren't changed.

| Game | There is | Missing | Work | Saves |
|---|---|---|---|---|
| Black Flag | buffers and swapchain of our own | its view follows the picture, not the window (live): the projection of every block, wider culling, a size that isn't on its list | large, parked | 8 to 11 % more pairs (calculated, one scene) |
| Origins | `half`, live; `width`, built | the lab check | small | 22 % of the card's time (calculated from four measured sizes) |
| Odyssey | Origins' renderer | its addresses, then Origins' work; `half` isn't there either | medium, after Origins | probably like Origins, not measured |
| Valhalla | a doubled swapchain for full width | does its view follow the window? | small or medium | not measured |
| Mirage | picture and view are apart already (r36) | 1920x2160 in a window 3840 wide, copy instead of squeeze | small | little: at 1920x1080 per eye, Native to Quality (44 % of the rendered pixels) went from 88 to 90 to 98 to 99 fps (r25, r26) |
| Syndicate, Unity | the mods already tell the game its display's shape, for full width | a mode of half width with that shape held at 16:9; light passes unknown | medium | not measured |
| Shadows | no mod yet | as Black Flag, whose engine is its next of kin | later | not measured |

### Half width in Origins

`eye_size=width`, and `auto` with half side by side: built on 30 December 2026, one unfinished run in the game (pharos-hang r35, below). `tools/lab/eye-width-test ACOrigins.exe` runs both changes on
the game's own instructions, read from its file, with a stand-in for the function that writes the rects: passed (30 December, Wine, both executables of the 1.62 install), kept registers and
stack included. Addresses are RVAs of
1.62; the engine side is in ENGINE_NOTES.md, "The render size is per axis inside the engine". Two places of the game's code are changed when the DLL loads
(`src/stereo/eye_width.cpp`), both or neither: if the bytes of either differ, the log says so and `width` and `auto` draw whole eyes.

**1. The render width.** The instruction after the camera builder's last call (a8f6f7) calls a function of ours with the camera. Unless `width` is in effect it returns
at once. For the main camera, the first in the list at `[[49af518]+0x18]`, it halves the render rect's width (+0x2bc), rounds it to an even number as the builder does, and sets +0x298 to
that width / the output rect's. With the head-tracked window the renderer has a copy of the main camera, which counts as the main one. The view, culling and the height stay. The builder
writes both numbers anew each time, so nothing is undone when it is switched off. The builder's other caller (a75b14) works on copies and isn't touched.

**2. The fog's light masks** (170a1d0) took the shape of their view from the render size (170a2f7, 170a302). They now take the camera's own aspect at +0x304, which its projection is
built with: output width / height, times a pixel aspect at +0x278 that starts as 1, times 4/3 in one view mode (+0x240 = 5, not identified). With whole eyes both are the same number to within the
rounding of the render size, outside that mode, so this change stays in whatever the option says.

**3. The mod's side** follows `half`: `stereo_eye_size()` says which of the three is in effect, under the same conditions (a pair packed as `hsbs`, no headset, no rig capture).

- `render_scale.cpp` leaves PixelDensity alone, so `width` works with the game's own Resolution Scale (`quality=custom`) too.
- `upscaler.cpp` upscales to half the window's width and its whole height. The composite repeats each pixel sideways, and the squeeze gives it back unchanged; Frame Generation gets the
  stretched copy, as with `half`. The LOD bias follows render width / output width, the same ratio as with whole eyes.
- `temporal.cpp` keeps histories per eye only for textures with the picture's shape. The scene's are half as wide now, so with `width` that shape counts too. Without this both
  eyes would have shared the engine's own histories (found by reading; the design above didn't name it).
- When `width` or `auto` is chosen and the patches aren't in, "3D on this display" on the options page says that eyes are drawn at the whole width.
- The jitter needs nothing: the engine divides it by the halved width (static; ENGINE_NOTES.md). The lab verb `eyewidth` returns the last 24 frames' jitter, as drawn (from the
  view-projection) and as the upscaler was told, for the check below.

**4. What nobody can tell from the code:** passes that work in pixels, not in angles, become up to twice as wide sideways. Bloom is the first suspect (its chain starts from the
render size and blurs in pixels), then depth of field, reflections and shading from the screen, and the outline of Senu's targets. FSR 3.1's upscaler computes the view's
shape from the render size, which is wrong here, but none of its passes reads the two numbers (static: `deviceToViewDepth[2]` and `tanHalfFOV` in FidelityFX SDK 1.1.4). Its disocclusion
threshold follows the diagonal of the render size, as with any smaller size. FSR's Frame Generation does read them, and never runs in 3D (`fg_d3d12.cpp`). So FSR needs no change, only its look in the lab.

**First run in the game** (30 December 2026, rayblaster, RTX 5090, Discovery Tour, 3840x2160 `hsbs`, Quality, no Frame Generation, build 7777a85a853c; live). Each number is one
stretch of 6 or 10 seconds:

| | `window` (2562x1440 to 3840x2160 for each eye) | `width` (1282x1440 to 1920x2160) |
|---|---|---|
| Giza, sphinx | 70.7, afterwards 71.0 and 68.8 fps, GPU 12.9 to 13.3 ms | 85.8 and 83.9 fps, 10.5 and 10.7 ms |
| Alexandria, harbour | 69.4, afterwards 68.6 fps, 13.2 and 13.5 ms | 81.6 fps, 10.9 ms |

Seven changes of the size while the game ran all took effect within 2 s.

The pictures of that run, each eye averaged to 1920x1080 as the monitor shows it (measured; the camera stood still only at the harbour, and clouds and light moved on):

- **Place and depth:** masts, house and stones lie on the same pixel in both sizes, and the right eye is shifted against the left by the same amount to within a pixel where things stood still.
- **Sharpness:** the house and the mast have 92 to 93 % of the detail sideways and 98 to 100 % upwards. Full width taken again has 98 to 99 %, `half` 84 to 87 % sideways. Very thin
  ropes are fainter in places.
- **Calm:** between two stills 1.7 s apart at the sphinx, what stood still didn't shift (under 0.01 pixel). Its edges changed by 5 to 6.5 % of their contrast, with full width by 4 to
  5 %, upright and level ones alike. Two stills don't show flicker from frame to frame.

The check of the jitter measured nothing: it added the projection of the constant block, which holds the jitter too, so the two cancelled. It now takes the view-projection alone (compiled,
not run).

**The pause at "3D off".** The run ended there, because no frame came for 3 s. The game went on by itself after 6.8 s (log). With `[fg] mode=d3d12` a flat picture loads
NVIDIA's Frame Generation library even while Frame Generation is off; 3D had been on since the start, so that load came only now and took 6.1 s. The size changed in the same
moment, DLSS needed a new feature, and creating one waits for the load (`device_gate.cpp`, on purpose: FRAME_GENERATION.md). It takes all of: 3D since the start with `mode=d3d12`,
Frame Generation not running in 3D, then a change that makes DLSS start anew within those seconds. By the code v44 can do the same with `eye_size=half` (not run). With `mode=off`
it can't happen. The library now loads at the start in 3D too, as with a flat picture (`fg12_present_pair`; compiled, not run: `half-check widthfg`).

**Whole runs with the early load** (30 December 2026, rayblaster, RTX 5090, 3840x2160 `hsbs`, Quality, d3d11.dll e6a46786adec; live). No Xid, no error, and nothing else worked on the machine during a measurement:

| Run | Place | `window` | `width` | More |
|---|---|---|---|---|
| r38 `width` | Giza, sphinx | 69.5, afterwards 69.8 fps, GPU 13.2 ms | 86.3 fps, 10.3 ms | 24 % |
| r38 | Alexandria, harbour | 68.8, afterwards 67.2 fps, 13.4 and 13.6 ms | 81.8 fps, 10.6 ms | 20 % |
| r40 `eyes` | story save, Alexandria | 66.0, afterwards 66.1 fps | 80.0 fps | 21 % |
| r40 | story save, inventory | 106.9, afterwards 108.4 fps | 138.7 fps | 29 % |
| r40 | story save, buried hall | 87.5, afterwards 88.6 fps | 115.1 fps | 31 % |
| r41 `widthfsr` | Giza, sphinx, FSR | 76.7 fps, 11.9 ms | 92.8 fps, 9.6 ms | 21 % (each once) |

- **The jitter** as drawn is the jitter the upscaler is told, in both sizes (r38; left over 0.000 pixel).
- **Video memory** at the sphinx: 7,235 MiB with `window`, 5,889 with `width` (r38).
- **No camera of the wrong eye** and no camera left at the whole width in the save, the inventory and the hall (r40).
- **With the head-tracked window** (`head.mode=miniature`, simulated moving eyes, `eye_size=auto`; r43): 80.4 fps standing, 83.0 turning, 74.2 walking at the same save; no late, early or wrong camera;
  nothing missing at the edges in four pictures. No run at the whole width to compare, and not seen on the G9.
- **3D off and on** without a pause of half a second or more, with `mode=off` (r38) and with `mode=d3d12` (r42 `widthfg`). In r42 NVIDIA's library loaded once, at the start, in 7.9 s in the
  background. In 3D with Frame Generation off it cost no video memory that shows between two starts (5,746 MiB).
- **The package of v45 with its shipped settings** (r44; Frame Generation on, Quiver's Sight layer loaded): 63.6 drawn and 63.6 generated pictures a second, 85.8 fps with Frame Generation off. 3D
  off and on, Frame Generation off and on and a walk, without a pause of half a second or more after the start.
- **Frame Generation in 3D** at half width: 64.9 drawn and 64.9 generated pictures a second (r42). Switching it on for the first time stops the picture for 1.2 s: NVIDIA's library needs 1.1 s to
  create the feature, and did in earlier runs with a flat picture too.

**Known fault: blurs are too wide sideways.** Some passes blur by steps of one pixel of their texture, given as a share of its width. With `width` such a step covers twice as much of the monitor sideways.

- **Depth of field** (live, r40, inventory): a blurred light is about 57x27 pixels against 28x28 with `window`, each eye spread back to 3840 across. The dim dots behind the inventory are as wide and three to
  four times fainter; twice the area explains half of the brightness, and one picture for each size doesn't tell whether the rest is the animation. Read in the shaders (static): `DOFBokehBlur*Pass` moves by
  the radius in pixels (at most 64) times `blurDir0..2`, constants of the block `DOFCommon`.
- **Glow** (live, r40, the hall's bright windows): sideways it reaches 1.7 to 1.9 times as far. 10 pixels left of the edge the brightness is 75.5 with `window`, 97.5 with `width` and 75.6 with `window`
  again, 30 pixels left 39.0, 55.0 and 38.8. Upwards the three agree within one or two levels. Read in the shaders (static): `BloomPass`, `BloomFilterPass` and `GaussianBloom7Pass` add
  `sampleOffsets` to the place in the picture.

Dialogue, cutscenes and photo mode haven't been looked at. `eye_size=window` has none of this.

**The cure for both** (`src/stereo/eye_blur.h`; built on 30 December 2026; it runs in the game, where the log says `sideways halved` for the depth of field in a cutscene, but **the picture hasn't been compared with and without it there**): while the scene is drawn half as wide, the sideways part of these steps is halved at the draw; the
upright part stays, so a slanted step keeps its place on the monitor. A shader is known by its hash, and its block's name, size, place and the field's offset must be the ones in the table; the blurred
picture must have half the window's shape. Otherwise the draw is left alone, as with `window`, `half` and a flat picture. The glow's filters read the nearest pixel: half of an odd step lies on the edge
between two, so they get a little less than half and the glow stays in the middle. A picture counts as half as wide within 6 % or one
pixel on each side, whichever is more (the glow goes down to a few pixels), and a block whose steps are longer than 64 pixels isn't the
pass's own and is left alone. `[stereo] round_blur=0` switches it off, for comparisons.

`tools/lab/eye-blur-test ShaderDataDX11.bin` runs the game's own shaders on a spot of light, no game (llvmpipe, 30 December 2026; the constants are the usual ones, assumed, not the engine's): light spread
sideways x upwards in pixels of the monitor, full width / half / half with the cure: depth of field, radius 20: 18.8x18.8 / 36.7x18.8 / 18.8x18.8; 15 glow steps of two pixels: 10.9x10.9 / 20.2x10.9 / 10.8x10.9.

The other passes with steps over the picture (static, from the shaders; Origins 1.62):

| Pass | Its steps | With `width` |
|---|---|---|
| `DOFBokehBlur1A/1B/2Pass` | `blurDir0..2`, one pixel each | cured |
| `BloomFilterPass`, `GaussianBloom7Pass` | `sampleOffsets` | cured |
| `BloomPass`, the downscales | merge a block of pixels into one | right: the block is half as wide on the monitor already |
| Depth of field: `DOFBokehWeightPass` and the one that writes the radius | none, or the pixel itself | right (the head window moves the focus of all eight: HEAD_WINDOW.md) |
| Reflections (`NewSSLR*`) | rays through the projection; neighbours only to fill gaps | right |
| Ambient occlusion (`SSBCAOPass`) | a radius through the projection | right |
| Its smoothing (`SSBCHoriz/VertPass`) | a fixed number of pixels, written into the shader | smooths twice as far sideways, within one surface; left alone |
| `SharpenPass` | the next pixel, written into the shader | sharpens an edge twice as wide sideways; left alone |
| Skin (`SSSBlurPass`) | pixels: `width` over the distance, times 1/size | too wide, unless the engine's `width` follows the size: not known |
| Motion blur | the motion as a share of the picture, times `AspectRatioAndStrength` | right, unless that follows the size: not known |
| `OutlineParams`, `GaussianBlur*`, `StarFilterPass`, `FilterPass`, `CSFilterPass`, `RadialBlurPass` | shares of the picture | not known whether they run on the scene |

How much the two that are left alone can show (estimated from the shaders, not seen): `SharpenPass` moves a pixel by at most a sixteenth of the step beside it, over one column of an eye 1920 wide, and a half side by side
picture has no finer column to show; the smoothing takes four pixels in a row of a picture half the scene's size, at Quality 24 of the monitor's 3840 columns in place of 12 and weighted by distance and slope, so the soft dark in a corner
runs a little wider sideways and doesn't cross an edge. Both should be hard to see.

For those not known the lab's log has a line `stereo: blur HASH ...` with the engine's constants and the sizes of the pictures, once for each size. `tools/lab/world-look --on HOST blurs head.mode=off` looks at
the save, the inventory and the hall with `window`, `width` without the cure, `width` with it, and `window` again.

**5. The lab check,** which also decides about `auto` as the default. Two launches at 3840x2160 `hsbs`, about 15 minutes together, in an instance that is down:

```sh
sha=$(sha256sum build/mod/d3d11.dll | cut -c1-12)
tools/lab/half-check --on HOST --build $sha width     # Discovery Tour, about 9 minutes
tools/lab/world-look --on HOST eyes head.mode=off     # a story save, about 5
```

- `width`: `window`, `width` and `window` again at Quality in one place: sizes in the log (1282x1440 to 1920x2160 expected), GPU time (10.1 ms against 12.9 is the forecast), pictures,
  a walk, the map and the pause menu; the jitter as drawn against the jitter the upscaler is told, in pixels, with whole eyes and half ones (the height is the control); the harbour of Alexandria the same way; `half`, `auto`, 3D off and on during play, each with its sizes and the eyes' histories; Frame Generation.
- `eyes`: the same three at the save, in the inventory with its figure (is that the main camera?) and at the torches of the buried hall (is the glow round?).
- Both fail when the patch halves no camera while others are built (the inventory's might not be the list's first).
- `half-check widthfsr` is a third, 4 minutes: FSR.
- By eye, later: haze with light shafts, photo mode, a cutscene, Senu's targets.

## Not done / known issues

- **Intermittent purple-white flash.** In an Alexandria capture from r36, Senu and the HUD
  remained visible while the landscape in the left eye washed out. The right eye retained
  its normal colors. After the v18 change to stereo history tracking, r41 and r42 showed
  normal brightness in both eyes on the same transition. In r42, 24 movement captures
  with DLSS and 24 with game TAA covered walking and flight. The reported flash did not
  recur. In r36 the left eye's mean blue level exceeded the right by about 123/255.
  In the clear-air control shot of the same rooftops, corresponding patches had nearly
  identical contrast. During the wash, contrast in 48 matched distant patches fell to a
  median 17% of the right eye's. This makes depth-dependent lighting or fog worth checking.
  The saved r36 images only show the final output, so the responsible pass is still unknown.

  To capture a recurrence in a Quiver lab, set `env.PHAROS_BLOOM_PROBE=1` with
  `quiver lab edit` before launch. Every fourth engine frame, the probe samples a
  64×36 grid per eye from the tonemapped input, the upscaler output, and the finished
  stereo images after HUD composition. Native TAA supplies the finished images only.
  Readback skips busy staging slots. The run file stops below 512 MiB.
  `tools/lab/bloom-report RUN_DIR --from-frame N --sheet events.jpg` ranks inter-eye
  differences, changes between stages, brightening within each eye, and the fraction
  of the scene with the pale violet colour seen in r36. Blank samples
  are labelled in the contact sheet. A camera cut can also rank highly.
  Clear the launch override with `quiver lab edit origins env.PHAROS_BLOOM_PROBE=`.

  In r44, 2,678 matched v20 upscaler pairs covered movement and camera switches in
  Alexandria, Memphis and the Black Desert. The strongest inter-eye differences came
  from foreground geometry. In r45, an instrumented pre-v18-history-fix renderer
  revisited the r36 rooftops and Senu hover. Its largest channel-mean difference
  between eyes over 1,497 matched pairs was 3/255. In r46, selecting the debug depth
  display left the colour input intact and turned the output and both finished eyes
  grayscale, confirming the probe distinguishes a change introduced at the resolve.
  In r47, Discovery Tour ran with a real-time clock, DLSS Balanced at 1114×626 to
  1920×1080, and the active profile's LOD and population settings. Over 1,305 final
  stereo pairs from Alexandria and Giza, the largest mean channel difference between
  eyes at any sampled stage was 2.6/255. The strongest pale violet match was cloud
  cover visible in both game inputs. At that frame DLSS changed each eye's mean RGB
  by less than one level per channel. The original flash did not recur.
- **Full resolution needs DXVK to honour the larger-swapchain switch** (above).
- **Per-instance culling constants aren't redirected**, so objects at the right edge of the right eye could be
  culled early. Not seen yet. The HZB tests are (`cull`): left alone they opened holes beside near edges (live, A/B).
- **General HUD and menu layout** retains the game's stereo UI projection. The cursor and tracked markers have their own depth controls.
- **Map/menu cursor at screen depth: fixed by `[stereo] cursor=depth`** (`stereo/cursor.cpp`;
  measured live in the lab, runs r9-r24). The game's white arrow is drawn into the backbuffer
  (present in framedump PPMs, not a compositor cursor) by one DrawIndexedInstancedIndirect in
  the late UI pass into the display-resolution target the UICompositing pass samples as t86:
  vertex shader `12b61097a3a0b0e7`, pixel shader `068233d2886bf2c8`. It is recognised by that
  shader pair plus its sprite pages (t70 64x64 fmt 77, t71 512x512 fmt 80; sibling draws with
  the same shaders, and the single gameplay submission of it, bind other sizes there). While
  `cursor=depth`, that draw is dropped at record time and a ring is drawn into each eye texture
  at the OS cursor position (the arrow follows `GetCursorPos` 1:1), offset per eye by the
  disparity of the scene depth under it: last frame's DLSS depth sampled at the pointer,
  converted with the main view's ClipXYZToViewPos, smoothed in disparity space. Measured: on
  the Giza map, scene 833 m, ring disparity 10-12 px at 1280 wide vs 10 px template-matched
  terrain disparity. The main menu used the 10 m backdrop in v16. In gameplay the pair's only draw binds other pages, so
  nothing is hidden or drawn there; in mono the feature is inert. Still open: the arrow's
  hotspot vs the ring centre (ring is centred on the pointer position; the arrow's tip measured
  within ~7 px of it), and checking other menu screens (inventory) bind the same pages.
  The left-stick cursor uses separate ring and dot batches. In r25, suppressing map draws at
  offsets 460 and 420 removed the ring and dot respectively. The matching menu draws had
  different offsets. The runtime identifies their sprite pages from the cursor batch sequence
  and takes the centre from the dot vertices using D3D11 stream output. In r27, stick moves
  put the menu cursor at (801,440) and (523,380) at 1280×720. Both eyes drew the substitute
  at 10 m, with 8.5 pixels of disparity. Switching back to the mouse restored pointer tracking.
- **Learning hitch:** ~300 ms, once per scene change.
- **Effect cameras not covered** (§2b): the temporal reprojection matrices, the fog's light-culling
  view matrices, the shadow reprojection (`ReprojectConsts.ScreenToWorldToShadowViewProjection`, VS)
  and other VS-stage copies. Only PS and CS shaders are tracked for effect cameras. The water
  particle projector belongs to a separate pass. In Origins r29 capture 001, three vertex shaders
  read `WaterCompositingCommonConsts.waterParticleViewProj` at b5+0 and subtract
  `projectorPos.xy` at b5+64 from the particle's world XY. Their six draws render 64×64 and
  256×256 water maps. Those maps retain their world-space projector during optical replay.
- **The cloud composite's far-cloud correction is unmeasured** (no far clouds were in view).
- **Not yet checked on the glasses under HypXRland.**
