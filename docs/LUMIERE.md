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
- DLSS Super Resolution with the HUD at display size: working in-world at 16:9 and 32:9, not yet
  on displays narrower than 16:9 (below). `dist/ports/lumiere.toml`,
  `dist/ports/lumiere-options.toml`, `dist/lumiere.ini` (`scripts/package-port unity -`).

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
GPU times are Lumière's own work per frame on the shared lab GPU (another instance was running),
not under `quiver lab gpu`.

| display | render | run | DLSS ok / fail | GPU | screenshot |
|---|---|---|---|---|---|
| 1920x1080 | 1280x720 | r23, r33 (rebased) | 4834 / 0, 4447 / 0 | 765 / 373 us | `img/lumiere-16x9-world-sr.jpg` (r23, moving) |
| 5120x1440 | 3413x960 / 3424x963 | r26, r32 (exact shape) | 5685 / 0, 4919 / 0 | 998 / 995 us | `img/lumiere-32x9-world-sr.jpg` (r26) |
| 2560x1600 | 1704x1065 | r30 | 0 / 0: left to the game | - | `img/lumiere-16x10-world-stretched.jpg` |

DLAA at the title (1920x1080): 2457 / 0 (r14). Lag 0 in every run.

- **16:10 is not upscaled yet.** On a display narrower than 16:9 Unity draws the whole frame
  (scene, UI layer, composite) at 16:9, 1704x959 inside the 1704x1065 back buffer, and its final
  copy places it with a viewport (`1704x959@0,53`): stretched with `Stretching=1` (the default),
  letterboxed with `Stretching=0` (r30, r31, capture r31 cap-001; `img/lumiere-16x10-world-*.jpg`).
  The shared engine expects the composite's target to be the render size, so it leaves those
  frames to the game (`the composite draws into a 1704x959 ... target: left alone`), and the
  picture is the render-size frame scaled up bilinearly: use DLAA on 16:10 for now. The fix:
  separate the scene size from the virtual back buffer's in the engine (DLSS at 1704x959 ->
  2560x1441, the game's copy viewport scaled by display/render).
- **32:9.** Hor+ (camera above), the HUD spans the full width (objective at the far left, button
  prompts at the far right), and the pause menu keeps its list in the middle with its panels over
  about 3700 of 5120 pixels, the world visible at the sides; nothing is stretched (r26;
  `img/lumiere-32x9-pause-menu.jpg`). The intro movies and the title were not checked at 32:9.

## Unity's graphics settings (static, live)

`Documents/Assassin's Creed Unity/ACU.ini` in the prefix (`drive_c/users/steamuser/...`), section
`[Graphics]`: `AdapterVendorID`, `AdapterDeviceID`, `MonitorDesc`, `DisplayWidth`, `DisplayHeight`,
`RefreshRate`, `WindowMode` (2 exclusive fullscreen, 1 borderless; live), `VSync`, `Stretching`
(1: a 16:9 picture fills a 16:10 screen; 0: letterboxed; live r30/r31), `EnvironmentQuality`,
`TextureQuality`, `ShadowQuality`, `SSAO`, `Bloom`, `AntiAliasingMode` (0 off), `Tessellation`.
In fullscreen `DisplayWidth`/`DisplayHeight` are ignored (above). For an Options/Sight surface the
Gaslight method applies (docs/GASLIGHT.md, "The game's settings code"): not done here.

## Not verified

- 16:10 and 4:3 with DLSS (above). Borderless (`WindowMode=1`) with SR: broken before the fixes
  (r16, UI drawn into 213x120), not retried.
- The mouse with the faked client rectangle (only pads were used), focus loss and return, the
  in-game resolution menu with SR, Balanced/Performance scales at 32:9 and the scale floor there.
- Gaslight live after the shared edits (it builds; every Lumière behaviour in the engine is behind
  a profile flag Gaslight leaves off).
