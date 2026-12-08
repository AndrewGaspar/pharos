# Gaslight: Assassin's Creed Syndicate

Gaslight is the Pharos port for Assassin's Creed Syndicate (Ubisoft product 1875, `ACS.exe`,
AnvilNext 2.0, Direct3D 11 under DXVK). This document covers what was found, how each finding was
established, DLSS Super Resolution (SR, implemented in 0.1.0-dev.2) and the plan for Frame
Generation (FG) and stereo. No FG or stereo code exists yet.

Phase 1 delivered:

- `src/ports/gaslight*.cpp`: a `d3d11.dll` proxy. It writes `gaslight.log`, reads `gaslight.ini`
  (options surface `gaslight`), answers the lab channel (`cfg`, `capture`) and contains a frame
  recorder for research.
- `dist/ports/syndicate-skip-intros`: a Quiver fix that hides the startup movies.
- These notes and the screenshots in `docs/img/gaslight-*.jpg`.

SR adds `src/ports/gaslight_sr.cpp`, the `[upscaler]` options, the lab verb `sr` and
`nvngx_dlss.dll` in the package ([DLSS Super Resolution](#dlss-super-resolution)).

Each claim says how it was established. **Static** means read from shader bytecode,
disassembly or files. **Live** means seen in a lab run. **Measured** means taken from a capture,
log or timed run. All lab runs used the `gaslight` instance on rayblaster (RTX 5090), 1280×720
unless another size is stated, with the instance's default (real) clock.

## Lab setup

- **Instance.** The `gaslight` instance is on rayblaster, owned by `agent:gaslight`, with
  `pads=1`, `dll.d3d11=n,b`, `log_file=run:gaslight.log` and
  `file.acini=drive_c/users/steamuser/Documents/Assassin's Creed Syndicate/AC.ini`.
- **Framework.** A second instance of the same name exists on framework and is down. Launches
  there failed: ACS.exe exited with code 42 about 3 s in, on a fresh gold copy without a bridge
  connection (live). The cause was not investigated, because it lies in the protection.
- **Protection.** The executable is packed (VMProtect sections). Whether Denuvo is present is
  unknown, and was not analysed.
- **Reaching the world.** The fixture `seq4-evie` is a Sequence 4 save in a Whitechapel alley.
  From the title, press the pad's A, then A again on Continue. The world appears about 40 s
  later (live).
- **Input.** The title ignores xdotool keys. The lab pad works: `quiver lab pad <i> press a` and
  `seq "dpad_down 150ms; …"` (live).
- **Graphics settings.** `AC.ini [Graphics]` holds `AntiAliasingMode` (0 = off,
  3 = MSAA4x + FXAA), `WindowMode=2`, `Stretching=1` and the display size. The instance file
  alias `acini` lets `quiver lab set gaslight 'acini:[Graphics]AntiAliasingMode=0'` change
  them (live).

### Frame recorder

`[trace] enabled=auto` turns the recorder on in lab instances only. `quiver lab call gaslight
capture N [all]` writes `cap-NNN/events.jsonl` plus every shader used, as DXBC and as D3DCompiler
disassembly, in the run folder. The format is the one used by `tools/capsum.py` and
`tools/passes.py`.

- Recording starts one frame early, so command lists that the game records a frame ahead are
  complete.
- Constant-buffer contents are dumped for full-screen draws and dispatches (with `all`, for every
  draw).
- `tools/gaslight/cap.py` lists events and constant buffers. `tools/gaslight/flow.py` folds a
  frame into passes.

Syndicate's shaders are stripped: there is no RDEF, so no cbuffer or texture names. Everything
below was identified from bytecode and from data.

## Skip intro videos (`dist/ports/syndicate-skip-intros`)

At launch the game plays these movies (live, screenshots every ~1.2 s):

1. the epilepsy warning;
2. the Ubisoft logo;
3. NVIDIA's "The Way It's Meant To Be Played";
4. the disclaimer;
5. the autosave notice.

They are `videos/UbisoftLogo.bk2`, `videos/pc_twimtbp.bk2` and, in each of the 15 language
folders (br cn cz de du en fr hu it jp ko mx pl sp tw), `Epilepsy.bk2`, `PC_WarningSaving.bk2`
and `warning_disclaimer.bk2`. That makes 47 files, all listed in the fix (static, from the
install). `PressStart.bk2` is the title background and is kept.

Timed from `quiver lab launch` to the first screenshot that shows the title prompt "PRESS A TO
START":

| Run | Movies | Title background | Prompt |
|---|---|---|---|
| r6 | shown | 50.8 s | 54.3 s |
| r7 | hidden | 12.8 s | 42.1 s |
| r8 | hidden | – | 38.0 s |

All three are measured; the hidden runs renamed the 47 files in the instance's own install
clone, and they were restored afterwards. The game keeps loading behind the title, so hiding
the movies brings the title about 38 s sooner but the prompt only 12–16 s sooner. In r8 the game
continued to the world normally after the prompt (live). Install the fix with
`quiver mods 1875 install dist/ports/syndicate-skip-intros`.

## Wide and tall displays

Screenshots were taken at 5120×1440 (32:9) and 2560×1600 (16:10) through
`quiver lab edit gaslight display=…`, with the game in its fullscreen mode (`WindowMode=2`).

**Resolution.** In fullscreen the game takes the display's size. Its swapchain was created at
1600×900 and resized to 5120×1440, and the G-buffer and post targets were 5120×1440 (measured,
gaslight.log). The Display options page cannot show that mode: at 32:9 it read "Aspect ratio
4:3, Resolution 1024×768" while rendering 5120×1440 (live,
[display options](img/gaslight-32x9-display-options.jpg)). Applying changes on that page would
probably switch to 1024×768; this was not tried.

**Field of view.** The world view is Hor+:

- The vertical field of view is fixed. P11 = 2.43904 (44.6°) at both 16:9 and 16:10, while
  P00 = P11 / aspect (1.37196 and 1.52440; measured from the camera constants).
- At 32:9 the view is wider with the same vertical framing, and nothing is stretched (live).
- 16:10 therefore shows the same height as 16:9 and a little less width.

Screenshots: [16:9](img/gaslight-16x9-world.jpg), [32:9](img/gaslight-32x9-world.jpg),
[16:10](img/gaslight-16x10-world.jpg).

**HUD and menus.**

- **32:9.** The game already keeps the HUD in the centred 16:9 area: the minimap, clock,
  weapon wheel and button prompts sit where a 2560×1440 screen would have them (live,
  [32:9 world](img/gaslight-32x9-world.jpg)). The main menu and pause menu are also laid out in
  the centred 16:9 area, over a full-width 3D background (live,
  [main menu](img/gaslight-32x9-main-menu.jpg), [pause](img/gaslight-32x9-pause-menu.jpg)).
- **16:10.** The HUD uses the full screen (live, [16:10 world](img/gaslight-16x10-world.jpg)).

So the minimum goal, a HUD in 16:9, is native, and phase 1 adds no option. A configurable
`ui_area` like Aegis's would only be needed to *widen* the UI (for example to 21:9). The UI's
structure (next section) makes that possible but not trivial, since the layout comes from the
game.

**Title screen.** The 2D title is pillarboxed at 32:9 and letterboxed at 16:10 (live,
[32:9](img/gaslight-32x9-title.jpg), [16:10](img/gaslight-16x10-title.jpg)).

**Not tested.**

- Cutscenes: none was reached from the fixture. Whether in-engine cutscenes add cinematic bars
  at 32:9, and whether a `cinematic_bars=fill` mode is possible, is open.
- The pre-rendered movies at 32:9.
- Mouse behaviour at 32:9.

## The frame (1280×720, anti-aliasing off unless stated)

The frame was traced in captures `aaoff-a` (4 frames, AA off), `msaa4-a` (3 frames, MSAA4x +
FXAA), `pause-a` (pause menu) and `w16-a` (2560×1600) (measured).

### Structure

The render thread works mainly through **33 deferred contexts**, all created at startup. Each
frame has about 60 `ExecuteCommandList` calls and ~10,000 `DrawIndexedInstancedIndirect` calls
from GPU-driven batches with compute culling (`1f354a43`, `3b8597d6` and others). There are also
a few hundred immediate-context draws and dispatches (measured).

Pass order (shader hashes are the first 8 bytes of the DXBC checksum):

| Pass | Shaders | Output |
|---|---|---|
| Shadow maps | VS `54f15cc4`, `f5e663fe` | 2048² D24S8; 9216² D24S8 cascade atlas (4608² viewports) |
| Depth pre-pass | VS `54f15cc4`, `6020030f`, `33ca1e5f` | 1280×720 **D24S8** |
| Hi-Z / occlusion | PS `7fb1c77e`, `79fa49e9`, `f0436664`; CS `b4399c59` | 512×256 R32F mips |
| G-buffer (command lists) | VS `f9aa3a6b`, `21952a82`, …; many PS | RGBA8_SRGB, RGBA8, RGBA8, R11G11B10F + D24S8 |
| Linear depth | PS `7f6fde00` | RT0 linear view Z (R32F), RT1 copy of the device depth (R32F) |
| HBAO+ | CS `b52e5806` …; PS `9fabf7a3`, `7bebc57d`, `7a9e738f`, `6ab9da06`, `d726961a` | R8 AO |
| Volumetric fog | CS `4ae2df36`, `19e75013`, `cf6f40e9`, `33d82335` | 80×45×252 froxels |
| Deferred lighting | PS `ab4e2b6e`, `d7d7770c`, `ff1704f9`, `11054735` | **RGBA16F HDR** (two targets) |
| SSR-style reuse | PS `286fe95a` → R11G11B10F, blur `ff8bc4c6`, `00f41005` | 1280×720 and 320×180 |
| Forward / transparents (command lists) | VS `21952a82`, `f9aa3a6b`, `6d1d65d2`, … | the RGBA16F HDR target, depth-tested |
| **Camera motion vectors** | PS `059d6806`, `4dea28cc`, `a052ac84` | 1280×720 **RGB10A2** |
| Fog / depth effects | PS `22a50c91` | RGBA16F |
| Bloom | PS `6f750a54`, `b849b028`, `0974ee34`, `997a2745` | 640/320/160 RGBA16F chain |
| Tonemap | PS `24ba79c3` | RGBA8 (with 32³ LUTs) |
| Colour grade | PS `aef36299` (2D sample → 3D LUT) | **RGBA8, the graded scene** |
| Copy | PS `286fe95a` | RGBA8 + a cleared D24S8 |
| Minimap | VS `6a9ef026`, PS `58367213`, `03404b2a`, `075571ba` | 256×256 RGBA8 |
| Menu background blur | PS `286fe95a` → `5f09b0eb` ×4 | 320×180 RGBA8 |
| **UI** | VS `e14cf578`, `642bfcca`, `22f7b9ef`, `b59d1f0d`, `a0071eae`, `4f1de3d9`; PS `3bd13545`, `1f451005`, `78dddc39`, `a6ddc08a`, `8f54a9fc` | **1280×720 RGBA8, 2× MSAA**, with its own 2× D24S8 |
| UI composite | PS `72080aaf` (average of the 2 samples, blended over the scene) | RGBA8 |
| To the swapchain | PS `286fe95a` | 1280×720 RGBA8 |
| Probe relighting (view-independent) | PS `810bb5dc` … `6cf07ff1` | 128² R11G11B10F cube arrays |

Measured from `aaoff-a` frame 2. The UI identification was confirmed on the pause menu
(`pause-a`): every menu element is drawn in that 2× MSAA pass.

### Depth

D24S8 at the render size, read as R24X8. The projection has **reversed Z**, near 0.1, far
≈ 3,500 (P22 = 2.86e-5, P23 = 0.100003, P32 = −1). Measured from the camera buffer below.

### Camera constants

A 656-byte constant buffer bound at **b2** in 10,375 of 10,769 events of a frame (VS and PS)
holds the main view. Its rows are float4s, matrices row-major as `dp4` rows (measured values,
static use):

| Rows | Content |
|---|---|
| 0, 22 | eye position (world) |
| 2–5 | view → world |
| 6–9 | world → view |
| 10–13 | projection (P00, P11; **P02, P12 carry the jitter**) |
| 14–17 | view-projection |
| 18–21 | camera-relative view-projection (used with `pos − row 22`) |
| 23–26 | inverse projection |
| 27–30 | inverse view-projection (clip → world) |
| 31 | depth-linearisation constants |
| 32 | 1/width, 1/height |
| 33 | (0.5, −0.5, 0.5, 0.5) clip → UV |
| 38 | another world position, about 100 m from the eye: unknown |

The **previous frame's view-projection** is not in b2. The motion-vector pass gets it in
**cb7**, a 224-byte buffer:

- rows 8–11: the previous view-projection;
- rows 0–3: the current-clip → previous-clip matrix;
- row 12 .yz: the jitter delta in UV.

The 7,424-byte b1 is a per-frame global buffer: shadow cascades, sun, a 4×4 matrix at rows 27–38,
and more. It is not mapped yet.

### Anti-aliasing and jitter

The menu offers four AA modes: Off, FXAA, MSAA2x + FXAA and MSAA4x + FXAA (live). TXAA appears
only as strings in the executable (static).

- **AA off.** The projection is not jittered: P02 = P12 = 0 in 4 of 4 frames (measured).
- **MSAA4x + FXAA.** The game **jitters its own projection on a 2-frame pattern**:
  P02 = 1/1280 (0.5 px in x) and P12 = 1/720 (0.5 px in y) in alternate frames (measured,
  `msaa4-a` frames 0–2). The "FXAA" step then includes a **temporal resolve**, PS
  `68037cba`/`caef3ac0` (static). It clamps to the 3×3 neighbourhood, reprojects the history
  with the motion vectors, subtracts the jitter delta (cb7 row 12), takes current and previous
  velocity, and writes an R11G11B10F history.

Every shader that reads b2 therefore already works with a jittered projection, because the game
does it itself. Not captured: the FXAA-only mode, and whether MSAA2x jitters.

### Motion vectors

The game writes a **camera-only** motion-vector target every frame, whatever the AA mode:

- **Passes.** RGB10A2 at render size, from three full-screen passes with stencil tests (PS
  `059d6806`, `4dea28cc`, `a052ac84`). Each reconstructs the world position from depth with b2
  rows 27–30, projects it with cb7's previous view-projection, and stores
  `0.5 + sign(d)·sqrt(|d|)` per axis, where `d` is current UV − previous UV (static).
- **Flags.** The second and third variants also write z = 0.5 or w = 1 for their stencil class,
  and the temporal resolve uses those flags to drop history (static). These are probably
  characters and other dynamic objects; not verified.
- **No per-object motion exists.** In MSAA modes the vectors are drawn per sample (`217208ec` …)
  and `d7d55cc3` takes sample 0. No other pass writes motion (measured over all four captures).
  Walking NPCs, carriages, horses, boats and cloth get camera motion only.

With AA off, nothing reads the target (measured).

### UI

The UI is **3D geometry drawn with the scene camera**, not a 2D overlay:

- The UI vertex shaders read b2 rows 18–22 (camera-relative view-projection and eye position)
  and a per-element cb3 transform (static).
- The pass runs after tonemap and grading, into its own 2× MSAA RGBA8 target and depth.
  `72080aaf` resolves it over the graded scene (measured).
- The game therefore gives a clean **hudless scene** (the graded image before the composite)
  and a separate **UI layer**. Both are what FG and a widened UI area need.
- World markers (the objective marker, the "LB" carriage marker) are drawn in the same pass.
  Whether they are placed at the target's 3D position or projected to the screen first is not
  known yet. This matters for stereo.

## DLSS Super Resolution

Gaslight 0.1.0-dev.2 runs DLSS SR (`src/ports/gaslight_sr.cpp`, options `[upscaler]`). The game
renders the scene at a render size R below the display size D, DLSS reconstructs it at D, and
the HUD is drawn at D. Everything below was established on rayblaster's `gaslight` instance
(RTX 5090, DXVK, DLSS 310.9.16 shipped as `nvngx_dlss.dll`) with the `seq4-evie` fixture, at the
display sizes stated, AA off in the game and the real clock.

### What runs

| Output D | Mode | Render R | Result (gaslight.log) |
|---|---|---|---|
| 1920×1080 | Quality (0.667) | 1280×720 | feature created, 17,000 evaluations, 0 failures, including a desync and reload (measured, run r13) |
| 2560×1440 | Performance (0.5) | 1280×720 | 7,083 evaluations, 0 failures (measured, r16) |
| 5120×1440 (32:9) | Quality | 3413×960 | 7,913 evaluations, 0 failures (measured, r17) |
| 2560×1600 (16:10) | Quality | 1707×1067 | 4,317 evaluations, 0 failures (measured, r18) |
| 1920×1080 | `enabled=0`, then F10 | 1920×1080 | DLAA: feature 1920×1080 → 1920×1080 created live (measured) |

GPU cost of Gaslight's work (motion vectors + DLSS evaluate, timestamp queries, moving average):
**0.67 ms** at 1707×1067 → 2560×1600 on the RTX 5090 inside the lab's GPU share (measured, run
r18, `gpu_us` in `quiver lab call gaslight sr`). CPU time to issue it: 70–120 µs per
frame (measured, `last_us`). Frame rates were not compared: the lab display runs at 60 Hz and
the game held 60 fps in every run (600 frames per 10 s stats line).

