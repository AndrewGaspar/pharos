# Lumière: Assassin's Creed Unity

Lumière is the Pharos port for Assassin's Creed Unity (Ubisoft product 857, sold on Steam as app
289650, `ACU.exe`, AnvilNext 2.0, Direct3D 11 under DXVK). Unity is the AnvilNext game before
Syndicate, so Lumière shares Gaslight's proxy, options reader and frame recorder
(`src/ports/anvil11*.cpp`, docs/GASLIGHT.md) and its SR engine, with a Unity profile
(`src/ports/lumiere_profile.cpp`) and Unity's own desktop handling (`src/ports/lumiere_desktop.cpp`).

Each claim says how it was established. **Static** means read from files in the install (never
from the protected code). **Live** means seen in a lab run. **Measured** means taken from a
capture, log or timed run, with the run number.

## Status (0.1.0-dev.1)

- `dist/ports/unity-skip-intros`: a Quiver fix that hides the startup movies (live, r24).
- DLSS Super Resolution with the HUD at display size: working in-world at 16:9, 32:9 and 16:10
  (stretched or letterboxed, as the game places its 16:9 picture; below). `dist/ports/lumiere.toml`,
  `dist/ports/lumiere-options.toml`, `dist/lumiere.ini` (`scripts/package-port unity -`).
