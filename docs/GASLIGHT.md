# Gaslight: Assassin's Creed Syndicate

Gaslight is the Pharos port for Assassin's Creed Syndicate (Ubisoft product 1875, `ACS.exe`,
AnvilNext 2.0, Direct3D 11 under DXVK). It is in phase 1. This document covers what was found,
how each finding was established, and the plan for DLSS Super Resolution (SR), Frame Generation
(FG) and stereo. No DLSS, FG or stereo code exists yet.

Phase 1 delivers:

- `src/ports/gaslight*.cpp`: a `d3d11.dll` proxy. It writes `gaslight.log`, reads `gaslight.ini`
  (options surface `gaslight`), answers the lab channel (`cfg`, `capture`) and contains a frame
  recorder for research.
- `dist/ports/syndicate-skip-intros`: a Quiver fix that hides the startup movies.
- These notes and the screenshots in `docs/img/gaslight-*.jpg`.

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

## DLSS Super Resolution plan

### Requirements and what the game provides

| Requirement | In Syndicate | How |
|---|---|---|
| Lower internal resolution | **No render-scale setting** (the menu has none; static, ini) | the mod must make the game render smaller (below) |
| Jitter | Supported: the game jitters P02/P12 itself in MSAA + FXAA mode | write Halton offsets into b2 rows 10–11 and the derived rows (14–21, 23–30) when the game uploads b2 |
| Motion vectors | Camera-only RGB10A2, every frame | decode it, or compute camera vectors from depth + unjittered current/previous matrices (the mod keeps last frame's b2) |
| Depth | D24S8, reversed Z | pass with `DepthInverted` |
| Colour before UI | the graded RGBA8 scene (`aef36299` output) | LDR input, as Pharos does with Origins (its TAA is LDR too) |
| Exposure | the tonemap has run | none needed for LDR input |
| UI after upscaling | the UI is a separate pass | redraw it at display size (below) |

### Insertion point and resolution

1. **The game renders at the render size R.** Gaslight shows the game a swapchain of size R.
   Its buffers are textures we own, and the window size and display mode are reported to match.
   The real swapchain stays at the display size D. Aegis's display hold already shows a held
   size to Odyssey through the swapchain, the window and the mode list. Syndicate's own fullscreen
   follows the display (above), so it should follow the held size.
2. **After grading and before the UI** (recognised by the 2× MSAA RGBA8 target and its clear),
   DLSS upscales the graded scene to D. Inputs: depth, motion vectors, jitter.
3. **The UI pass is redirected** to a D-sized 2× MSAA target and depth, with its viewports and
   scissors scaled by D/R. Because the UI is projected through the camera, scaling the viewport
   is enough to draw it sharply at D. Gaslight then runs the composite (`72080aaf`) and the final
   copy at D into the real backbuffer.
4. **Post-processing runs at R**, before DLSS: fog, bloom, tonemap and grading. The same is true
   of Pharos's Origins path.

An alternative would be to insert DLSS in HDR, after the transparents and before the fog and
bloom passes. Post-processing would then have to run at D on the upscaled image, which means
redirecting about 15 full-screen passes and their 1/2–1/8 chains. That is possible later.

### Risks (SR)

1. **Moving objects have no motion vectors.** This is the main quality risk. DLSS will smear or
   ghost walking NPCs, carriages and cloth. Mitigations, in order of cost:
   - feed the game's stencil-class flags as DLSS's bias-current-colour mask;
   - try the Preset K/L behaviour;
   - per-object vectors, from previous-frame instance transforms in the GPU-driven batches:
     research, high effort.
2. **The held size.** Showing the game a smaller swapchain needs the window size, mode list and
   cursor coordinates to agree. Expect mouse scaling and menu edge cases (the options page
   already misreports at 32:9).
3. **Jitter upload.** Not yet checked: which context writes b2 (immediate or deferred,
   `Map(WRITE_DISCARD)` or `UpdateSubresource`), and whether shadow and cube views use other b2
   instances that must not be jittered. The Pharos camera code solves the same problem for
   `PassParams`.
4. **The UI pass's targets** are created at R. Redirecting them means owning a D-sized MSAA pair
   and fixing up their views.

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

1. **SR.** It brings the held render size, b2 jitter, motion vectors, depth and the UI-pass
   redirect, and FG and stereo need all of them. After SR, measure motion-vector quality on
   moving NPCs (risk 1).
2. **FG.** It reuses SR's inputs and the shared FG path. It goes ahead only if step 1 shows
   acceptable moving-object quality, or after per-object motion vectors are added.
3. **Stereo.** This is the largest Syndicate-specific piece: the per-eye b2, the HUD/marker split
   in the UI pass and per-eye temporal state. It builds on SR's camera handling.

## Open questions

- Cutscenes: the framing at 32:9, cinematic bars and whether they can be filled.
- The FXAA-only and MSAA2x modes: do they jitter or run the temporal resolve?
- Who writes b2, and whether shadow and cube views have separate b2 instances.
- Which stencil classes the motion-vector flags mark.
- Whether world markers are 3D-placed, for stereo.
- Denuvo status.
- Framework launch exit code 42 on a fresh gold copy (rayblaster works).
- The 1024×768/4:3 entries on the Display page at 32:9: what happens on apply, and whether a
  mode-list fix is wanted.