Screenshots: [1080p Quality world](img/gaslight-sr-world-1080p-quality.jpg),
[32:9 world](img/gaslight-sr-32x9-world.jpg) (the HUD stays in the centred 16:9, as without the
mod), [16:10 world](img/gaslight-sr-16x10-world.jpg) (full-width HUD, as without the mod).

### How it works

1. **The render size: scaled display modes** (live, measured). Showing the game a smaller back
   buffer alone was not enough: with `GetDesc`/`GetBuffer` reporting R, the game still sized its
   G-buffer and post targets from its *display mode* (1920×1080) and only its UI target from the
   back buffer (measured, run r11). The game picks that mode from `IDXGIOutput::
   GetDisplayModeList` (two calls from ACS.exe at startup) and then calls
   `ResizeTarget`/`ResizeBuffers` with it. Gaslight therefore shows the game every display mode
   scaled by the render scale (1920×1080 → 1280×720) and maps the game's choice back:
   `ResizeTarget` and `ResizeBuffers` get the real mode, and the swapchain's `GetDesc` and
   `GetBuffer` report R and hand out an R-sized texture of ours. The game then renders
   everything at R (all its 1920×1080 targets became 1280×720; measured, run r12). Only calls
   from ACS.exe are scaled: DXVK calls the same output methods inside `SetFullscreenState`, and
   scaling those made exclusive fullscreen fail with `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE` (run
   r12, fixed in r13). The render scale takes effect when the game picks its mode, at startup
   ([Live render scale](#live-render-scale) explains why a change mid-session cannot reach the
   game); `quality` and `scale` say `apply = "restart"`.
2. **Jitter** (measured, live). Every upload of the main camera's 656-byte b2 (recognised by
   rows 13, 32 and 33 and its render-size viewport row) gets a Halton(2,3) offset in P02/P12 and
   the derived rows (VP, camera-relative VP, the inverses), on the immediate context through
   `Map`/`Unmap` and `UpdateSubresource`, and in the deferred contexts' lists. The deferred lists
   are executed in the frame they are recorded in (lag 0 in every stats line; 48,122 of 48,122
   lists matched, measured). The UI pass, which reads the same b2, gets an unjittered upload
   before it starts, so the HUD does not shake. Phases: `ceil(8 / scale²)` clamped to 8–72 (18 at
   Quality). Jitter runs only while DLSS evaluates, so F10-off and the menus' 2D screens are
   unjittered.