- Unity's graphics settings as live options through the game's own apply path, and a live DLSS
  quality/scale (`src/ports/lumiere_game.cpp`; [Graphics options](#graphics-options), r42-r45).

## The executable (static)

- `ACU.exe`, 37.5 MB, PE32+ GUI, linker timestamp 2026-02-17 (the Steam build installed on
  rayblaster).
- **Packed.** `.text`, `.rdata`, `.data`, `.pdata`, `.tls` and `_RDATA` have no file data; the
  file's contents are in `.UBX1` (792 bytes) and `.UBX2` (36.7 MB), and `.UBX0` is another empty
  code section. Every imported DLL lists a single function, as packed executables do. The packer
  was not identified, and nothing past the section table and import directory was read.
- **Graphics imports.** `d3d11.dll!D3D11CreateDevice`, `dxgi.dll!CreateDXGIFactory1`,
  `D3DCOMPILER_43.dll!D3DCompile`, `d3d9.dll!Direct3DCreate9`, `OPENGL32.dll!wglMakeCurrent`
  (the last two are probably feature probes), plus NVIDIA's `GFSDK_SSAO.win64.dll` (HBAO+),
  `GFSDK_ShadowLib.win64.dll` and `NvGsa.x64.dll`, and `bink2w64.dll` for the movies. So the
  device comes from `D3D11CreateDevice` (which the proxy forwards and hooks) and the swapchain
  from a DXGI factory (hooked through the device's adapter, as in Gaslight).
- **Store.** `uplay_r1_loader64.dll` is imported: the Steam copy still runs through Ubisoft
  Connect.

## Skip intro videos (`dist/ports/unity-skip-intros`)

The install's `videos` folder holds 107 `.bk2` files (static): the startup movies, the title
background (`ACU_TitleScreen.bk2`), loading screens (`ACU_Loading*.bk2`), story and co-op
cutscenes, the Helix rift movies and the skill tutorials. Per-language folders (br cz de du en fr
it jp ko mx pl ru sp tw, 14) hold only `pc_WarningSaving.bk2` and `warning_disclaimer.bk2`. There
is no epilepsy movie, unlike Syndicate.

The fix deletes 30 files: `videos/UbisoftLogo.bk2`, `videos/pc_TWIMTBP.bk2` and the two
per-language movies in each of the 14 folders. `2secACUlogo.bk2`, `AbstergoLogo.bk2`,
`OutroLogoLoop.bk2` and `Screen_AbstergoIndustries.bk2` are kept: they may be part of the
story or the title flow.

Startup sequence (live, run r5, screenshots about every 1.2 s from `quiver lab launch`, vanilla):
the Ubisoft logo (about +12 to +20 s), a short movie in between (probably NVIDIA's), the
"Inspired by historical events" disclaimer, the autosave notice (about 13 s), then the title
"PRESS ANY KEY". Run r25 (vanilla, timed from the first frame) shows the Ubisoft logo at +8 s, the
disclaimer at +16 s and the autosave notice still at +30 s (`img/lumiere-intros-vanilla.jpg`);
in r13 the notice was still up at +36 s.

**Live (r24):** with the 30 files moved away the title is up about 8 s after the first frame, with
no logo, disclaimer or notice, and Continue loads the game in-world as before. The game does not
fall back to the top-level `videos/pc_WarningSaving.bk2` and `warning_disclaimer.bk2`, which the
fix keeps.

## Lab setup

- **Instance.** `lumiere` on rayblaster (RTX 5090), `ubisoft:857`, the Steam copy licensed through
  Quiver's Ubisoft bridge and its Steam barrier, `net=quiver-only`, 1920x1080@60, with
  `dll.d3d11=n,b`, `log_file=run:lumiere.log` and the file alias `acini` for
  `Documents/Assassin's Creed Unity/ACU.ini` (`[Graphics] AntiAliasingMode`, `DisplayWidth/Height`,
  `WindowMode=2`, `Stretching`). Displays used: 1920x1080, 5120x1440 and 2560x1600, all with
  `display.fullscreen`.
- **Launches** go through `tools/lumiere/launch`, which refuses to start when `quiver playing`
  reports a game on framework or rayblaster. `tools/lumiere/q` runs other quiver commands there,
  `tools/lumiere/deploy` copies the build.
- **Input.** At "PRESS ANY KEY" the lab's XTEST keys (Return, space) and a click do nothing, in a
  window and with `display.fullscreen=on`, although the game's window is the active one (live, r4,
  r5). The mod has a lab-only verb, `quiver lab call lumiere input key VK [hold_ms]`, that sends
  keys with `SendInput` from inside the game (works in-world: F10). The title and menus are
  driven with the lab pad (`quiver lab pad lumiere press a|start|b`).
- **Pads.** With `pads=1` the game exited about 10 s after launch on a Steam assert
  (`pipes.cpp: fatal stalled cross-thread pipe`; live, r2, r3), fixed in Quiver's Steam barrier
  (quiverd r1382; live, r11, r12 and every run since).
- **Steam pipe exits without a pad.** Runs r6 to r10 (mod and vanilla alike) also exited 9-10 s
  in, at the first fullscreen Present, on Steam's client pipe (`stalled cross-thread pipe`,
  `CClientPipe::BWriteAndReadResult: BWrite failed`), while r4 and r5 had reached the title. Fixed
  with the same barrier change (r11 onwards).

## Start-up as the proxy sees it (live, run r8)

The game creates its device with `D3D11CreateDevice` (feature level 11_0) and **33 deferred
contexts**, as Syndicate does; then a 1280x720 windowed swapchain; it enumerates 31 display modes
(callers 0x23059ec, 0x2305b1f), and goes fullscreen at the desktop mode: `ResizeTarget(1920x1080)`,
`SetFullscreenState(1)`, a resize to 1920x1080, `ResizeTarget` again. Among its targets are a
1920x1080 RGBA8 2x MSAA colour target with a 2x depth target (fmt 19), shaped like Syndicate's UI
layer. So Lumière uses Gaslight's SR engine (`src/ports/anvil11_sr.cpp`) with a Unity profile
(`src/ports/lumiere_profile.cpp`) for the pass hashes and camera layout.

## The frame (measured, capture r13 cap-001: prologue, AA off, 1920x1080; r26, r31)

Unity's frame ends the way Syndicate's does, and three of its five passes have Syndicate's own
shaders (`src/ports/lumiere_profile.cpp`):

| pixel shader | pass | what it does |
|---|---|---|
| `e690363c39f774e6` | linear depth | reads the R32F device depth (render target slot 1 of the pass) |
| `cebd49b1c7b69643` | tonemap | HDR scene (RGBA16F) -> RGBA8 `r142` |
| `aef3629947b07c15` | colour grade | `r142` -> RGBA8 `r40` (Syndicate's) |
| `286fe95ae4a8e233` | copy | `r40` -> `r142`, then the final copy into the back buffer (Syndicate's) |
| `72080aafa0b724ff` | UI composite | resolves the 2x MSAA UI layer onto `r142` (Syndicate's) |

- **Scene / UI split.** The HUD and menus are drawn into a render-size RGBA8 2x MSAA target with a
  2x depth target (fmt 20 in-world, 19 at the title), cleared to [0,0,0,0]; the composite
  (`72080aaf`) blends it onto the graded scene `r142`. DLSS takes `r142` before the composite; the
  UI layer gets a display-size twin, as in Gaslight.
- **Final copy.** The copy into the back buffer uses vertex shader `e3f30cf4` (a quad placed by a
  cb4 matrix) and **blends premultiplied** (ONE, INV_SRC_ALPHA) over a back buffer the game
  cleared. Lumière's copy draws DLSS's output, whose alpha is not the scene's, into a back buffer
  nobody cleared: the screen was white wherever there was no HUD (live, r21, r22; `sr dump`
  showed a correct scene and output). The profile flag `copy_unblended` draws it unblended (live,
  r23 onwards).
- **Camera.** VS/PS constant buffer b2 of the linear-depth pass, **608 bytes** (38 rows), with
  Syndicate's row layout (its buffer is 656 bytes): projection rows 10-13, view-projection 14-17,
  camera-relative view-projection 18-21, eye 22, inverse projection and inverse view-projection
  23-30, 1/size 32, clip -> UV 33 (`0.5 -0.5 0.5 0.5`). Measured: r13; at 32:9 (r26 cap-001) row 10
  is `0.685` against `1.370` at 16:9 (r17 cap-002) and row 11 is `2.436` in both: the vertical
  FOV is kept and the horizontal one widens (Hor+).
- **Jitter.** Lumière writes a Halton sequence (18-21 phases by size) into projection [10].z /
  [11].z (r26 cap-001: `0.000275`, `0.000193`; 0 with AA off and no jitter, r17 cap-002) and
  takes it out of the UI passes, as in Gaslight (`unjitter` in `sr status`).
- **Motion vectors.** Derived from depth and the camera matrices by the shared engine, as in
  Gaslight; a velocity target of Unity's own was not looked for.
- **Depth.** R32F device depth, read where the linear-depth pass reads it (`depth_rt = 1`).
- **Protection.** `ACU.exe` is packed (static, above). Nothing was dumped, patched or analysed:
  everything above comes from the D3D11/DXGI calls and Win32 queries the proxy sees.

## The render size (live, r14-r33)

Syndicate picks its mode from the DXGI mode list, so showing it scaled modes is enough. Unity does
not:

- In exclusive fullscreen (`WindowMode=2`) it uses the **desktop's size** as its mode, read with
  `GetMonitorInfo` just before it picks, and ignores `DisplayWidth`/`DisplayHeight` (r14-r18). It
  reads `GetClientRect` every frame, and after going fullscreen the window's `WM_SIZE` at the real
  size makes it apply again at that size (r19, r20).
- So `src/ports/lumiere_desktop.cpp` (Lumière only) hooks user32's and gdi32's imports of win32u
  and, for calls coming from `ACU.exe` only (stack check), shows the scaled size: monitor info,
  `GetSystemMetrics` (screen, virtual screen), `EnumDisplaySettings` (current/registry),
  `GetDeviceCaps`, `GetClientRect`/`GetWindowRect` of a window that covers the display, and
  `WM_SIZE`/`WM_DISPLAYCHANGE` at the real size. The shared engine's `desktop_mode_scaled` gives a
  resize to the real desktop size a back buffer at the render size. Inert at render scale 1.
- **Exact shape.** At 2560x1600 and scale 0.667 the per-axis size 1707x1067 makes the game exit
  9 s after launch (r27); 1600x1000 (scale 0.625, r28) and 1704x1065 (r29) run. The profile flag
  `exact_shape` shows each mode as a whole multiple of its reduced aspect (8:5 -> 1704x1065, 32:9
  -> 3424x963, 16:9 -> 1280x720) when that stays within 1 % of the scale (r30, r32, r33).

## SR results (measured)

Quality (0.667), AA off, in-world (prologue, after the title, Continue), real clock, `sr status`.
GPU times are Lumière's own work per frame on the shared lab GPU, not under `quiver lab gpu`.

| display | render (scene) | run | DLSS ok / fail | GPU | screenshot |
|---|---|---|---|---|---|
| 1920x1080 | 1280x720 | r23, r33, r37 | 4834 / 0, 4447 / 0, 8905 / 0 | 765 / 373 / 890 us | `img/lumiere-16x9-world-sr.jpg` (r23, moving) |
| 5120x1440 | 3413x960 / 3424x963 | r26, r32, r38 | 5685 / 0, 4919 / 0, 8764 / 0 | 998 / 995 / 998 us | `img/lumiere-32x9-world-sr.jpg` (r26) |
| 2560x1600, Stretching=1 | 1704x1065 (1704x959) | r34 | 12629 / 0 | - | `img/lumiere-16x10-world-sr.jpg` |
| 2560x1600, Stretching=0 | 1704x1065 (1704x959) | r35 | 13390 / 0 | 617 us | `img/lumiere-16x10-world-sr-letterbox.jpg` |
| 2560x1600, DLAA | 2560x1600 (2560x1440) | r36 | 9656 / 0 | - | - |
| 2868x1320 | 1912x880 | r39, r40 (DLAA), r41 (no mod) | the game exits 9 s after launch, also without the mod (below) | - | - |

DLAA at the title (1920x1080): 2457 / 0 (r14). Lag 0 in every run. r34-r39 run the scene-size
engine (below); r37 and r38 check that 16:9 and 32:9 are unchanged by it (scene = render size).

- **32:9.** Hor+ (camera above), the HUD spans the full width (objective at the far left, button
  prompts at the far right), and the pause menu keeps its list in the middle with its panels over
  about 3700 of 5120 pixels, the world visible at the sides; nothing is stretched (r26;
  `img/lumiere-32x9-pause-menu.jpg`). The intro movies and the title were not checked at 32:9.
- **2868x1320 (a phone's shape, 2.17:1): Unity does not start.** With Lumière at Quality (shown
  as 1912x880, the exact shape 8 x 239:110; the floor stays at the scale since 1280x720 and
  1280x800 are shown), the game creates its swapchain, lists the modes and exits 3 s later, 9.4 s
  after launch, before the title (r39). It exits the same way with DLAA (no scaled desktop, r40)
  and with no mod at all (r41, 9.1 s): the shape is the game's own limit, not the port's.

## Displays narrower than 16:9 (live, r30-r36)

On a 16:10 display Unity draws the whole frame (scene, UI layer, composite) at 16:9 inside a
back buffer of the display's shape: at 2560x1600 and Quality, 1704x959 inside 1704x1065. Its
final copy (the `copy` pass) places the picture with a viewport: `1704x1065@0,0` with
`Stretching=1` (the default: stretched to fill) and `1704x959@0,53` with `Stretching=0`
(letterboxed). The world is Hor+ with a fixed vertical field of view: 16:10 sees no more above
and below than 16:9 (r30, r31, capture r31 cap-001).

The shared engine (`src/ports/anvil11_sr.cpp`) now keeps the **scene size** apart from the
virtual back buffer's (profile flag `scene_fit`, Lumière only):

- When the UI composite draws into a single-sample target of the scene format that fills the
  back buffer's width (or height) and more than half the other side, that size is the scene:
  DLSS reconstructs it (1704x959 -> 2560x1441; the output keeps display/render per axis), the UI
  twins and the depth twin take that size, and the jitter phases follow it. Log:
  `sr: the game draws its scene at 1704x959 in its 1704x1065 back buffer: DLSS 1704x959 -> 2560x1441, placed by its final copy` (r34).
- The final copy keeps the game's own viewport, scaled by display/render: `1704x1065@0,0` ->
  `2560x1600` (stretched), `1704x959@0,53` -> `2560x1441@0,80` with the bars cleared to black
  (r35). Log (r35): `sr: the final copy places the 1704x959 scene at 1704x959@0,53 in the 1704x1065 back buffer: 2560.0x1440.8@0.0,79.6 on the display (bars cleared)`.
- Menus and loading screens change the scene (r34: menu 1704x959, loading screen 1704x1065, world
  1704x959): the sized resources are made again at each change, no thrash was seen.
- Gaslight keeps `scene_fit` off: scene = render size, DLSS output = display size, the final copy
  covers the display, as before.

**No bars (the person's preference) and Vert+.** Unity has no Vert+ mode: the 16:9 frame and the
fixed vertical field of view come from its own code, which is in the protected pages (not patched,
by rule). The choices with what the engine has now:

1. `Stretching=1` (default; `[graphics] stretching=1`): no bars, the picture 11 % taller than it
   should be. DLSS runs on it (r34).
2. `Stretching=0`: letterboxed, undistorted (r35).
3. Not built: **fill by crop.** DLSS outputs the 16:9 scene at the display's height
   (1704x959 -> 2844x1600) and the final copy shows its middle 2560 columns: no bars, no stretch,
   about 10 % less horizontal view than 16:9; the UI layer, which the engine composites itself,
   would be drawn into the 2560x1440 16:9 core in the middle of the screen. That is the closest to
   "fill, UI in 16:9" without changing the game's camera. True Vert+ (more view above and below)
   needs the game to render a taller frame, which only its code decides.

## Unity's graphics settings (static, live)

`Documents/Assassin's Creed Unity/ACU.ini` in the prefix (`drive_c/users/steamuser/...`), section
`[Graphics]`: `AdapterVendorID`, `AdapterDeviceID`, `MonitorDesc`, `DisplayWidth`, `DisplayHeight`,
`RefreshRate`, `WindowMode` (2 exclusive fullscreen, 1 borderless; live), `VSync`, `Stretching`
(1: a 16:9 picture fills a 16:10 screen; 0: letterboxed; live r30/r31), `EnvironmentQuality`,
`TextureQuality`, `ShadowQuality`, `SSAO`, `Bloom`, `AntiAliasingMode` (0 off), `Tessellation`.
In fullscreen `DisplayWidth`/`DisplayHeight` are ignored (above).

## The game's settings code (static, dump of r34)

ACU.exe is packed like ACS.exe (docs/GASLIGHT.md, "The game's settings code"): its code was read
from a lab process's memory (`mem dump`, kept under `build/re/`, never committed). Its `.pdata`
is not usable (function bounds come from the padding between functions), and its
`WritePrivateProfile*`/`GetPrivateProfile*` calls go through thunks into the protected section;
the code around them is plain. RVAs of the Ubisoft Connect build the lab runs:

- **The ACU.ini writer** (`0x217ba90`, the object in `rcx`) reads each field right before its
  key: `+0x40` DisplayWidth, `+0x44` DisplayHeight, `+0x48` RefreshRate, `+0x20` WindowMode,
  `+0x7c` VSync (byte), `+0x7d` Stretching (byte), `+0x70` EnvironmentQuality, `+0x74`
  TextureQuality, `+0x78` ShadowQuality, `+0x38` SSAO, `+0x7e` Bloom (byte), `+0x3c`
  AntiAliasingMode, `+0x7f` Tessellation (byte), `+0x0c`/`+0x10` the adapter IDs; the ini path is
  at `+0x86` (UTF-16). The reader clamps environment to 0-4, texture, shadow and SSAO to 0-2, AA to
  0-5.
- **Three copies of the 0x890-byte object.** The current settings at `0x522df50` (getter
  `0x216b8e0`: `lea rax,[..]; ret`), the copy the game applies at `0x522e7e0` (getter
  `0x216e710`), and the committed copy at `0x522f070` (`0x217c030` copies current -> committed;
  `0x2177560` the other way, the Display page's revert). The menus edit the applied copy (its getter feeds the
  Graphics page's items at `0x8ef520`...; r45: the page showed what Lumière wrote); their
  Apply (`0x8ee1a0`) sets its byte `+0x84`, copies it to the current settings and writes ACU.ini
  from those; a display change first asks the person to keep it.
- **The job** (`0x21dc830`, called from the game's frame function `0x1ce68c1`):
  `if (applied.+0x84) { Settings::Apply(&applied); applied.+0x84 = 0; }`.
- **Settings::Apply** (`0x215adb0`): if the quality preset at `+0x24` is 0-4 (Low .. Ultra), it
  loads that preset's fields over the object first (`0x215b0b0`; 5 = custom keeps them); it hands
  the object to the renderer (`0x2182600`), keeps the window mode, resolves the display mode
  (`0x216c830`, from the output and mode indices `+0x14`/`+0x18`; -1: found from
  DisplayWidth/Height/RefreshRate, else the closest), writes the mode it found back, and always
  ends with `PostMessage(window, WM_APP, &object, 0)`. The `WM_APP` handler (`0x2178f80`) calls
  ChangeDisplayMode(renderer, mode, WindowMode).
- **Derived fields.** The environment setter (`0x217d8c0`) also sets `+0x60`/`+0x64` and the byte
  `+0x81` per level, the shadow setter (`0x217e950`) `+0x68`/`+0x6c` and the float `+0x50`; the
  preset matcher (`0x2170310`) compares environment, SSAO, AA, bloom, shadow and texture with the
  five preset objects at `0x522f900` (stride 0x890) and returns the match or 5.

Lumière (`src/ports/lumiere_game.cpp`) does what the menus do, without calling into the game: it
writes the field into the three copies with the derived values and the matching preset, writes
ACU.ini, and sets `applied.+0x84`; for a display mode it writes the size and refresh rate and
sets the mode index to -1. Every address above is checked against the code's bytes at start-up
(37 checks); a mismatch logs `game: ACU.exe's settings code at 0x... differs` and turns the
graphics options and the live render scale off (the render scale then applies at the next start).

## Graphics options

`lumiere.ini [graphics]`, Options pages "Graphics" and "Display". Every key defaults to `game`,
which leaves the value to the game. A set value is written into the three copies of the settings
object (with the values the game's setters derive from it and the quality preset the fields now
match), written to ACU.ini, and applied by the game's own job on its next frame. Settings::Apply
hands the object to the renderer (`0x2182600`: the derived environment and shadow values, VSync,
Stretching, SSAO, Bloom, AA's sample count, Tessellation; static), so none of them needs a
restart (live, r42-r45). The game's own menu then shows the values (r45: Options > Graphics >
Graphics Quality "Low", the preset Lumière matched, and Advanced Graphics with each value set).
Labels are the menu's, read by cycling each item with the pad (r45;
[values](img/lumiere-graphics-menu-values.jpg)).

| Key | ACU.ini | Values (menu labels) | Applies | How established |
|---|---|---|---|---|
| `environment` | EnvironmentQuality | 0 Low, 1 Medium, 2 High, 3 Very High, 4 Ultra High | live | r42: 2 -> 0, the grass in front of the brazier is gone ([before/after](img/lumiere-graphics-live-low.jpg), with bloom, SSAO and texture low too) |
| `texture` | TextureQuality | 0 Low, 1 High, 2 Ultra High | live (applied) | r42: applied, no clear change in the dark street |
| `shadow` | ShadowQuality | 0 Low, 1 High, 2 Soft Shadows | live (applied) | r42: applied, night scene, no clear change |
| `ssao` | SSAO | 0 Off, 1 SSAO, 2 HBAO+ | live (applied) | r42 |
| `antialiasing` | AntiAliasingMode | 0 Off, 1 FXAA, 2 MSAA-2x, 3 MSAA-4x, 4 MSAA-8x, 5 TXAA | live; off while DLSS runs | r42, r45 (game_aa_off below) |
| `bloom` | Bloom | 0 Off, 1 On | live | r42: the brazier's glow is gone at 0 |
| `tessellation` | Tessellation | 0 off, 1 on | live (applied) | r42; not on the game's menu |
| `vsync` | VSync | 0 Off, 1 On | live | r42, measured: 262 fps with 0, 61 fps with 1 (60 Hz) |
| `stretching` | Stretching | 0 Off (letterboxed), 1 On (stretched), on displays narrower than 16:9 | live by the same path (pushed to the renderer) | static; r34/r35 at start-up |
| `window_mode` | WindowMode | 0 windowed, 1 borderless, 2 fullscreen | the same path (Settings::Apply's WM_APP) | static only |

- **game_aa_off** (`[upscaler]`, default 1): while DLSS is on, the game's AA is set to 0 (r42 at
  frame 120: `antialiasing 1 -> 0 (DLSS)`); ACU.ini keeps the person's value (read back as 1 in
  r42 and r45), and a check every 300 frames writes it back if a menu apply wrote the 0.
  `enabled=0` gave FXAA back (`antialiasing 0 -> 1 (DLSS off)`), `enabled=1` took it away (r45).
- **The live render scale** (`quality`, `scale`, `enabled`). A change asks the game for the
  scaled desktop through the same path (`game: display mode 960x540 @60 requested through the
  game's apply path`). Unity does not list the display modes again on `WM_DISPLAYCHANGE`, so in
  r42 its ResizeBuffers to 960x540 was not recognised as a scaled mode and the swapchain went to
  960x540 (DLSS 960x540 -> 960x540). The engine now enters the size it requests in the newest
  mode list itself (`apply_live_scale`): in r44 and r45 Quality -> Performance -> Quality kept the
  swapchain at 1920x1080 and rendered 960x540, then 1280x720 (`sr status`), 0 DLSS failures
  (r44 15746, r45 25549 frames).
- After a mode request the game resolves the mode in the applied copy only; Lumière copies the
  mode it found to the current settings, as the menus' Apply does (in r44 the current copy's mode
  index stayed -1 and held back later options; r45: both copies `[3,5,1280,720,60]`).
- **No `[display]` resolution for Lumière.** In r44 `resolution=1600x900` switched the display
  through the same path (the game asked for the scaled 1072x603 first), but in fullscreen Unity
  then resizes to its window's real size, 1600x900, which the desktop faking (keyed to the
  display's size at start) does not scale: it rendered at 1600x900 and DLSS ran 1:1 (0 failures).
  `resolution=desktop` brought 1920x1080 and 1280x720 back. The `[display]` keys are left out of
  Lumière's ini and Options page until the desktop faking follows the current mode. The game's
  own Display items (Aspect Ratio, Resolution, Refresh Rate, Window Mode) were not tried with SR.

## Not verified

- 4:3 and 5:4 with DLSS (16:10 works, r34-r36). `window_mode` and `stretching` as live options
  (static only); the game's Display page (resolution, aspect ratio) with SR. Borderless (`WindowMode=1`) with SR: broken before the fixes
  (r16, UI drawn into 213x120), not retried.
- The mouse with the faked client rectangle (only pads were used), focus loss and return, the
  in-game resolution menu with SR, Balanced/Performance scales at 32:9 and the scale floor there.
- Gaslight after the shared edits: live at 4ed9cee (r92, r93: 1080p and 5120x1440, live quality
  and resolution changes, 0 DLSS failures); the scene-size change keeps Gaslight's sizes by
  construction (`scene_fit` off) and builds, not run again.
