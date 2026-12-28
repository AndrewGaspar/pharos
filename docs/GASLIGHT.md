# Gaslight: Assassin's Creed Syndicate

Gaslight is the Pharos port for Assassin's Creed Syndicate (Ubisoft product 1875, `ACS.exe`,
AnvilNext 2.0, Direct3D 11 under DXVK). This document covers what was found, how each finding was
established, DLSS Super Resolution (SR, implemented in 0.1.0-dev.2), and the lab results
for frame generation and stereo.

Gaslight `0.1.0-dev.6` adds opt-in native HDR for mono Quiver streams.
Rayblaster lab r138 verified the stream geometry at 2868×1320 and 120 Hz.
The mod matched all five world passes in Whitechapel, and Gamescope
independently reported the FP16 scRGB swapchain and HDR output. The raw
Whitechapel frame peaked at 854.85 nits. The rendered Evie menu peaked
at 999.375 nits. HDR uses 203 nits for paper white and is available in
a dedicated profile with DLSS, frame generation and stereo disabled.
[Quiver HDR setup](ANVIL11_HDR.md)

Desktop HDR (`[hdr] desktop=1`, Sight **HDR on this monitor**; since
dev.12) gives Syndicate native HDR on a local HDR monitor of any size in Borderless, with DLSS
at any quality, DLAA or upscaling off. Framework lab runs r18–r24 (RTX 5070 Laptop, headless
gamescope HDR10, `seq4-evie`) measured it at 2560×1440 (Quality 1707×960, DLAA, off,
Performance with paper white 250 and peak 600) and 5120×1440 (Quality 3413×960): 0 DLSS
failures, world highlights to 981 nits, HUD white at 202.97 nits, and a clean SDR fallback with
the reason in the log on an SDR output. DLSS Frame Generation works in HDR since dev.17; stereo
and FSR stay SDR-only.
[Desktop HDR](ANVIL11_HDR.md#hdr-on-a-desktop-monitor)

SDR frame generation and stereo default to off.
`scripts/package-port syndicate -` builds the D3D11 proxy and includes the bundled
NVIDIA Super Resolution and Frame Generation libraries, the INI and the Quiver
options. The manifest names Ubisoft product 1875. Quiver's read-only plans verify
that route on Framework and Rayblaster. Quiver uses the product manifest for a
paired Steam copy when present. [Frame Generation](FRAME_GENERATION.md)

Phase 1 delivered:

- `src/ports/gaslight*.cpp`: a `d3d11.dll` proxy. It writes `gaslight.log`, reads `gaslight.ini`
  (options surface `gaslight`), answers the lab channel (`cfg`, `capture`) and contains a frame
  recorder for research.
- `dist/ports/syndicate-skip-intros`: a Quiver fix that hides the startup movies.
- These notes and the screenshots in `docs/img/gaslight-*.jpg`.

SR adds the shared engine `src/ports/anvil11_sr.cpp` (Gaslight's profile: `gaslight_profile.cpp`), the
`[upscaler]` options, the lab verb `sr` and `nvngx_dlss.dll` in the package
([DLSS Super Resolution](#dlss-super-resolution)). `gaslight_game.cpp` drives the game's own
settings code: live render scale, `[display]` and `[graphics]`
([The game's settings code](#the-games-settings-code), [Graphics options](#graphics-options)).
Lab-only verbs: `game` (the settings hooks' state) and `mem dump` / `mem read` (the memory dump
used for the static analysis).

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
  On 2026-12-12, runs r4-r14 there worked with the Ubisoft bridge (live).
  - They used `seq4-evie`, imported from rayblaster's fixture cache with `quiver lab fixture
    import`.
  - Getting to the world takes the same pad presses (A through the intros and title, A on
    Continue): about 70 s to the menu, then 40 s to the world.
  - Some runs exited with an Xlib GLX error (`BadAlloc`, `GLXBadContextState`) while three games
    shared the 8 GB GPU (docs/FSR.md, "Gaslight and Lumière").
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

## Cloth simulation rate

`[cloth] mode=render` (Sight: Graphics, "Cloth simulation") makes clothes follow the frame rate. It is live.

**The game (static, from the r25 memory dump).** MotionCloth is Origins's system (docs/ENGINE_NOTES.md,
"Cloth simulation rate"), at 0x1ae34a0 here. Each cloth steps with a fixed interval picked by its LOD:
1/30, 1/20, 1/15 or 1/10 s. The drawn cloth is not interpolated. One switch, byte +0x418 of the object
that 0x178ec60 returns, scales those intervals by `clamp(dt, 5 ms) * 30` when a frame is shorter than
1/30 s: 1, 1.5, 2 and 3 frames per step. The game sets it at startup from AC.ini
`[Options] FlexibleMotionSimulationFPS` (0x5be4; added by Ubisoft's patch 1.31, off without the key).
The cloth step is the only reader of the byte. Gaslight writes the byte, after checking the code that
reads it, and restores AC.ini's value for `mode=game`. No code or constant is patched.

**Measured** (lab r26, framework, `quiver lab call gaslight cloth probe N`, which records every cloth's
simulation time at each Present; Evie's two cloths, both LOD 0):

| Mode | Scene | fps | Frames with a new pose | Updates per second |
|---|---|---|---|---|
| game | idle | 60 | 50 % | 29.8 |
| game | idle | 144 | 21 % | 29.8 |
| game | walking | 200 | 14 % | 28.7 |
| render | idle | 91 | 98 % | 89.0 |
| render | walking | 99 | 99 % | 97.6 |
| render | walking | 136 | 99 % | 134.6 |

The remaining 1-2 % are frames without a step, followed by a frame with two. Not measured: other
characters' cloth (none was near), LOD 1-3, the CPU cost in a crowd, and frame rates above 200, where
the 5 ms floor applies.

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

**Why the page has no 32:9 entry** (live and logged, run r85, 5120×1440@240 under gamescope, SR
at DLAA so the mode list is passed through unchanged). The game asks DXGI for the mode list
(`GetDisplayModeList`, count then fill: at startup, and again from another thread when the
Display page opens, callers 0x1c6e177 and 0x1c6e1c8) and gets 78 modes: 39 sizes at 60 and 240 Hz, from
320×200 up to 1920×800, 2560×1080, 2560×1440 and **5120×1440**. The page's "Aspect ratio" row
cycles through exactly five classes, 4:3, 5:4, 16:10, 16:9 and 21:9, and each lists only the
modes of its shape: 21:9 lists 1920×800 and 2560×1080 (both about 2.4:1); refresh rates 60 Hz and
240 Hz. 5120×1440 (3.56:1) is in the list but belongs to no class, so it is never offered, and
while the game runs at it the page shows its fallback, 4:3 / 1024×768. A 3440×1440 display
(2.39:1) is listed under 21:9: the classes allow ±2 % around 2.370 (static, AspectClass at RVA
0x1ca7650; gamescope does not offer 3440×1440 to try it live).

**Selecting 32:9 anyway: `[display] resolution`** (live, r89 and r90). The page's filter can't be
changed:

- AspectClass's classes are constants in its code;
- its one other way out, a (100,100) class, needs the renderer's Surround/Eyefinity flag
  (renderer+0x958), which is set only by the NVAPI/AGS probes;
- patching the code is refused: the game's protection keeps its code pages read-only, and
  `VirtualProtect` fails with error 5 (live, r88). Gaslight does not work around it.

But the game resolves a mode from DisplayWidth/Height/RefreshRate against the output's full list,
not the page's (static: FindMode at RVA 0x1d72670 walks the output's modes; with no match it
takes the last). So `[display] resolution=5120x1440` (or `desktop`) asks for that mode through the
same path as the live render scale, and the game renders 32:9 natively, Hor+, with DLSS's scale on
top. Measured:

- r89: 5120×1440 → `2560x1440` (Quality, 1707×960 → 2560×1440) → `5120x1440` with `refresh=max`
  (mode 77, 240 Hz);
- r90: `desktop` → 5120×1440, at 0 DLSS failures throughout.

`desktop` means the desktop as Gaslight first saw it: once the game is in exclusive fullscreen,
the output reports the current mode (r89).

**Field of view.** `[camera] fov` and `distance` change it ([LUMIERE.md](LUMIERE.md#camera-distance)). As the game
has it, the world view is Hor+:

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

## The game's settings code

ACS.exe is VMProtect-packed: `.text` has no file data. With the user's permission, the unpacked
image was dumped from a running **lab** process and read statically:

- the dump: the lab verb `quiver lab call gaslight mem dump`, run r86, kept under `build/re/` and
  never committed;
- tools: `objdump`/rizin, function bounds from `.pdata`, cross-references with a small scanner.

The DRM and anti-tamper code was not analysed. Addresses are RVAs of the lab's build (Ubisoft
Connect, the one in `seq4-evie`). Gaslight checks the bytes at each one before use
(`gaslight_game.cpp`), and on a mismatch logs it and runs as without these hooks (render scale at
startup only, no graphics options). Everything in this section is **static** unless marked.

**The settings object.** One global object holds AC.ini `[Graphics]`. The getter at 0x1cb65e0 is
`lea rax, [0x716bf60]; ret`. Field offsets were read from the AC.ini writer at 0x1cbfc10, which
reads each field right before writing its key:

| Offset | AC.ini key | Offset | AC.ini key |
|---|---|---|---|
| +0x14 | DisplayNumber | +0x48 | CharacterQuality |
| +0x18 | (mode index; -1 = resolve from size and refresh) | +0x54 | SSAO |
| +0x28 | WindowMode (0 windowed, 1 borderless, 2 fullscreen) | +0x60 | AntiAliasingMode |
| +0x2c, +0x30, +0x34 | DisplayWidth, DisplayHeight, RefreshRate | +0x94 (byte) | VSync |
| +0x38 | EnvironmentQuality | +0x97, +0x9f, +0xa0, +0xa1 (bytes) | Fog, PostFX, Bloom, GlobalIllumination |
| +0x3c, +0x40, +0x44 | TextureQuality, ShadowQuality, ReflectionQuality | +0xa2 | the AC.ini path (UTF-16) |

The menus keep a "committed" copy at 0x716c860 (0x1ca7230 copies the object into it).

**How the menus apply settings.**

- **Options apply** (0x35e060):
  1. compares the object with the committed copy;
  2. raises the "apply" flag (0x716b056, set by 0x1cc0620);
  3. if the display changed (output, mode index or window mode), raises the "display changed"
     flag (0x716b054) and shows the keep-settings dialog;
  4. otherwise commits and writes AC.ini, and asks for a restart when TextureQuality changed or
     EnvironmentQuality changed to or from 4 (0x1cb9fd0).
- **A job of the game's own** (0x1cbc3d0): runs Settings::Apply (0x1ca7250) on the object when
  the apply flag is set, then clears the flag.
- **Settings::Apply**:
  1. pushes VSync, Stretching, SSAO, Bloom, AA (as an MSAA count), Fog and GI into the renderer
     (0x1cc3f50); the quality levels are read through the getter where they are used;
  2. rebuilds the Display page's list (0x1caa1a0);
  3. resolves the mode (0x1ca7aa0; with index -1, FindMode 0x1d72670 picks the last output mode
     of that size at or below that refresh);
  4. if "display changed" is set, posts `WM_APP` (0x8000) to the game's window.
- **The window procedure's handler** (0x1cbca50): `WM_APP` calls ChangeDisplayMode (0x1d5f600:
  ResizeTarget, SetFullscreenState, ResizeBuffers, ResizeTarget), commits and requests a save.
  On `WM_DISPLAYCHANGE` it only enumerates again.

Gaslight applies settings the same way: it writes the fields (and the committed copy) and raises
the flags. It calls no game code and patches none. Live posts of `WM_APP` with the object
re-applied the mode on the window thread without a crash (r86, before the code above existed).

**The Display page's list** (0x1caa1a0). It keeps modes **720 lines or taller** (`cmp r8d, 720`
at 0x1caa25f) whose shape AspectClass (0x1ca7650) accepts:

- 4:3, 5:4, 16:9, 16:10 and 21:9 (2.370), each within ±2 % (0x1d49740);
- otherwise the (100,100) Surround/Eyefinity class, if the renderer's multi-monitor probes set
  it.

It adds the desktop's own mode, with no height rule, if its shape has a class. Labels are
`"%d:%d"`. This is the [Smallest render size](#smallest-render-size) rule. Neither filter can be
changed ([Wide and tall displays](#wide-and-tall-displays)).

## Graphics options

`gaslight.ini [graphics]` and `[display]`, Options pages "Graphics" and "Display". Every key
defaults to `game`, which leaves the value to the game. A set value is written into the game's
settings object and its committed copy, the "apply" flag is raised, and the value is written to
AC.ini, so the game's menu shows it and the next start keeps it. Levels and labels are those of
the game's Graphics page (live, r88, cycled with the pad; [menu](img/gaslight-graphics-menu.jpg)):

| Key | AC.ini | Values | Applies | How established |
|---|---|---|---|---|
| `environment` | EnvironmentQuality | 0 Low, 1 Medium, 2 High, 3 Very High, 4 Ultra High | restart (the game's own rule: to or from Ultra High) | static rule; labels live |
| `texture` | TextureQuality | 0 Low, 1 Medium, 2 High | restart (the game asks for one) | static rule; the game's restart dialog live (r88) |
| `shadow` | ShadowQuality | 0 Low, 1 Medium, 2 High, 3 PCSS, 4 PCSS Ultra | live | screenshots 4/0/4 (r88): [cast shadows gone at 0](img/gaslight-live-shadow-4-vs-0.jpg) |
| `ssao` | SSAO | 0 Off, 1 SSAO, 2 HBAO+, 3 HBAO+ Ultra | live | applied (r88); the visible change is small |
| `antialiasing` | AntiAliasingMode | 0 Off, 1 FXAA, 2 MSAA 2x + FXAA, 3 MSAA 4x + FXAA | live; off while DLSS runs | r88, r90 |
| `reflection`, `character` | ReflectionQuality, CharacterQuality | 0 Low, 1 Medium, 2 High | live (applied, no clear visible change) | r88; not on the game's menu |
| `bloom`, `fog`, `postfx`, `gi` | Bloom, Fog, PostFX, GlobalIllumination | 0 off, 1 on | live | r88: [fog off](img/gaslight-live-fog-1-vs-0.jpg) is obvious, the others subtle; not on the game's menu |
| `vsync` | VSync | 0 off, 1 on | live (pushed by Settings::Apply) | applied (r89); no frame-rate difference under gamescope at 135 fps on 240 Hz |
| `window_mode` | WindowMode | 0 windowed, 1 borderless, 2 fullscreen | live (re-applies the mode) | r88: 2 → 1 → 2; borderless renders at the desktop size |
| `[display] resolution` | DisplayWidth/Height | `game`, `desktop`, `WxH` (an output mode) | live | r89, r90 ([Wide and tall displays](#wide-and-tall-displays)) |
| `[display] refresh` | RefreshRate | `game`, `max`, Hz | live | r89 (60, then max → 240) |

The A/B screenshots were taken about 4 s apart, with NPCs walking. "Subtle" means the difference
between them was no larger than between two shots with the same setting.

**Anti-aliasing while DLSS runs** (`[upscaler] game_aa_off`, default 1). While DLSS is enabled,
Gaslight sets the game's AA to Off in the object and the committed copy, and gives the previous
value back when DLSS is switched off (`enabled=0`). Tested in r88:

- `antialiasing=2` became 0 at once;
- `enabled=0` gave back 2, and `enabled=1` took it away again;
- an FXAA picked on the game's own menu was also caught and switched off.

AC.ini keeps the person's value. The game rewrites AC.ini from its object when its menus apply
something, with AA off, so Gaslight checks the file every 300 frames and writes the value back
(r90: the game's write simulated, `AntiAliasingMode=0` was set back to 2 within the check).
`game_aa_off=0` leaves AA alone, as before.

Settings are read at each config reload and applied once the game has resolved its startup mode
(frame 120, mode index set) and has nothing of its own pending.

## The frame (1280×720, anti-aliasing off unless stated)

The frame was traced in captures `aaoff-a` (4 frames, AA off), `msaa4-a` (3 frames, MSAA4x +
FXAA), `pause-a` (pause menu) and `w16-a` (2560×1600) (measured).

### Structure

The render thread works mainly through **33 deferred contexts**, all created at startup. Each
frame has about 60 `ExecuteCommandList` calls and ~10,000 `DrawIndexedInstancedIndirect` calls
from GPU-driven batches with compute culling (`1f354a43`, `3b8597d6` and others). There are also
a few hundred immediate-context draws and dispatches (measured).

The proxy stores each recognized pixel shader's pass on the D3D11 shader
object. A DXVK 3.1.1 fixture created 12 simultaneous shaders with identical
captured composite bytecode. Each had a different COM address. The former
four-slot registry missed eight. After release, DXVK also reused addresses
for shaders with different passes. The two port DLLs correctly classified
all 3,546 creations, including 2,163 cross-role address reuses. A normal
launch keeps the runtime shader tags. Only a trace-enabled launch retains
bytecode for export.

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
  and the temporal resolve uses those flags to drop history (static). The live coverage is
  measured below.
- **No per-object motion exists.** In MSAA modes the vectors are drawn per sample (`217208ec` …)
  and `d7d55cc3` takes sample 0. No other pass writes motion (measured over all four captures).
  Walking NPCs, carriages, horses, boats and cloth get camera motion only.

With AA off, nothing reads the target (measured).

#### Lab capture of the history flags

In the archived single-sample gameplay traces `aaoff-a` and `w16-a`, all six frames record the
three motion draws into one render-sized target in the same deferred list, before the UI
composite. Neither archived pause frame has those draws. Disassembly of the native temporal
resolve `68037cba71c0b9fc` shows that it reduces history using the B and A channels.

With single-sample rendering, set `[upscaler] dump_motion_flags=1` in the lab and use
`quiver lab call gaslight sr dump`. A matched dump writes `sr-motion-scene-fN.ppm` before the
UI composite and `sr-motion-flags-fN.ppm` for the same frame. Red shows B ≥ 0.5 and green shows
A > 0. An incomplete, repeated, or mismatched motion list cannot supply a dump. This is a
readback for inspection. The DLSS 310.9.16 programming guide (§3.15) limits its bias-current-color
input to legacy preset F, so current SR models still use the existing camera vectors.

In Rayblaster lab `gaslight` r96 (`6763e8d`, Sequence 4 in The Strand), both images in each
matched pair were 853×480. A > 0 covered 6.08% of pixels with Evie idle (f6592), 8.12% while
she walked (f7630), and 10.18% with an approaching carriage (f18966). The same-frame overlays
show coverage on Evie, pedestrians, and the horse, wheels, carriage body and driver. Some
stationary doorway trim was also flagged. B ≥ 0.5 covered zero pixels in those three measured
frames. The live Continue menu skipped the dump on f4255 because it had no matched motion list.

The `aaoff-a` DXBC gives a lead for rigid object motion. Vertex shaders `f9aa3a6b5d91f0ee`
and `21952a827b061c57` decode a source instance from `v0.x`, then use `cb9[0].y` and that
index to fetch records in VS `t19`. Those records locate the affine transform in `t19` and the
packed geometry in `t53`. Compute shader `90c476ee9c5a96d4` preserves the source index during culling
compaction. Add the two VS hashes to the trace's `cbwatch.txt` to include the higher VS resource
slots. A matched moving-carriage capture must establish that the source index and mesh match
across frames before using the previous transform for DLSS motion.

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

Rayblaster r109 lost the gameplay HUD and pause labels in both packed eyes. The initial
per-draw camera restore matched shader pairs from the Sequence 4 and pause traces. In r116
the minimap, weapon indicator and LB prompt were visible in both native 0 mm replay eyes
and disappeared in both 64 mm eyes. The same 2× UI target had 36,612 nonblack pixels in
mono and zero in stereo before composition. All 184 captured HUD draws in each trace
read VS b2. In mono this was the native 656-byte camera at the origin facing +Y. In
stereo it was a 768-byte copy of the previous world camera near (−604, 290, 26).

The native HUD upload has zero origins in rows 0 and 22, the same fixed eight view and
inverse-view rows as Unity, and unit exposure in row 35 (r116 constant-buffer dumps).
On an immediate upload with that signature, the renderer rebinds the original buffer in
each VS, PS or CS slot that still holds a private stereo copy of that same resource.
Replay records the binding at the same position. A subsequent world camera bind takes
the ordinary stereo path. The existing per-draw restore also remains available.

### Translucent HUD in generated stereo frames

Archived Syndicate `aaoff-a`, `w16-a`, and `pause-a` draws and Unity
`r17-cap-002`, `r26-cap-001`, and `r31-cap-001` draws use the same
`72080aafa0b724ff` pixel shader. Its disassembly averages the two RGBA8 UNORM
input samples. The traced blend is `ONE, INV_SRC_ALPHA, ADD` for RGB (static
and archived GPU traces).

A standalone Framework RTX 5070 NGX replay used the two native 1280×720 eye
images from Syndicate r102 with a controlled 16 px/frame synthetic pan and a
fixed translucent objective panel. At 5×, compared with exact composition over
the corresponding separately generated clean image, the translucent test
pixels had 3.36–6.67 code values of mean absolute RGB error with the current
HUDless input. Adding either explicit NGX UI alpha or premultiplied RGBA
changed that to 3.33–6.49. The two explicit modes produced identical images.
Repeating the scene without motion gave 0.001–0.003 code values of panel error
(measured bench, using static frames and synthetic motion).

The disposable-lab option `[fg] recompose_hud=1` lets both ports generate from
their matching HUDless eye images. It snapshots both native MSAA UI samples
and runs the original UI shader and blend state on each generated eye. This
keeps the two samples at their original precision until blending. In a fitted
view, both final copies must identify the same integer-aligned active rectangle
and each UI texture must match its size exactly. Other rectangles and missing,
repeated or unqualified composites use the existing path. The option is off by
default and is read only in the disposable lab. The overlay uses the current
real frame's projected UI in each eye for all generated indices.

A D3D11 DXVK control ran the archived `72080aafa0b724ff` shader on both clean
NGX-generated eye images, with the synthetic panel held in two RGBA8 samples.
Full 1280×720 and off-centre 1040×576 outputs in RGBA8 and BGRA8 matched an
independent direct two-sample blend in every channel. The bypass control and
the pixels outside the fitted region were unchanged. This measures the
composite on test inputs. In-game admission of the overlay and moving
projected markers still need live verification.

## DLSS Super Resolution

**FSR 3.1.** The shared anvil11 engine also has AMD FSR 3.1 upscaling and frame generation. The
keys are `[upscaler] backend=auto|dlss|fsr` (live), `fsr_sharpness`, `fsr_fp16` and `[fg]
backend=auto|dlss|fsr`, on the Options page "Upscaling and frame generation".

On framework (r5-r14, 2026-12-12), the following was measured:

- FSR Quality, Balanced and Performance at 1280x800 and 1920x800 render at FSR's ratios.
- Backends switch live.
- FSR FG paces 30 + 30 = 60 presents/s.
- A simulated AMD adapter picks FSR for both without loading NGX.
- DLSS SR and DLSS-G are unchanged on defaults.

FSR needs Microsoft's d3dcompiler_47.dll, which Syndicate doesn't ship. Proton's builtin can't
compile FSR's shaders, so the game then keeps its own rendering. The runs, timings and limits are
in [FSR.md, "Gaslight and Lumière"](FSR.md#gaslight-and-lumière-anvil11).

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
   r12, fixed in r13). The render scale takes effect when the game picks its mode: at startup, and since dev.5
   also during play, when Gaslight asks for it ([Live render scale](#live-render-scale)).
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

### Which device owns the renderer

The two D3D11 ports establish their mode mapping when the first device is created. Shader and
deferred-context hooks observe each device at creation. A rendering back-buffer request on an
unowned, top-level game window selects the swapchain, and the swapchain supplies the device and
immediate context. This lets SR prepare its private target before returning a buffer to the
game. A later chain on the same device can replace the game chain on that window. Auxiliary
windows and other devices retain their native buffers and presentations. The window subclass
keeps its original procedure on the individual window. These are the source-level ownership
rules in `src/ports/anvil11.cpp` and `src/ports/anvil11_trace.cpp`.

Measured with the synthetic Win32/DXGI fixture on Framework's RTX 5070 under Proton/DXVK. Before
the fix, both ports returned the idle probe device's texture to the game with the probe first.
With the probe second, its 296×172 chain received a 197×115 texture on the game device and a
message sent to the game window reached the probe's original window procedure. All six cases
passed in each fixed port, including a separate visible idle chain, an auxiliary chain that
renders and presents before and after the game's first Present, and a same-window replacement
using `CreateSwapChainForHwnd` and `Present1`. The four display modes learned before the game
chain still topped out at 853×480. The auxiliary targets stayed 296×172. The SR, stereo recorder
and legacy Present FG attachment receipts all named the game device or its immediate context.
The deferred draw trace contained the game's clears across interleaved auxiliary Presents.

The ownership change exposed an early borderless sizing mismatch. In the AMD Wayland fixture,
the frozen `a3ef699` build reported the monitor dimensions to the first size queries and then
supplied a smaller Quality texture on the first `GetBuffer`. The corner HUD was cropped on the
first frame in both ports. For an observed, monitor-filling borderless window with matching native
swapchain dimensions, the game-facing queries now use the same effective render scale as the
render texture. The hint records geometry on the window. Ownership and subclassing still begin
with a rendering buffer request or a real Present.

The repaired fixture read `GetClientRect`, `GetDesc` and `GetDesc1` before `GetBuffer`. They all
reported 1280×720 on a 1920×1080 Syndicate surface and 1912×880 on a 2868×1320 Unity surface. The
original window procedure was still installed during those queries. In both cases the first
frame's corner marker reached the physical corner. Native-size, client-size and zero-size
resizes, a decorated window, and entry to and exit from exclusive fullscreen were also measured.
When the 1920×1080 fixture echoed its 1280×720 logical size into `ResizeBuffers` before requesting
the first buffer, the initially planned path supplied an 853×480 render texture. The fix now
keeps the native output buffers for that exact early request so the game receives 1280×720.
On the phone-sized fixture, a synthetic mode list raised the effective scale from 0.667 to 1.0
and all three early queries then agreed with the 2868×1320 texture.

To reproduce, cross-compile `tools/gaslight/device_owner_fixture.cpp` with
`x86_64-w64-mingw32-g++ -std=c++20 -Os -static` and `-ld3d11 -ldxgi`. In a disposable 60 Hz
Wine/Proton display and prefix, place a copy of the synthetic executable named `ACS.exe` or
`ACU.exe` by the matching port's proxy. Set SR to Quality, `[upscaler] min_mode_h=0`, `[trace]
enabled=on`, `[stereo] mode=sbs` and `[fg] enabled=1`. Keep `_nvngx` and `nvngx` disabled in this
isolated ownership test. Run each case in a separate process with `first-bare`,
`first-visible-idle`, `first-aux`, `second-aux`, `second-aux-before-present` or
`second-aux-modern-replace`. Compare the device and context pointers, buffer sizes and window
message results in `fixture-results.txt` with the port log. This tests attachment and routing.
Actual game startup, live scene reconstruction and FG still need in-game acceptance.

### Live render scale

`quality` and `scale` apply while the game runs, in fullscreen, through the game's own display-mode
path ([The game's settings code](#the-games-settings-code)). A change in `gaslight.ini` is read at
the next config reload (every 64 presents). Gaslight then posts a message of its own to the game's
window, so the switch starts on the window thread, where the game handles display changes itself.
That handler:

1. makes the game enumerate the display modes again, by sending its window procedure the
   `WM_DISPLAYCHANGE` it handles (the new list is shown at the new scale);
2. writes the shown size of the current real mode into the game's settings object
   (DisplayWidth/Height) and sets its mode index to -1 ("resolve from the size"); the engine
   also enters that size in the newest mode list itself, since Unity does not enumerate again
   (docs/LUMIERE.md, "Graphics options"; for Syndicate it is the entry step 1 already made);
3. raises the game's two flags, "display changed" and "apply settings".

The game's own job then runs Settings::Apply, which resolves the mode and posts `WM_APP` to the
window. The window's handler switches the mode (ResizeTarget, SetFullscreenState,
ResizeBuffers), as its Display page does. Gaslight's ResizeBuffers hook maps the shown size back
to the real one, and the DLSS feature is recreated at the next Present. While the game has a
display change of its own pending, Gaslight asks again 30 frames later. Gaslight never calls a
game function.

Measured (runs and gaslight.log; DLSS evaluations counted between config changes, UI composited
at the display size in every screenshot):

| Display | Sequence (live, in the world unless stated) | Result |
|---|---|---|
| 1920×1080@60 | Quality → Performance (main menu) → DLAA → custom 0.75 → Ultra Performance → Quality | each switch about 15 ms from the request to ResizeBuffers; feature 58–107 ms (one 1,464 ms); 0 failures in 27,000 frames (r88) |
| 5120×1440@240 | Ultra Performance at start (raised to 0.5) → Quality → Performance → DLAA → 0.75 → Ultra Performance (0.5 again) → Quality | 0 failures in 42,600 frames (r89) |
| 5120×1440@240 | Performance → Balanced → Quality, two changes inside one reload (the first was dropped) | 0 failures; Balanced is 2970×835 (r90, r91) |

[32:9 at Balanced, switched live](img/gaslight-live-32x9-balanced.jpg).

- **First use of a size.** The first DLSS feature at a size the driver hasn't built before can
  hold the game for up to about 11 s (3413×960 in r89: 10.8 s; the same size later in the run:
  83 ms). The private startup warmup covers the startup size. A later size change creates its new
  feature on the rendering device at a Present.
- **A bug the live tests found**, which also affected the start-up: at some render sizes the
  game's clip-to-UV row is 0.49999997, not 0.5 (2970×835, Balanced on 5120×1440). The
  main-camera test compared it exactly, so the camera was not recognised and DLSS fell back to
  the bilinear scale (r90: DLSS evaluations stopped and the spatial count rose; found from a
  capture). It now allows 1e-5. Balanced on 5120×1440 ran DLSS from the start in r91.
- **Borderless (`WindowMode=1`)**. The game used the desktop's full render size in r19 and r88.
  The shared port now checks that the windowed swapchain belongs to the unframed game window
  covering its monitor. A resize to that monitor size or its scaled mode keeps the DXGI buffers
  native and uses the configured render size for the game-facing client and buffer.

  In a private GE-Proton11-12-hypxr/DXVK fixture at 1920×1080 and Quality, the earlier build
  gave the app a 1920×1080 client and a 1280×720 texture at startup. Its synthetic corner HUD
  was clipped, then a `ResizeBuffers(1920,1080)` call raised the render texture to 1920×1080.
  The fixed build uses 1280×720 for the client and render texture at startup, on either native
  or scaled resize request, and on returning from exclusive fullscreen. The physical DXVK buffers
  stay 1920×1080 and the corner HUD reaches the bottom-right pixel. The decorated client and the
  exclusive render sizes match the earlier fixture. The fixture used spatial scaling on AMD.
  Syndicate gameplay and generated frames in borderless still need a live check.
- **Focus loss and return.** The game re-applies the mode it already has; the shown→real mapping
  keeps the mode the game last resized to (static; see the r19 notes below).
- **When DLSS is unavailable.** The shared renderer uses DXVK's physical adapter vendor when
  available, with DXGI as the fallback. In an isolated native-Wayland fixture, DXVK gave the
  AMD Radeon 890M NVIDIA's DXGI vendor ID under `ACS.exe`. Both port DLLs skipped NGX and FG
  on the physical AMD device. NVIDIA FG admission uses the adapter check independently of SR.
  Only adapter admission, NGX initialization or the driver capability check can make SR
  unavailable for the process (`sr` reports `ngx_state=3`). With NGX ready (`ngx_state=2`),
  feature creation failures are logged for the attempted size, preset and eye. A new feature
  key allows another creation attempt. Evaluation failures are logged for the eye and frame and leave
  later evaluations eligible. Those two paths leave the selected adapter and mode intact
  (source inspection of the shared SR state transitions).
  With a verified game mode callback, the fallback can advertise a native mode while continuing
  to expose the existing spatial buffer to the game. A synthetic Gaslight callback returned busy,
  accepted the retry, then delayed the real `ResizeBuffers` call by 12 frames. The DXGI mode
  catalogue already offered 640×360. `GetClientRect`, `GetDesc` and `GetBuffer` all kept 320×180
  until the resize succeeded, then all returned 640×360. An injected DXGI resize error preserved
  the existing buffer identity. The displayed RGB remained the same throughout the comparison.
  The window thread retries a busy callback. Once the engine has accepted the mode request,
  a rejected DXGI resize keeps the spatial render extent and logs that it is waiting for the
  game's next display change. The accepted engine settings change may still be in progress.
  In a separate native-Wayland control, the 640×360 physical HWND stayed the same while the
  raw DXGI carrier alternated between 1280×360 and 640×360. The previous build misreported
  the logical client in 52 of 64 samples. With the client keyed to the private eye, the three
  game-facing APIs agreed in all 64 samples, including both carrier states. An injected resize
  error at frame 231 kept the private buffer until the game-driven native resize at frame 331.
  Live behavior on AMD remains unmeasured.
- **Unverified**: the scale floor on a live change on a desktop of an unknown shape. Only the
  5120×1440 floor was tested live: Ultra Performance was raised to 0.5, as at startup. Real
  desktops outside gamescope were not tried.

Earlier notes (r19, before the settings code was read). Posting `WM_DISPLAYCHANGE` alone makes the
game enumerate again but apply nothing. `WM_SIZE`, `WM_ACTIVATE` and `WM_SETFOCUS` do nothing.
Focus loss and return re-apply the same mode. The Display page lists modes from a separate
enumeration, done once when the title gives way to the main menu. The lab verb
`sr poke <message>` remains for experiments.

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
boundary on 2868×1320). The code confirms it (static, from the memory dump): the Display page's
list keeps modes at least 720 lines tall whose shape is one of five classes, and adds the desktop's
own mode only if its shape is in a class
([The game's settings code](#the-games-settings-code)). That the exit follows from an empty
list is inferred.
32:9 is not one it knows: rayblaster's own 5120×1440 display exits at Ultra Performance too.

**Guard** (`anvil11_sr.cpp`, `scale_floor`). Each time the game is shown a mode list, Gaslight
reads the real desktop size. If its aspect is not 16:9, 16:10, 4:3, 5:4, 64:27, 43:18 or 12:5
(the shapes measured above, ±1.5 %), the render scale is raised
until the tallest 4:3/5:4/16:9/16:10 mode is shown `min_mode_h` (720) lines tall, and the log says
so: `sr: render scale 0.333 is too small for a 2868x1320 desktop: … rendering at 0.600 instead`.
Verified: Ultra Performance on 2868×1320 fullscreen ran at 0.600 (1721×792), into the world with
3,207 DLSS evaluations and 0 failures (r51); Performance windowed ran at 0.600 with the window at
the real 2868×1320 (r66); Ultra Performance on 5120×1440 ran at 0.500 (2560×720), into the
world with 3,212 evaluations and 0 failures (r75, and r76 with the same inputs as r74), and
again with the game hooks in (r89: 2560×720 from the start). At the time of these runs a live change could not reach the mode pick (the scale was read once,
above), so it cannot trigger the exit. A live change keeps the floor too (r89).
`min_mode_h=0` (hidden key) turns the guard off.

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
| `quality` | quality | dlaa, quality (0.667), balanced (0.58), performance (0.5), ultra_performance (0.333); live in fullscreen ([Live render scale](#live-render-scale)). On a desktop of an unusual shape small scales are raised ([Smallest render size](#smallest-render-size)) |
| `scale` | 0 | a custom scale 0.33–1 instead of `quality`; live |
| `game_aa_off` | 1 | the game's anti-aliasing is off while DLSS is on ([Graphics options](#graphics-options)) |
| `preset` | default | default, K, L, M; live (recreates the feature) |
| `compare` | 0 | the left half shows the bilinear scale, with an orange divider ([compare](img/gaslight-sr-compare-mode.jpg)) |

Hidden keys: `jitter` (0 turns the jitter off), `jitter_x`/`jitter_y` (sign multipliers),
`min_mode_h` (720; 0 turns the smallest-render-size guard off). The lab verb `quiver lab call gaslight sr` returns the state and counters (render
and display size, feature, last NGX result, jitter, lag, DLSS evaluations and failures, UI
redirects, camera uploads seen and jittered, GPU time, the configured scale and its floor).

**Inert when off** (measured, run r14): with `enabled=0` the modes are passed through unscaled,
the game renders at the display size, no texture of ours is created and no upload is changed.
The hooks themselves stay installed (they are the recorder's), so F10 can still start DLAA.

**AA.** DLSS expects the game's AA off. With MSAA modes the game jitters its own projection and
runs its temporal resolve, which would fight DLSS's jitter. With the game's AA on, DLSS does not
run: at DLAA the frame is then entirely the game's, and at smaller scales it is scaled
bilinearly ([Start-up and flicker](#start-up-and-flicker)). `game_aa_off=1` (the default) now
switches the game's AA off while DLSS is enabled ([Graphics options](#graphics-options)).

The lab verb `quiver lab call gaslight sr probe on|off` turns on a **flicker probe**: every
Present, the back buffer is reduced on the GPU to 64×36 tile brightness means and read back a few
frames later; a frame in which at least two tiles jump by more than 0.03 and come back the next
frame is logged (`probe: frame N flickers: …`) with what SR did in it (composites taken or left to
the game, final copies, present blits, DLSS, the threads). It only reads; `quiver lab call
gaslight sr probe` returns its counters.

The two ports publish a complete settings snapshot when the ini reloads. An SR
worker that is reading the preset can finish with that version while the render
thread applies new settings. A threaded test of the shared production parser
alternated Quality with 2× FG and Ultra Performance with 6× FG across 500 reloads.
All 4,000 reader checks retained the previous pair until their next settings read,
then observed the new pair. The same test against the earlier parser observed
the new settings through all 4,000 outstanding references. The test supplies
the ini values in memory.

### Start-up and flicker

Reported on 0.1.0-dev.3 (the person's run: rayblaster, 5120×1440@240 exclusive fullscreen,
`quality=dlaa`): (a) random flicker in the main menu with the game's AA on (MSAA4x + FXAA,
`AntiAliasingMode=3`), and (b) severe flicker for about ten seconds after switching the game's
AA off.

**(b): a 15 s stall** (measured). dev.3 initialised NGX and created the DLSS feature in the first
frame DLSS could run, inside the game's composite on its render thread. The person's log:
`D3D11_Init_Ext` 6.07 s, then `CreateFeature` 8.93 s, and no Present in between. Reproduced in
the lab with dev.3 (r79, the same settings at 60 Hz): Init_Ext 6.1 s, CreateFeature 9.0 s, and
screenshots taken during it were identical (difference 0.0), so the game showed nothing new for
15 s. Earlier runs timed the same pair at 5.8–6.7 s and 8.3–9.7 s with cold driver caches (r13,
r17, r18, r19, r51) and at 0.35 s and 0.02 s with warm ones (r76). What the person saw as
flicker is the display while a fullscreen game stops presenting (inferred: the stall is
measured, the screen's behaviour during it was not reproduced under gamescope). The time is the
driver building DLSS's GPU code: a cold `CreateFeature` took 9.3 s and a warm one 91–97 ms (r82,
r81), and the cache lives on disk (`~/.nv` in the lab, emptied when the container restarts).

Gaslight and Lumière preheat NGX off the rendering thread in `anvil11_sr.cpp` (static).

1. With SR enabled, the worker creates one private D3D11 device and builds a transient DLSS
   feature for the startup render size, display size and preset. It releases the feature and
   parameter maps immediately and holds the device and its NGX registration for the process lifetime.
2. The worker initializes NGX on the rendering device. Only this initialization publishes
   readiness and permits ordinary SR parameter allocation. If the SDK lacks DLSS support, the
   port uses spatial scaling.
3. A Present creates the real DLSS feature on the rendering device's immediate context.
   The SDK requires an immediate D3D11 context, and r80 measured `PlatformError` with a deferred context.

The r84 measurements below used the earlier temporary-device teardown. On the RTX 5070 Laptop
with NVIDIA 620.85.2 and Proton, that teardown invalidated another initialized D3D11 client.
Both candidate ports kept the unrelated client's DLSS evaluation working, recreated the rendering
device's feature and kept the registration count constant through four settings toggles in the
isolated 640×360 control. Holding the device added 56.4 MiB of settled process-local GPU memory
per port relative to the direct control, measured through DXGI. With no vendor DLSS DLL, both
unmodified candidates presented a scaled colour target in the compositor from a 320×180 game
back buffer. Cold start responsiveness and retained memory at other sizes remain unmeasured
in a live game.

The shared Anvil ports check the selected D3D11 device before starting NGX. On DXVK the Vulkan
physical vendor takes precedence over the advertised DXGI vendor. The AMD 890M Wayland fixture
reported real vendor 1002 even when the Syndicate compatibility profile advertised 10de, skipped
both NGX initialization calls, and continued showing its scaled image. A terminal failure releases
the SR-specific AA override and requests native scale through the existing window-thread apply
path after startup settles. Existing render targets stay usable while a mode change is pending.
A synthetic busy-mode control verified the retry and native resize with unchanged displayed
pixels. The signature-checked game settings hooks remain necessary for applying a mode change in either
game.

| | NGX init | feature creation | game thread blocked |
|---|---|---|---|
| dev.3, cold (r79) | 6.1 s, render thread | 9.0 s, render thread | 15 s at the AA switch |
| NGX on a thread, feature at Present, cold (r82) | 6.8 s, own thread | 9.3 s at a Present (movies) | 9.3 s in the movies |
| same, warm (r81) | 0.39 s, own thread | 97 ms at a Present | 97 ms |
| warm-up on a private device, cold (r84) | 6.6 s + 10.5 s warm-up, then 0.36 s; own thread | 91 ms at a Present (frame 893) | 91 ms |

In r84 (cold, after a container restart) the game presented throughout: the longest Present
gap in each 10 s stats line was 74, 96 and 64 ms in three of the first four lines (the movies;
no vanilla baseline for them) and 20–22 ms after that, and
switching AA off in Options → Graphics started DLSS in the next frame (first evaluate, longest
frame 19.5 ms in that window; dev.3 at the same step: 15 s). A single-threaded device
(`D3D11_CREATE_DEVICE_SINGLETHREADED`, not what Syndicate creates) initialises on the game's
thread as before. Before NGX is ready, frames are the game's own at DLAA and bilinear below it.

**(a): AA on at DLAA.** In dev.3 every frame then went through Gaslight's path although DLSS
could not run: the scene was copied into Gaslight's output, the game's UI composite redirected
onto it and the final copy redirected to read it. With the probe on, dev.3 and vanilla
(`enabled=0`) at 60 Hz both showed the same recurring two-tile alternation in the menu (tiles
29,30/31, the game's own) and no flicker that only dev.3 had (measured, r78 and r79). One real
fault was found: the startup movies composite straight into the real back buffer, which has no
shader view, and dev.3 took that composite and lost it (about 2,300 frames with composites but
no copies; r78). The person's frame rate (120–175 fps, uncapped) was not reproduced: the lab's
DLAA runs held 60 fps even at 240 Hz with VSync off, so a race that only shows at high frame
rates cannot be ruled out. The fix removes the path rather than the symptom: at the display size
(DLAA) Gaslight no longer takes the composite or the final copy. When DLSS runs, its output is
copied over the scene and the game composites and copies as usual; when it cannot run, nothing
of Gaslight's touches the frame (`composites N (left to the game K)` in the stats line). A
composite into a target without a shader view is always left to the game. Measured: with AA on,
r81 left all 10,200 frames to the game through the movies, the title and the menu; after AA off, r81 and r84 ran DLSS on every
frame (600 per 10 s, 0 failures). The probe's flags after the fix are the same kinds as vanilla:
movie fades, menu text changes, and one frame of 14 tiles at the moment AA is applied, which
vanilla shows too (r81 `enabled=0`: 14 tiles at its AA switch; r84 with DLSS: 14 tiles).
Below the display size (Quality etc.) the game's back buffer is Gaslight's, so the path stays;
r83 (Quality, 5120×1440@240, about 235 fps) ran 22,000 DLSS frames with no probe flags outside
the movies.

### Not verified

- Mouse aiming and menu hit testing in the game at R (the game lab runs used the pad only).
- The Display options page with SR on: it lists the scaled modes. Applying a resolution change
  there was not tried. The updated borderless route has a synthetic test. The earlier r19 and r88
  title tests used the desktop-sized render in borderless.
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
- Flicker (a) at the person's uncapped 120–175 fps with DLAA and AA on (the lab held 60 fps
  there); the fix makes those frames the game's own, which was measured only at 60 fps.
- The display's behaviour during a long stall in exclusive fullscreen outside gamescope.
- The cache warm-up on other drivers, GPUs and on Windows (only rayblaster's 5090 under Proton);
  how long the person's driver cache survives between launches.

### Mouse coordinates (isolated Proton/DXVK test)

The actual Gaslight proxy on a synthetic 1600×1000 window reported native client and mouse
coordinates at 50% scale, with an 800×500 render surface. On a dedicated 2560×720 Quiver SBS
carrier at the same scale, `WM_SIZE` reported the 640×360 logical eye, while native rectangle and
mouse queries still returned carrier coordinates. The shared fix aligns those paths on a dedicated
SBS carrier. Quiver's stream client sends the displayed eye's pointer into the left half of the
host frame. A host pointer over either half uses the point within that eye, as Sight does. The
same visible control at host `(480, 270)` or `(1760, 270)` therefore maps to game `(240, 135)` at
50% scale. A game-to-host cursor conversion chooses the left-eye position. Touch SDK actions send
their point with the action and do not pass through these Win32 conversions. Ordinary mono retains
native window units. Real menus and aiming remain to be checked in-game.

### Next steps (SR)

1. **Moving objects:** confirm stable rigid instance identities across adjacent frames of a
   carriage and recover previous transforms for those surfaces. Compare the resulting object
   motion at presets K/L/M against the camera-only baseline.
2. **Mouse and the Display page** at R on a real desktop.
3. **Warm the driver's cache for a new size** before a live switch, if the first-use stall
   ([Live render scale](#live-render-scale)) shows up on real systems.


## Frame Generation

The experimental `[fg] enabled=1` path uses the shared DLSS-G D3D12 backend. It is off by
default. It presents inline on the game's native NVIDIA SDR RGBA8 or BGRA8 swapchain. The options
select 2× through 6× or Automatic, within the driver's limits. Automatic uses the requested multiplier
range, measured frame rate and display refresh or explicit target rate. For a qualified
side-by-side frame the backend interpolates the left and right eyes with separate NGX
histories. It packs and displays a generated pair only after both eyes with the same
interpolation index are complete.
[Frame Generation](FRAME_GENERATION.md)

By code inspection, the input is DLSS's display-sized result copied just before UI composition,
the full-size reversed device-depth copy from the identified depth pass, and SR's camera-reprojected
motion vectors. The hook requires the depth pass to have been submitted in the same frame, a
successful non-reset DLSS evaluation, and a matching final copy. Comparison mode, cropped views
without a matching viewport and frames without the required inputs use the game's current frame. The first complete frame
after a gap seeds DLSS-G history without showing an intermediate frame.
In stereo, the per-eye snapshots are copied immediately after each eye's DLSS evaluation.
The final eye colours come from the matching packed frame. If either snapshot is missing,
the rendered pair is presented directly.

The HUD-less input uses the physical eye's colour format. A typed shader read and write preserves
the colour channels when converting RGBA to BGRA. On Framework's RTX 5070 Laptop, the D3D11 check
preserved all four channels of asymmetric swatches at 1280×720 and during fitted 520×288 to
1040×576 enlargement. The BGRA D3D11–D3D12 shared texture round trip matched all 32,768 pixels.
DLSS-G 310.9.16 generated ordered images in a 3× 1280×720 mono test and a 5× 1040×576 paired test,
with zero channel error on static swatches in all ten generated images.

Up to dev.20 the D3D12 worker waited for a qualified frame before initialising. Since dev.21 it starts during the
logos, after DLSS's own start (docs/FRAME_GENERATION.md, "A start that doesn't end", which also explains the stalls
below). In the launch lab,
initialising during the logo coincided with a stall at frame 301 after a live resolution change
(Rayblaster r100). With the display mode set before startup, the same earlier build reached FG
initialisation successfully (r101). Later startup runs reached D3D12 device creation and then
stalled before NGX init returned, including a run with no other GPU client (r108). The worker
serializes NGX bootstrap against D3D11 feature operations. The render thread uses its existing
spatial or native path whenever the gate is occupied. This path leaves real presents with DXGI
and counts those that successfully return while NGX is still starting.

This revision synthesizes vectors from the camera and depth. NPCs and vehicles can have
interpolation artifacts. For lab verification, trigger `fgtrace-start` in the port's output
directory and inspect `fgtrace/presents.csv` and `fgtrace/bands.bin` with `tools/fg-pacing.py`.
Compare a moving-player or traffic sequence against a locked camera, and check that turning
off SR, entering the menu, or resizing produces a gap and a fresh history.
For the bounded `stereo dlss 64 60` lab command, warm FG in mono first, set
`[fg] trace_presents=80` and `trace_shots=80`, then trigger the trace after the stereo
history seed. The trigger is polled every 250 ms.

With Super Resolution off, FG can also use native SDR frames when
the game's antialiasing is off and the graded scene and final copy cover the display.
It observes the original composite, verifies that the depth pass was submitted in
that frame, copies the HUD-less colour and reconstructs motion from consecutive
native cameras. It picks up the game's final copy without changing the game's draw.
Native stereo checks each eye's actual bound depth camera and accepts the two inputs
together only after both native final copies qualify.

To check bootstrap fallback in the lab, set `[fg] bootstrap_delay_ms=4000` before
launch and leave SR and FG enabled. During the hold, the RGBA8 swapchain should continue
presenting rendered frames and the SR evaluation count should hold steady. After the same
worker finishes, the log should report a nonzero number of native presents during bootstrap,
and both SR evaluations and the generated-frame count should advance again.

If the worker reports FG unavailable, the two ports stop collecting FG inputs.
By code inspection, this releases the native AA override when FG alone requested
it. The terminal failure was observed in Unity r79 with the FG runtime missing:
NGX initialization succeeded but reported `FrameGeneration available=0`.
SR and stereo retain their own AA requirements.

Rayblaster r110 ran that control on `1924ec1`. The game completed 313 real
Presents during the 10.74-second bootstrap, which included the deliberate
four-second delay. SR and mono frame generation resumed after the worker
finished. A later Quality stereo run recorded 100 image bands at each of 2×,
3× and 5×. All 197 generated and 103 real bands had a black right pane. The
separate 1920×1080 right-eye image was already black before packing. The left
pane showed motion at intermediate positions. The counts establish scheduling
and interpolation on the left, and identify a right-eye rendering failure.

The mono path was measured on Rayblaster. In SDR at 60 Hz, r101 recorded 600
generated and 600 rendered presents in 20.011 s. The median interpolated image
shift was .500 of the real-frame movement and median present spacing was 16.679 ms.
At 120 Hz, r105 recorded 800 generated and 400 rendered presents at 3×, then 960
generated and 240 rendered presents at 5×. Generated motion stayed between the
adjacent real frames and in order in both runs. Automatic selected 6× from a 2×–6×
range with a 20 FPS base cap and 120 Hz target. These are mono game tests. The
separate paired-eye synthetic tests measured disparity and timing by eye.
[Frame Generation measurements](FRAME_GENERATION.md#two-independent-eyes-synthetic-2026-12-09)

### Rayblaster Sequence 4 gameplay and title control

Rayblaster r115 on `972a9ea` loaded the Sequence 4 alley and evaluated Quality
DLSS for each eye at 853×480 to 1280×720. The half-SBS snapshot matched
the two saved eyes pixel for pixel. Both eyes showed the world, and a pan
at 3× produced 30 complete batches with no ordering violations. The 40
sampled generated bands all showed two distinct, visible panes. Median
Present spacing was 16.68 ms. Tracked scenery moved through median phases
.334/.659 in the left eye and .333/.666 in the right eye. All 62 phase
observations were between their real-frame endpoints.

The minimap, weapon prompt and carriage label in a settled mono alley
capture disappeared in both Quality stereo eyes. They were also missing
at 1280×720 native stereo with SR disabled, although both world images
remained visible and matched the half-SBS output. At the title screen,
requesting stereo produced two entirely black 1280×720 eye captures despite
two reported DLSS evaluations. Disabling stereo immediately restored the
Press A title. Rayblaster r120 verified the camera restoration in `dd42614`. The title
remained visible with the experimental Bink detector explicitly disabled.
All 921,600 pixels matched between its two eye images. The detector was
removed from the integration branch after this control.

In the same Sequence 4 alley, matching glyph templates recovered 363/363
bright carriage-label pixels, 142/142 weapon pixels and 691/692 minimap
pixels in each eye. Quality at 853×480 and native 1280×720 both gave those
counts. At native resolution with Super Resolution off, a second pan
produced 30 complete 3× batches. Both panes were visible and distinct in
all 40 sampled generated bands, and median Present spacing was 16.65 ms.

### Full-width stereo on Rayblaster

Rayblaster r121 on `5c30038` presented two 1280×720 eyes through a
2560×720 side-by-side carrier. The Quality run (853×480 internal per eye)
reconstructed both views and the saved packed frame matched them pixel
for pixel. A pan recorded 30 complete 3× batches and all 40 sampled
generated bands contained two visible, distinct eyes. The driver-facing
carrier remained 2560×720 throughout.

The game computed a 3.556 camera aspect for each 1.778 eye. In the same
alley, the dark minimap disk measured 84×171 px in one SBS eye versus
167×168 px in the 1280×720 mono reference. The title logo was also half
its normal width at the same height. The r122 candidate returned
1280×720 from both game-side `IDXGIOutput::GetDesc` calls while
preserving the physical output for DXVK. The aspect remained at 3.556.
A title frame trace locates the squeeze before packing. Five indexed
title draws set an approximately 639×720 viewport inside the 1280×720
UI texture. The Bink conversion itself still fills its 1920×1080 target.

Rayblaster r123 also tested changing the reported Win32 monitor width.
The title remained visibly squeezed and the logged camera stayed at 3.556.
The caller RVA 0x1d37d65 returned from `IDXGISwapChain::Present` through
the driver, as verified by the recorded code bytes. Queries observed
under that return address do not establish that the game consumed the
modified monitor extent. The game’s live borderless switch and a separate
check with Super Resolution off both left the title squeezed.

Matched Rayblaster controls r124 and r125 ran the same `5c30038` DLL and
configuration. The 1280×720 mono display and 2560×720 side-by-side display
both selected 853×480 at Quality. Read-only live checks of the renderer
found the same per-mode aspect, 1.777083, in `+0x95c` and `+0x960`.
The renderer’s separate desktop aspect at `+0x92c` and `+0x930` measured
1.777778 in mono and 3.555556 in full SBS. In full SBS its fitted rectangle
was 426.5×480 at x=213.25, half the render width before the mod packed it.
The r125 title scanout shows a 178×51 px wordmark in each 1280×720 eye,
compared with 355×50 px in r124 mono.

Static disassembly of the r124 and r125 rendering routines shows how
those values arise. `ACS.exe+0x1d3aa50` reads the selected output’s float
width and height from the table at the display wrapper’s `+0x44`. Its
entry zero was 2560×720 in the live r125 sample. The game caches the
dimensions in the wrapper and computes the desktop ratio from the cached
extent at `0x1d3abd0`. The fit at `0x1d23260` can use that desktop ratio
against its 16:9 reference. In matched Whitechapel traces, the native
camera’s `P00` changed from 1.37196052 to 0.68598026 and `P11` stayed at
2.4390409. Both camera ratios, 1.777778 and 3.555556, matched their
respective desktop values to float precision.

The r125 disassembly traces the table back to `QueryDisplayConfig` and
the target-preferred record from `DisplayConfigGetDeviceInfo`. Gaslight
reports the eye width in that verified game query for a negotiated full-SBS
stream. It checks the caller code, the single active path, its mode and
target identities, and the matching carrier dimensions before changing the
returned width. The physical display path, swapchain and preferred timing
fields keep the carrier geometry.

Live r126 on `77970d7` kept the 2560×720 carrier and restored the game’s
desktop aspect to 1.777778. The title fills both 1280×720 eyes, and its red
wordmark measures 355×50 px, the same as r124 mono. The two panes agree
within 1 DN. The Whitechapel camera again measured 1.777778, and the
minimap disk regained its 167 px mono width. Both Quality and native
stereo snapshots matched their packed eye inputs pixel for pixel. Both
camera pans completed 30 ordered 3× batches, with two visible and
distinct eyes in all 40 sampled generated frames in each run. Median
Present spacing was 16.675 ms at Quality and 16.676 ms at native size.

Live r127 repeated the test with the combined SDR build `c6771a7` and explicit
SBS on the 2560×720@60 Rayblaster carrier. The Ubisoft movie's two 1280×720
panes matched pixel for pixel. The Syndicate title's wordmark stayed within one
pixel of each edge of the mono reference, with at most 1 DN across panes. In the
Sequence 4 alley, both native and Quality snapshots had two distinct eyes and
matched the packed image pixel for pixel, with the minimap and weapon glyphs
at the same positions in both eyes. Both camera pans produced 30 complete
3× batches and two visible and distinct eyes in all 40 sampled generated bands.
Median Present spacing was 16.679 ms at native size and 16.681 ms at Quality.
After an F9 off/on interval, the gap between the two generated presents was
16.968 and 16.986 ms in the first two recovered batches, compared with a
steady 16.984 ms. A separate one-Present interruption also recovered both
histories, with gaps of 17.214 and 17.123 ms. These are DXGI call timings from
the lab trace.

The r125 Sequence 3 Memory 1 replay reached the Whitechapel station
cinematic. The sampled transition rendered scene geometry and had no Bink
draw with the known shader pair or 1600×900 luma and two 800×450 chroma
planes. It supplies an in-engine cinematic fixture. The separate Tour of
London Bink asset still needs an in-game trigger.

## Stereo plan

### Camera reprojection probe

An offline probe exercises the 656-byte b2 transform using captured Syndicate data. It accepts
the observed motion-pass hashes, the complete b2 binding and a matching viewport. It checks the
rigid camera, its eye, projection, and native forward/inverse matrix pairs before changing its
copy. The two views move the eye along the camera's right axis at 64 mm separation and add an
off-axis projection shift for a 4 m convergence plane. The shift preserves native jitter and
the Y and depth rows of the view-projection matrices.

The host executable checked 21 native camera blocks from `aaoff-a` (12), `w16-a` (6) and
`msaa4-a` (3). It compared 1, 4 and 20 m witnesses against independently computed signed
disparities. All 21 passed, with a maximum single-eye horizontal projection error of 0.047 px
and a maximum additional world-space round-trip difference of 0.000038 m over the original
float32 matrices. Each case also verifies byte-exact preservation at zero separation and
rejection of malformed projections, inverses and eye positions.

```sh
g++ -std=c++20 -O2 -I src src/ports/gaslight_stereo_camera.cpp \
  tools/gaslight/stereo_camera_check.cpp -o build/stereo-camera-check
set -o pipefail
{
  python3 tools/gaslight/cap.py /path/to/aaoff-a stereo &&
  python3 tools/gaslight/cap.py /path/to/w16-a stereo &&
  python3 tools/gaslight/cap.py /path/to/msaa4-a stereo
} | build/stereo-camera-check
```

In explicit lab captures, `stereo_camera_probe` records the computed eye positions and
horizontal projection terms as metadata from matching pixel shaders with complete b2 dumps.
Rayblaster `gaslight` r96 `cap-002` reported nine accepted draw records from three distinct
world camera blocks. All nine passed the offline checker, with a maximum projection error of
0.019 px and additional world-space round-trip error of 0.000017 m. The Continue menu control
(`cap-001`) emitted no probe records.

### Native stereo in the lab

The experimental lab replay submits the same simulation frame twice with independent
camera constants. The bounded native captures below require game AA and DLSS disabled.
The replay checks for the known depth, tonemap and colour grade shader passes in both eyes.
The compositor can temporarily pack the independent images into a half-width side-by-side
frame on an SDR back buffer.

- `stereo capture 0` saves a zero-separation control. `stereo capture 64` saves the two native
  eye images at 64 mm separation. Each capture reports the recorded command count and the
  number of deferred lists with a qualified eye camera.
- `stereo trace 64` also saves per-eye screenshots of the known lighting, fog, tonemap and
  grade targets from the native AA-off trace. The `shadow` raw target is float32, the
  `first-light`, `lighting` and `fog` targets are four-channel float16, and the `tonemap`
  and `grade` targets are four-channel uint8. Target guards can omit files when the native
  pass or resource differs. Files have no header or row padding and use the reported extent. `stereo trace-shadow 64` adds an
  experimental correction at the shadow-resolve draw and reports how many draws passed the
  guards in each eye.
- `stereo show 64 10` presents a ten-frame packed demo and saves its final back buffer.
  It applies the guarded shadow correction and accepts 1 through 60 frames. Poll `stereo`
  for the result.
- `stereo dlss-shadow 64` and `stereo dlss-shadow-off 64` save both reconstructed eyes and
  their shadow stages with the correction enabled or disabled. The receipt reports the render
  size for the raw stages, the display size for the eye images, and the per-eye correction counts.

The integration build also supports sustained presentation. With a qualified game
frame and a matching stereo display, `[stereo] mode=auto` enables replay. For a
disposable half-SBS test, select `mode=sbs` and `output=hsbs`.
`separation` is the offset of each eye in millimetres (default 32.5) and
`convergence` is in metres (default 4). The bounded lab commands take the total
eye separation instead. These settings and defaults come from the shared config parser.
During a sustained run, `stereo snapshot` requests both native eyes and their packed
frame at the same Present. Poll `stereo snapshot status` for completion. A saved
snapshot reports its layout, eye order and both DLSS evaluation flags. During
reconstruction the same receipt includes the two cameras, depth and jitter for
that specific simulation frame.
`python tools/gaslight/check_stereo_snapshot.py DIRECTORY` compares the packed RGB
image to the two native eyes and checks for visible detail in a textured part of
each eye. Supply `--identical` for a deterministic zero-separation control and
`--swapped` if the first pane carries the right eye. This image check caught the
black Quality pane in Unity r78 despite two successful DLSS evaluations.
`stereo resources` reports cumulative private camera buffer creations, current live
camera buffers, command-list metadata entries and the replay generation.

Rayblaster r109 on `cc32660` presented 2,250 additional native half-SBS pairs
in 75 seconds at 1280×720 with the 30 fps cap. The run allocated 60,811 new
camera buffers during that interval. At most 37 remained live in the 26 samples.
The game's early and late median GPU memory use was 3,828 MiB, and CPU resident
memory went from 4,089 to 4,153 MiB. Unity was also running. After stereo was
switched off, the live camera and list counts both fell to zero and the game
restored FXAA. The saved game setting was FXAA throughout. The same-camera
screen captures also show a regression: the minimap, weapon HUD and pause
labels disappeared in stereo. Successful rendering and stable buffer counts
in this run cover the scene and resource lifetime only.

Rayblaster r98 measured the first native replay at a fixed 1280×720 Sequence 4 alley. At zero
separation the mean absolute RGB difference was 0.0193 out of 255 across the image. At 64 mm,
phase correlation measured −12.86, +9.04 and +13.04 px horizontal disparities on the near trim,
midground brick and far building, with vertical residuals under 0.043 px. Ray-matched patches
on the right-hand wall were a median 1.26 stops darker in the right eye. The local shading
difference is still under investigation.

Static inspection of the shadow resolve (VS `5a7e36b70c9a5650`, PS `1627a5c81a2e6ff4`)
shows that it reads the new depth texture while reconstructing its positions from a separate
83-row constant buffer. From six matched native `aaoff-a` and `w16-a` captures, rows 22–25
match the preceding depth pass's transposed inverse projection, and rows 26–29 match its
transposed view-to-world transform. The guarded experiment changes the atlas lookup for each
eye by composing the eye translation and off-axis projection with the four view-to-shadow
matrices in that buffer. The offline check used those six cameras to compare 6,480 homogeneous
components against the native transform, with a maximum absolute difference of 0.000029.
Rayblaster r102 compared the guard off, on, and off from a fixed scene, with one shadow draw
qualified in each eye. Across registered brick-wall patches, the median right/left luminance
error was −1.26, −0.012 and −1.21 EV. The corrected shadow mask matched in those patches and
the measured disparity of the posters stayed between 9.05 and 9.09 px. The ten- and sixty-frame
half-SBS controls matched the required 2:1 horizontal average of their saved native eyes to
within 0.5 out of 255 per channel. The lab SDK reported mono, half-SBS, then mono in both runs.

The reconstructed path uses the camera bound to the qualified depth draw. It checks the
same native shadow constants, then includes the actual X/Y jitter submitted to the depth
camera in the atlas transform. The offline check in `tools/gaslight/stereo_shadow_check.cpp`
used the same six captured buffer pairs, two nonzero jitters and three eye offsets.
The maximum absolute error across 29,160 projected components was 0.000029. The effect
on live reconstructed images still needs an A/B capture.

### D3D11 replay

The Pharos approach (docs/STEREO.md) fits. It records the frame at the D3D11 level, replays it
for the second eye and gives each eye its own camera:

- **The frame can be replayed.** It is D3D11 under DXVK, made of command lists from 33 deferred
  contexts plus immediate passes, like Origins (measured). D3D11 command lists are
  re-executable. Constant data mapped into them is baked in, so per-eye camera data must be
  redirected at bind time, as Pharos does for `PassParams`.
- **The per-eye camera is in one buffer.** It is b2, 656 bytes. Moving the eye along the right
  vector (view rows 2–9 and translation) means recomputing the view-projection, camera-relative
  view-projection and inverse rows. The motion pass's cb7 must follow each eye. Across six
  adjacent-frame pairs in `aaoff-a`, `w16-a` and `msaa4-a`, cb7 rows 8–11 matched the previous
  b2 view-projection with its Z row replaced by W−Z to within 0.00000059 per element. The
  observed motion shaders use the X, Y and W rows of that previous projection.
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
2. **FG.** Rayblaster r105 measured 800 generated and 400 real Presents at fixed 3×,
   and 960 generated and 240 real at fixed 5×, with a 20 fps game cap and 120 Hz target.
   Automatic selected 6× in the same test. These were mono sequences. The driver can
   interpolate between positions even with camera-only vectors, but independently
   moving NPCs and carriages remain a separate image-quality check.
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
- The 1024×768/4:3 entries on the Display page at 32:9: what happens on apply. A mode-list fix
  is not possible without lying about sizes ([Wide and tall displays](#wide-and-tall-displays)).

### Stereo display reporting in the shared D3D11 ports

Gaslight and Lumiere share the output adapter in `src/ports/anvil11_stereo_display.cpp`.
Source inspection shows that `[stereo] mode=off` is the default. With `mode=auto`, the
adapter uses the HypXRland monitor of the game's presenting window or Quiver's
`QUIVER_DISPLAY_STEREO=sbs` stream hint. With `mode=sbs`, it requests stereo explicitly.
`output=auto` requests half-width packing on the desktop and full-width packing with
the stream hint. An explicit `output=hsbs` or `sbs` requests that layout.

For full-resolution per-eye output on a native HypXRland desktop, set
`output=sbs` at startup. The tested hypxr GE-Proton build uses
`PROTON_ENABLE_WAYLAND=1` and `WINE_VULKAN_ALLOW_LARGER_SWAPCHAIN=1`.
The game renders to an eye-sized buffer. After HypXRland identifies its native
Wayland window on the stereo monitor, the mod can allocate a surface twice as
wide while retaining the game's original camera and window dimensions. A
launch with `mode=off` keeps an eye-sized desktop surface and prepares a
stable game buffer so enabling stereo live can widen the surface. Turning
the mode off again restores the eye-sized desktop surface and makes regular
mono frame generation eligible. In a flat sequence with stereo still enabled,
the desktop shows the same image to both eyes with its tag cleared. A
dedicated stereo stream receives two copies across its fixed double-width
video frame.

In an isolated HypXRland test, both port DLLs presented through the installed
GE-Proton11-12-hypxr Vulkan driver. A 640×360 test window retained its
640×360 game texture across first mapping and a subsequent resize. DXVK
reported a 1280×360 surface, and the outer compositor recorded the expected
colour blocks in both panes. A separate one-pixel stripe pattern through
that driver retained left/right contrast of 56/48 code values. The same
pattern with the larger-swapchain switch disabled measured 0/0.

A second isolated GE-Proton11-12-hypxr fixture switched stereo off, on, off,
and on without an application resize. DXVK switched between 640×360 and
1280×360, and the application kept the same 640×360 texture. The previous DLL
stayed at 640×360 through all four phases. Outer compositor screenshots in
each phase had zero mismatches beyond two RGB code values in the scored colour
bands. The SDK stayed `mono` and the window stayed untagged because the fixture
supplied flat images. The mono path reached the FG backend at launch. This
fixture supplies no scene motion or depth for interpolation.

The renderer calls `packed` only after composing two independently rendered eyes onto
back buffer zero. At a successful real Present, the adapter reports that layout to
Quiver and applies the matching HypXRland window tag. A stereo monitor or an eye-pair
file capture alone leaves the output mono. On the desktop, a successful unpaired frame,
resize or disabled mode clears the previous announcement.

Quiver's stereo stream keeps its full side-by-side transport for the session. During a
menu, loading screen or a live switch to flat gameplay, the mod mirrors the single
composed eye into both halves and reports `sbs` after validating the carrier and its
successful Present. This keeps Sight's HUD and input coordinates per eye. Source
inspection shows that the mirror bypasses the independent-eye and frame generation
routes. The stream client applies its own window tag.

A disposable Wine/Xvfb fixture captured all 2560×720 scanout pixels through the port.
The two 1280×720 copies matched the reference exactly on startup with parallax off,
after a stereo request with no world rendered, after a successful swapchain resize,
and after switching parallax off again. The SDK log recorded `mono` before the first
frame and stayed `sbs` after the first successful mirrored Present.

A full-width presentation fixture supplied Unity r79's completed 1280×720
eye images to the two port renderers at their post-HUD boundary. With either
port and either eye order, the software D3D11 stream scanout reproduced all
1,843,200 pixels at 2560×720. A one-pixel marker moved from +11 to −11 pixels
of disparity when the eye order was swapped. Its HUD marker stayed at the
same columns in both eyes. A separate Gaslight run on the Radeon 890M with
native Wayland and GE-Proton/DXVK reproduced every pixel of the same full-width
pair on the outer HypXRland scanout. The compositor reported two eye composites
for the pair, one for the menu and film frames, and two on return. These
fixtures start with completed eyes and bypass the game's camera and HUD draws.

The isolated `tools/gaslight/stereo_display_check.cpp` Wine fixture tested native-width
and double-width pairs, duplicate eyes, an offscreen destination, deferred presentation,
test-only and occluded Presents, resize, off and mono fallback. The private compositor
fixture in `tools/lab/hyprland/check.py` exercised headless and wrong-window detection
and moving a tag between two mapped Wine windows. These checks cover the output
protocol. End-to-end stereo rendering still requires a game capture and compositor
verification for each title.