3. **Jitter sign** (measured). DLSS gets the pixel offset by which the image moved (x right, y
   down) unchanged. A still at all four sign combinations (`jitter_x`/`jitter_y` = ±1, hidden
   keys) shows (+,+) sharp and the other three visibly soft
   ([jitter sign](img/gaslight-sr-jitter-sign.jpg)).
4. **Motion vectors** (static, live). Computed by Gaslight in a compute shader from the device
   depth (RT1 of the linear-depth pass `7f6fde00`, an R32F copy) and the current and previous
   unjittered cameras: `cur_to_prev = VPrel_prev · T(eye_cur − eye_prev) · VPrel_cur⁻¹` in double
   precision on the CPU, written as RG16F UV deltas at R (`MVLowRes`, scale R). The game's own
   motion target is not used (with AA off nothing writes it reliably, and it is camera-only too).
   A camera jump over 25 m, a missing previous camera or a skipped frame resets DLSS's history.
5. **DLSS input and output** (measured). Input: the graded LDR scene at R (the composite's render
   target after the grade and its copy, RGBA8), the depth copy (`DepthInverted`), the vectors and
   the jitter. Output: a D-sized RGBA8 texture of ours.
6. **The UI at D** (live). The UI pass's 2× MSAA RGBA8 target and its D24S8 depth (recognised by
   the composite `72080aaf` reading them) get D-sized twins. When the game binds or clears them,
   Gaslight substitutes the twins and scales every viewport and scissor by D/R. The UI vertex
   shaders project through b2, so this draws the HUD, the text and the world markers at full
   resolution. The game's composite then runs at D, reading the twin, into our DLSS output, and
   its final copy is redirected into the real back buffer at D.
7. **Private GPU work** runs on the immediate context with `SwapDeviceContextState` and a
   private state object, inside `ID3D10Multithread` Enter/Leave, so the game's bindings are
   untouched.

The hooks are shared with the frame recorder (one hook per vtable slot): the trace module's
device and context hooks call into SR, and the recorder only records when `[trace]` is on.

### Live render scale

The goal was for `quality` and `scale` to apply while the game runs. In fullscreen this is not
possible from the D3D11/DXGI/Win32 boundary. Everything below was seen in run r19 (1920×1080,
fullscreen, SR on at Quality, main menu with the 3D Evie model), with Gaslight logging the game's
window messages and DXGI calls, and a lab verb (`quiver lab call gaslight sr poke …`) posting
messages to the game's window:

- **The game sizes everything from a mode it keeps.** At startup it enumerates the modes (callers
  0x1d35ac0/0x1d35bde, main thread), reads the desktop size (0x1d366cf), picks a mode and applies
  it on the render thread: `ResizeTarget`, `SetFullscreenState(1)`, `ResizeBuffers(mode)`,
  `ResizeTarget` (callers 0x1d71afb, 0x1d71b17, 0x1d71b79). Its targets follow the mode (log
  lines `target …`). `AC.ini` keeps its own `DisplayWidth/Height` (2560×1600 from an older run)
  and is rewritten unchanged; the applied mode lives only in the game.
- **`WM_DISPLAYCHANGE`** makes the game enumerate the modes again (same callers, so it sees the
  new scale) but it applies nothing: no resize, the render size stays (live).
- **`WM_SIZE`, `WM_ACTIVATE`, `WM_SETFOCUS`**: nothing (live).
- **Focus loss and return** (`WM_ACTIVATEAPP` 0 then `SC_RESTORE`): the game leaves fullscreen,
  minimises, and on restore runs its apply sequence again, with the **same** mode it already had
  (1280×720), even when the newest list no longer contains it (scale 0.5) or maps it to another
  real mode (scale 0.8: the old code then switched the display to 1600×900, since 1280×720 was
  0.8 × 1600×900; fixed, see below). The game does not pick again.
- **The Display page** lists the modes from a separate enumeration (caller 0x1c6e177, another
  thread), done once when the title gives way to the main menu. Opening the page does not
  enumerate again, so after a scale change it still offers the old list. Its changes go through
  "Apply changed settings?". With SR at Quality on 1920×1080 the only 16:9 entry is 1280×720 and
  the list cannot be stepped (the game drops the smaller ones).
- **Borderless fullscreen** (applied from the page): the game took the desktop size as its
  resolution (1600×900 at the time) and resized to it, unscaled (live, r19).

Calling the game's own apply routine would mean reading its code, which is VMProtect-packed on
disk (`.text` has no file data); that was not attempted. Rendering at a fixed size and restricting
the scene to a sub-rectangle (viewports, scissors, every screen-size constant and every
full-screen pass's UV) was judged too invasive for stripped shaders.

Showing the game a scaled desktop rectangle as well (`IDXGIOutput::GetDesc`, so the desktop
matches the scaled modes) changed nothing the game did at startup and did not help the startup
exit below (lab experiment, run r42); it was removed.

So the render scale still applies at the next start. Gaslight reads it once, when the game
starts; a later change is logged ("takes effect at the next start") and otherwise ignored, so a
live change to any scale, Ultra Performance included, cannot reach the game's mode pick. The mode
the game last resized to keeps its real size when the game asks for it again (it wins over the
mode lists' mapping), so a focus loss cannot change the display mode (static: with one scale per
session the r19 collision cannot recur, and the rule covers a new mode list after a display
change). The lab verb `sr poke <message>` (lab only) remains for further experiments.

### Smallest render size

A user reported Syndicate exiting a few seconds after its window appeared, at every start, with
`quality=ultra_performance` or `performance` on a 2868×1320 desktop (a phone's shape, streamed),
while `quality` worked. gaslight.log stopped right after the game's mode enumeration
(`GetDisplayModeList … shown scaled`, caller 0x1d35bde) and its desktop read (`GetDesc`, caller
0x1d366cf), before the game resized anything, with no exception logged. Reproduced on
rayblaster's lab with the display set to 2868×1320 (37 modes; the game window starts at 1600×900
as in the report). Exit times are from `quiver lab status`; "runs" means it reached the main menu
or the world.

| Desktop | Scale | Window mode (`AC.ini`) | Result (run) |
|---|---|---|---|
| 1920×1080 | 0.333 | fullscreen (2) | runs, 640×360 (r20) |
| 2560×1080 | 0.5, 0.333 | fullscreen | runs, 1280×540 and 853×360 (r49, r50) |
| 2560×1600 | 0.333 | fullscreen | runs, 853×533 (r67) |
| 1600×1200 (4:3), 1280×1024 (5:4) | 0.333 | fullscreen | runs, 533×400 and 427×341 (r72, r73) |
| 3440×1440 (43:18), 3840×1600 (12:5) | 0.333 | fullscreen | runs, 1147×480 and 1280×533 (r68, r70) |
| 5120×1440 (32:9) | 0.333 | fullscreen | exits 9.6 s after launch (r69) |
| 2868×1320 | 0.6 | fullscreen | runs, 1721×792 (r22, r47) |
| 2868×1320 | 0.598, 0.595, 0.59, 0.585, 0.58, 0.56, 0.55 | fullscreen | exits 10–11 s after launch, log ends as reported (r48, r46, r45, r43, r44, r24, r23) |
| 2868×1320 | 0.5 | fullscreen | exits, as reported (r21) |
| 2868×1320 | 0.5 | windowed (0) | exits the same way (r65) |
| 2868×1320 | 0.5, desktop rectangle scaled too | fullscreen | exits (r42) |

So it is not the render size, the jitter phases (72 at 0.333 run fine on 16:9) or the window: the
game window is 1600×900 at startup in every run, and windowed mode exits the same way. It depends
on the shape of the desktop and on the scaled mode list. Between 0.6 and 0.598 on 2868×1320 the
only change that matters is that 1600×1200 (4:3) and 1920×1200 (16:10) drop from 720 to 718
lines; 1920×1280 (3:2, 765 lines) and the desktop mode itself (789 lines) are still above 720 at
0.598. The rule that fits every run: **when the desktop's aspect is not one the game knows, it
needs a 4:3, 5:4, 16:9 or 16:10 mode at least 720 lines tall in the list, or it quits** (measured
boundary on 2868×1320; the game code that decides is packed, so the rule is inferred, not read).
32:9 is not one it knows: rayblaster's own 5120×1440 display exits at Ultra Performance too.

**Guard** (`gaslight_sr.cpp`, `scale_floor`). Each time the game is shown a mode list, Gaslight
reads the real desktop size. If its aspect is not 16:9, 16:10, 4:3, 5:4, 64:27, 43:18 or 12:5
(the shapes measured above, ±1.5 %), the render scale is raised
until the tallest 4:3/5:4/16:9/16:10 mode is shown `min_mode_h` (720) lines tall, and the log says
so: `sr: render scale 0.333 is too small for a 2868x1320 desktop: … rendering at 0.600 instead`.
Verified: Ultra Performance on 2868×1320 fullscreen ran at 0.600 (1721×792), into the world with
3,207 DLSS evaluations and 0 failures (r51); Performance windowed ran at 0.600 with the window at
the real 2868×1320 (r66); Ultra Performance on 5120×1440 ran at 0.500 (2560×720), into the
world with 3,212 evaluations and 0 failures (r75, and r76 with the same inputs as r74). A live change cannot reach the mode pick (the scale is read once,
above), so it cannot trigger the exit. `min_mode_h=0` (hidden key) turns the guard off.

One run with the guard on 5120×1440 (r74) exited about 30 s in, while the pad pressed A on the
autosave notice, after the mode pick had succeeded and 1,200 frames had been presented; the same
inputs in r76 reached the world. Not explained; not seen again.

### Image quality

- **Stills** (measured, [comparison](img/gaslight-sr-still-1080p.jpg), same spot after loading
  the fixture). Native 1920×1080 with AA off is badly aliased on foliage, the planks and the
  ledge. The game's MSAA4x + FXAA cleans the edges but softens textures. DLSS Quality from
  1280×720 is as clean on edges as MSAA4x + FXAA, with similar texture detail, and the foliage
  is stable. Performance at 2560×1440 (1280×720 input) keeps the brick and plank detail that the
  bilinear scale loses ([1440p](img/gaslight-sr-1440p-performance.jpg)).
- **Turning the camera** (live). No ghosting on static geometry while turning at half stick; the
  poster text stays readable. Syndicate has its own camera motion blur (it streaks the ground in
  the plain bilinear frame too), and DLSS reconstructs that blur as it is.
- **Moving objects** (live). The vectors are camera-only, so anything that moves by itself is
  reprojected wrongly and DLSS has to reject its history:
  - A carriage driving past while Evie walked: the horse and carriage body were clean, the
    wheel spokes slightly soft ([carriage](img/gaslight-sr-carriage.jpg)).
  - Evie's own feet while walking: one frame of five showed dark fragments on the road just
    behind her boot, a short trail of the boot's old position
    ([boot](img/gaslight-sr-ghost-boot.jpg)). Others were clean.
  - A distant pedestrian at the end of the alley looked soft and slightly translucent in the
    still comparison, where native showed a crisp figure.
  So moving NPCs and carriages are usable but show the expected camera-only artefacts: soft
  detail and occasional short trails. Per-object vectors would fix them (next steps).
- **HUD** (live). Text, prompts, the minimap ring and world markers are drawn at D and are as
  sharp as native at every size tried. The minimap's dark interior is the game's (native looks
  the same).

### Options (`gaslight.ini [upscaler]`, Options page "DLSS")

| Key | Default | |
|---|---|---|
| `enabled` | 1 | DLSS SR; 0 leaves the frame and the display modes alone |
| `toggle_key` | F10 | switches DLSS on and off live; off keeps R and scales bilinearly. With `enabled=0` it starts DLAA at the display size |
| `quality` | quality | dlaa, quality (0.667), balanced (0.58), performance (0.5), ultra_performance (0.333); restart. On a desktop of an unusual shape small scales are raised ([Smallest render size](#smallest-render-size)) |
| `scale` | 0 | a custom scale 0.33–1 instead of `quality`; restart |
| `preset` | default | default, K, L, M; live (recreates the feature) |
| `compare` | 0 | the left half shows the bilinear scale, with an orange divider ([compare](img/gaslight-sr-compare-mode.jpg)) |

Hidden keys: `jitter` (0 turns the jitter off), `jitter_x`/`jitter_y` (sign multipliers),
`min_mode_h` (720; 0 turns the smallest-render-size guard off). The lab verb `quiver lab call gaslight sr` returns the state and counters (render
and display size, feature, last NGX result, jitter, lag, DLSS evaluations and failures, UI
redirects, camera uploads seen and jittered, GPU time, the configured scale and its floor).

**Inert when off** (measured, run r14): with `enabled=0` the modes are passed through unscaled,
the game renders at the display size, no texture of ours is created and no upload is changed.
The hooks themselves stay installed (they are the recorder's), so F10 can still start DLAA.

**AA.** DLSS expects the game's AA off. Nothing enforces it yet: with MSAA modes the game jitters
its own projection and runs its temporal resolve, which would fight DLSS's jitter. Not tested
with SR on.

### Not verified

- Mouse and menu cursor at R (the lab runs used the pad only). The game sees R-sized modes, so
  the cursor should map, but this was not checked.
- The Display options page with SR on: it lists the scaled modes. Applying a resolution change
  there was not tried; switching to borderless made the game take the unscaled desktop size (r19).
- The smallest-render-size rule on real desktops (only gamescope's mode lists were tried) and on
  shapes not in the table; a desktop with no 4:3/5:4/16:9/16:10 mode above 720 lines gets scale 1.
- Mouse input at the raised scale on 2868×1320 and 5120×1440 (pad only).
- Cutscenes, the pre-rendered movies, other districts, night and rain.
- Other AA modes with SR on; the FXAA-only mode.
- Real-desktop behaviour outside gamescope (exclusive fullscreen at a real mode change).
- Long sessions: only runs of a few minutes, with one desync and reload (the history reset and
  the feature survived it).
- Frame-rate gains and GPU cost on lower-end GPUs (only the 5090, under the lab's GPU share and
  a 60 Hz display).

### Next steps (SR)

1. **Moving objects**, in order of cost: feed the game's motion-flag stencil classes (the second
   and third motion passes, above) to DLSS as a reactive / bias-current-colour mask; compare
   presets K/L/M on the carriage and walking shots; per-object vectors from the previous frame's
   instance transforms in the GPU-driven batches (research, high effort).
2. **AA mode**: warn in the log, or switch the game's AA off while SR runs, when an MSAA mode is
   set.
3. **Mouse and the Display page** at R on a real desktop.


## Frame Generation plan

FG uses the shared present-path FG (`src/fg`, docs/FRAME_GENERATION.md), as Pharos does on
Origins (D3D11 under DXVK):

- hudless colour: the graded scene before the UI composite;
- UI colour and alpha: the resolved UI layer. Syndicate gives both separately, which is
  unusually clean.
- depth and the same motion vectors as SR;
- Reflex and frame pacing: the shared modules.

**Risk.** FG depends on motion vectors even more than SR does. With camera-only motion, moving
NPCs and vehicles will double or tear in generated frames. Measure this right after SR, using
the Aegis method of tracked corners and silhouette widening, before committing to FG.

## Stereo plan

The Pharos approach (docs/STEREO.md) fits. It records the frame at the D3D11 level, replays it
for the second eye and gives each eye its own camera:

- **The frame can be replayed.** It is D3D11 under DXVK, made of command lists from 33 deferred
  contexts plus immediate passes, like Origins (measured). D3D11 command lists are
  re-executable. Constant data mapped into them is baked in, so per-eye camera data must be
  redirected at bind time, as Pharos does for `PassParams`.
- **The per-eye camera is in one buffer.** It is b2, 656 bytes. Moving the eye along the right
  vector (view rows 2–9 and translation) means recomputing the view-projection, camera-relative
  view-projection and inverse rows. The previous-frame copy in cb7 (motion vectors) must follow
  per eye.
- **Culling** is GPU-driven and reads the camera. Replaying it with the right eye's b2 culls for
  that eye. Pharos replays the whole frame the same way.
- **Temporal state per eye.** Motion vectors, the game's temporal history (in MSAA modes), the
  SSR-style previous-frame reuse and, with SR, one DLSS instance per eye.
- **UI and markers.** The UI pass uses the same b2. The HUD should stay flat, so the UI pass
  should get the centre camera. World markers (objective, carriage "LB" and so on) should get
  the per-eye camera if they are placed at their targets' 3D positions. Separating the two needs
  a per-draw test: cb3's world position against the camera. This is research.
- **Cursor and aim at depth.** These follow the Aegis approach: depth readback at the cursor,
  and the aim reticle from the UI.

**Risks.**

- Telling HUD and marker draws apart in the UI pass.
- Effects that keep their own camera copies: the motion-vector pass's cb7 is one, and others may
  exist (Pharos's "effect cameras").
- The probe relighting at the end of the frame is view-independent. It can be skipped in the
  replay to save time.
- The cost of replaying ~10,000 indirect draws.

## Recommended order

1. **SR.** Done (0.1.0-dev.2): the render size through scaled display modes, b2 jitter, motion
   vectors from depth and the UI pass at D. Moving NPCs and carriages show mild camera-only
   artefacts (soft detail, occasional short trails; see Image quality).
2. **FG.** It reuses SR's inputs and the shared FG path. It goes ahead only if step 1 shows
   acceptable moving-object quality, or after per-object motion vectors are added.
3. **Stereo.** This is the largest Syndicate-specific piece: the per-eye b2, the HUD/marker split
   in the UI pass and per-eye temporal state. It builds on SR's camera handling.

## Open questions

- Cutscenes: the framing at 32:9, cinematic bars and whether they can be filled.
- The FXAA-only and MSAA2x modes: do they jitter or run the temporal resolve?
- Whether shadow and cube views have separate b2 instances (SR jitters only uploads that match
  the main view's rows 13, 32 and 33 and its render-size viewport).
- Which stencil classes the motion-vector flags mark.
- Whether world markers are 3D-placed, for stereo.
- Denuvo status.
- Framework launch exit code 42 on a fresh gold copy (rayblaster works).
- The 1024×768/4:3 entries on the Display page at 32:9: what happens on apply, and whether a
  mode-list fix is wanted.
