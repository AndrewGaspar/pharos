# Lumière: Assassin's Creed Unity

Lumière is the Pharos port for Assassin's Creed Unity (Ubisoft product 857, sold on Steam as app
289650, `ACU.exe`, AnvilNext 2.0, Direct3D 11 under DXVK). Unity is the AnvilNext game before
Syndicate, so Lumière shares Gaslight's proxy, options reader and frame recorder
(`src/ports/anvil11*.cpp`, docs/GASLIGHT.md) and its SR engine, with a Unity profile
(`src/ports/lumiere_profile.cpp`) and Unity's own desktop handling (`src/ports/lumiere_desktop.cpp`).

Each claim says how it was established. **Static** means read from files in the install (never
from the protected code). **Live** means seen in a lab run. **Measured** means taken from a
capture, log or timed run, with the run number.

## Quiver release

Lumière `0.1.0-dev.4` adds opt-in native HDR for mono Quiver streams.
Rayblaster lab r115 verified Unity's vault at the native iPhone mode of
2868×1320 at 120 Hz. The game produced the signed tone-map and HUD graph
at 3036×1320, and Lumière used the game's final-copy coordinates to
filter it into the FP16 scRGB swapchain. The independent Gamescope
capture peaked at 999.375 nits. The 16:9 Bink image fit within the
phone frame and peaked at 202.45 nits. [Quiver HDR setup](ANVIL11_HDR.md)

Desktop HDR (`[hdr] desktop=1`, Sight **HDR on this monitor**) gives Unity native HDR on a local HDR monitor of any size, with DLSS at any quality,
DLAA or upscaling off; Vert+ and the culling widening keep running, and HDR DLSS now records the
camera after Vert+. It runs in Unity since dev.11 (rayblaster lab, r134-r143, 5120×1440 and
2560×1600): [HDR on a desktop monitor](#hdr-on-a-desktop-monitor).
[Desktop HDR](ANVIL11_HDR.md#hdr-on-a-desktop-monitor)

SDR frame generation and stereo default to off.
`scripts/package-port unity -` builds the D3D11 proxy and includes the bundled
NVIDIA Super Resolution and Frame Generation libraries, the INI and the Quiver
options. [Frame Generation](FRAME_GENERATION.md)

The manifest names Ubisoft product 857. Quiver on Rayblaster resolves both that
product and `steam:289650` to its installed Steam copy, as confirmed by read-only
mod listings and vanilla plans.

- `dist/ports/unity-skip-intros`: a Quiver fix that hides the startup movies (live, r24).
- DLSS Super Resolution with the HUD at display size: working in-world at 16:9, 32:9 and 16:10
  (stretched or letterboxed, as the game places its 16:9 picture; below). `dist/ports/lumiere.toml`,
  `dist/options/lumiere.toml`, `dist/lumiere.ini` (`scripts/package-port unity -`).
- Any display shape and size, natively: shapes Unity refuses start (a phone's 2868x1320), the
  picture fills the display (Hor+ wider than 16:9, Vert+ narrower), and `[display] resolution` /
  `refresh` / `view` are live options ([Display shapes](#display-shapes), r49-r58).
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
  `WindowMode=2`, `Stretching`). Displays used: 1920x1080, 5120x1440, 2560x1600, 2868x1320,
  3440x1440, 1280x1024 and 2000x1200, all with `display.fullscreen`. Quiver writes `lumiere.ini`
  from its stored options at launch, so lab overrides are written into the install's copy after
  the launch (live: the mod re-reads it every 64 presents).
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

With a 1280x720 output at DLSS Quality, the private Wine DXGI test exercised Unity's exclusive
resize sequence before the first rendering buffer request. The mode list and first descriptors
reported 853x480. The monitor query reported 1280x720 and the first buffer was 569x320, so only one
of four synthetic HUD corner marks landed on that buffer. The monitor queries now use the same
display sizing logic as mode enumeration before renderer selection. When an unowned
exclusive chain resizes to a size from that table, the driver receives the physical mode and the
game sees the logical client and descriptor size. The same test then read 853x480 from both
descriptors and the first buffer and found all four marks. The first rendering buffer request
still selects the renderer (static ownership check and measured DXGI test).

On a 1280×720@60 desktop in exclusive fullscreen, r81, r86 and r87 selected the renderer and
listed 17 modes at DLSS Quality, then stalled before the first resize or game Present. Both
saved sizes, 1920×1080 and 1280×720, reproduced the stall, and Quiver reported a window frame
while the artwork splash was still visible and the renderer was at frame zero. The same r81
build reached its first Present on a 1920×1080 output in r82. With the same build and 720p lab
settings as r87, disabling SR let r88 reach its first game Present at 6.829 seconds and show the
title at 55.96 seconds. The earlier r78 started at native 720p and switched to Quality live,
with an 853×480 game render on a 1280×720 back buffer. The earlier r79 started at Quality and
had two refresh entries per output size. These runs isolate the failed cold startup on the
single-refresh 720p lab configuration. The exact engine rejection is unconfirmed.

The signature-checked Unity path now starts exclusive 1280×720@60 single-pane displays at
native size when SR asks for a smaller render size. The startup monitor queries, enumerated
modes and back buffer therefore agree. Once a full game Present succeeds and the renderer
reaches the existing 120-frame display-settings threshold, the configured scale goes through
the normal window-thread mode apply. If NGX reports a terminal failure before the switch, the game
keeps its native size and the requested configuration stays intact.

On Rayblaster, the combined SDR build `c6771a7` ran both saved modes on the same
1280×720@60 exclusive display with Quality already enabled. The renderer log reports the
first actual game Present at native size and the automatic switch about two seconds later.
The title screenshot and the `Kill the Assassin` objective identify the title and the loaded
vault. Two status samples 1.5 seconds apart, plus command overhead, confirmed live DLSS
evaluations at 853×480 to 1280×720 in the vault.

| Live run | Saved mode | First native Present | Title observed | Additional successful vault evaluations |
| --- | --- | ---: | ---: | ---: |
| r90 | 1280×720 | 6.963 s | 52.17 s | 99 |
| r91 | 1920×1080 | 6.777 s | 51.99 s | 105 |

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
- **Motion vectors.** The shared engine derives them from depth and the camera matrices.
  The Unity world traces establish the fallback's scope (see [Motion inputs](#motion-inputs)).
- **Depth.** R32F device depth, read where the linear-depth pass reads it (`depth_rt = 1`).
- **Protection.** `ACU.exe` is packed (static, above). Nothing was dumped, patched or analysed:
  everything above comes from the D3D11/DXGI calls and Win32 queries the proxy sees.

### Motion inputs

**Measured, Unity r13, r17 cap-002, r26, r31 and r76 cap-002.** The archived texture bindings
were indexed by resource identity, output slot, shader and deferred execution provenance.
These world captures used single-sample scenes at 1920×1080, 3413×960, 1704×959 and 1280×720.
r13 and r76 are known AA-off controls. The Unity tonemap `cebd49b1c7b69643` and depth resolve
`e690363c39f774e6` identify the trace set. The r78 and r79 Lumière runs record AA off in the logs
and provide SR images and receipts. The scratch `aaoff-a`, `msaa4-a` and `r78/cap-*` GPU traces
carry Syndicate's `24ba79c3ea437f5b` tonemap and serve as separate controls.

| Candidate | Result from the observed bindings and compiled shaders |
|---|---|
| RGB10A2 | The 256×256, eight-mip texture is written by `868ccde58d64ec55` as `g_TargetNormalmap` and bound at material slot t18. Unity's measured world had zero render-size RGB10A2 writes. The Syndicate AA-off and MSAA4 controls expose their packed motion targets at render size. |
| RG float | `63a52cee10ec1056`, `9395a1bf51a135c8`, `3a84f7b52f15695f` and `defaaa326ebebb3e` produce reduced-size min/max depth, with `g_MinMaxDepthOut` at u0. Unity's measured world had zero render-size RG writes. |
| Material G-buffer | `00de81350834be7c` reflection calls t0, t1, t3 and t15 albedo, normals, specular reflectance and miscellaneous material properties. The fifth MRT is `R11G11B10_FLOAT`. `43eca438b9fbf71e` writes zero there. Variants such as `529d868e95b0a320` and `b3086476154f45ab` write material RGB modulation and exposure-scaled RGB there. |
| Depth and single-channel auxiliary passes | `e690363c39f774e6` reads device depth and writes linear depth and device depth in separate targets. The render-size R32U compute chain `e1a2b742c35363fe` → `d9f5197512d0c9fa` → `cedfa58295aeb74f` produces ambient occlusion. The other render-size R32U writer `02aa2532e30d002e` uses current view depth and the culled volumes and volume-tile buffers. |
| `VelocityDirection` in DXBC reflection | The 32-byte structure is rain-particle state. VS `b2204684ec05ec00` reads it as `g_RainDropsSRV`. CS `6f7bd1b1848fb78c` integrates that particle state in a structured buffer. |

The observed Unity AA-off path supplies depth and camera data for SR and FG. Its audited world
targets yielded zero verified per-pixel motion sources. The old trace's stencil fields stop at
enablement, and the traced SRV slots show zero stencil-plane reads. Stencil-to-motion semantics
need a separate measured witness. Of r13's draws sharing the main depth surface, 12,867 indexed
or instanced geometry draws used the same five G-buffer attachments across 35 pixel shader
variants.

**Targeted lab check for TXAA.** A confirmed Unity TXAA world capture remains pending. At one
disposable viewport and checkpoint, set `[graphics] antialiasing` to 0, 3 and 5 with both DLSS
features off. Record `quiver lab call lumiere game` and the world sample count for each mode. Use
a fixed camera with a moving actor, then yaw over fixed scenery as the camera-only control.
Trigger `quiver lab call lumiere capture 2`. Put relevant VS, PS and CS hash prefixes in
`cbwatch.txt` in the run folder. Watched stages include their full resource tables, along with
per-MRT write masks and draw stencil
reference, masks and front/back operations. Use an initial capture to find any new shader hash.
A candidate motion source needs a completed writer, previous position or transform, verified
scene mapping, and motion sign and scale measured against both controls. To use it with SR or
FG, also verify a fresh write in AA Off and in each stereo eye.

### The minimap in 3D

Until dev.18 the minimap showed no map in 3D, only a dark field with a horizon across it; its frame, arrow and icons were right (live, dev.16 and dev.18, 2026-12-28, 3840x1080,
same spot as r116; flat it is right in both). The cause, from the captures of earlier runs:

- The game draws the map after the scene, in 14 to 19 draws into a 256x256 RGBA8 target of its own, and then the HUD (r116 cap-001, r106 cap-001).
- For the map it uploads another camera into the b2 already bound and doesn't bind it again: orthographic (row 13 is 0 0 0 1), straight down from 100 m, size
  256x256, row 22 zero, unit exposure in row 35 (r76 cap-001 and eleven other flat captures).
- In 3D our private copy of the world camera is bound in b2's place. `camera_uploaded` puts the game's buffer back only for the flat HUD camera. In the 3D
  capture r104 cap-002 the HUD draws read the game's 608-byte buffer, and all 38 map draws, 19 in each eye, our 768-byte copies with the world's perspective.

Syndicate has the same 256x256 pass but binds a buffer of its own for it, in 3D too (r116 cap-001: map 656 bytes, HUD then still 768), and its minimap looks the same
flat and in 3D (dev.21 and dev.22).

**The fix** (Lumière dev.19, Gaslight dev.23; live, lumiere r176, 2026-12-28, the same spot: the whole map shows the city, the same in both eyes; Syndicate's is
unchanged, gaslight r224): `camera_uploaded` puts the game's buffer back for the map's camera too (`map_camera`,
`src/ports/anvil11_stereo_camera.h`): orthographic and straight down. The shadow cascades, and render-size cameras in Syndicate, are orthographic but tilted. They
are left as they are: an eye never moves them anyway, and giving the buffer back there could leave a world draw after them without its eye.
Offline check on every b2 the captures of both games recorded (`tools/lumiere/flat_camera_check.py` | `flat_camera_check`): all 152 and 288 bindings of the map's
camera and all 60 and 232 of the HUD's are recognised, and none of the 10,479 and 17,899 others, full-map and pause captures among them. No capture is known to
show Eagle Vision, so that wasn't checked.

### Stereo camera constants

Unity's full 608-byte b2 uses the same transforms as Syndicate's 656-byte block. The r13, r16,
r17, r18, r21, r26 and r31 frame traces show the world eye in rows 0 and 22, view-to-world in
rows 2–5, world-to-view in rows 6–9, and the projection and inverse pairs listed above. An
immediate `Draw(6,0)` with VS `1a75d1a62893c86e` and PS `e690363c39f774e6` provides a known
world-camera witness. It bound the same full b2 to both stages and wrote two single-sample R32F
targets at the viewport extent. The observed deferred lists also bound the full block at b2
through the vertex, pixel and compute stages. For example, 30 of the 138 executed lists in
`r17 cap-002` contained at least one such binding. The traces show no partial b2 ranges for
this block size. Some deferred contexts reused the same resource for both the 1920×1080 main
perspective camera and a 2048×2048 orthographic shadow camera across lists. The recorded buffer
contents and render extent distinguish those uploads.

The offline camera checker accepted 19 distinct Unity blocks from those seven traces. With
64 mm eye separation and 4 m convergence, the maximum horizontal projection error against the
analytic disparity at 1, 4 and 20 m was 0.002843 px. The additional world-space round-trip error
was at most 0.000025 units. The checks also covered byte-identical zero separation, preservation
of rows 31 onward, and rejection of incompatible byte counts, projections and eye positions.
These checks validate the camera transform on recorded data.

Rayblaster r76 `cap-001` and `cap-002` traced all 22 native and nonzero-stereo draws into the same
2× MSAA HUD target. In mono the game overwrote the immediate b2 with a fixed camera basis and
zero origin. The nonzero left eye still had the larger private world-camera buffer bound during
those draws. When the game uploads the verified HUD camera, the fix rebinds the native buffer in
only the stages still using a replacement of that buffer. The recorder also replays those
bindings for the right eye.

Rayblaster r78 ran the same 1280×720 vault scene on `ace3ece`. At 64 mm eye
separation the saved native pair retained all four face-button glyphs. The objective
had 201 bright pixels at centroid (85.32, 468.24) in mono and in each eye. The r76
pair had zero bright pixels in the same region. The 12-frame DLAA controls used
zero and 64 mm separation. At zero, all 921,600 pixels matched between eyes. At
64 mm, the mean absolute channel difference was 3.91 out of 255 and the HUD glyph
masks retained at least 0.982 intersection-over-union with the mono reference.

The 64 mm Quality run at 853×480 internal and 1280×720 output failed the
right-eye image check. At simulation frame 12584 the SR receipt recorded two
successful evaluations, both immediate depth cameras and equal jitter
(0.375, 0.055556). The saved left eye contained the scene and HUD. All 921,600
RGB pixels in the saved right eye were black, and the packed output reproduced
that black pane. These vault runs used half-SBS and frame generation off.

Rayblaster r79 captured the render stages separately. In frame 6342 both eyes
had a visible scene, a reconstructed image and a complete HUD composite. The
left composite survived the game's final copy byte for byte. The right final
copy contained zero nonblack pixels at 1280×720. Bypassing the mod's final
copy in frame 6491 also produced a black right eye. The candidate copies the
complete display-sized composite to a private texture while each eye still
owns it. When the scene occupies only part of the display, it saves the
composite at scene size and uses the viewport of that eye's matched final
copy to place it. A host test checks placement against r35's letterbox,
r53's phone viewport and r56's ultrawide viewport. A live Quality stereo
retest is pending.

A Proton/DXVK test exercised the post-HUD path in both ports at 640×360
per eye. The fixture supplied two known composites and left the old output
black. The corrected eye textures matched all 230,400 expected RGB pixels
in each eye. The 1280×360 HypXRland scanout preserved 0 and 12 pixels of
scene disparity for RGBA and BGRA inputs. The stationary HUD marker moved
by at most 0.20 pixels after display filtering.

In the r78 vault captures, eight registered opaque regions gave 95th-percentile
left/right differences of 0.47 luma codes at native resolution and 0.41 with
DLAA, at 64 mm separation. The original zero-separation eyes were identical.

### Rayblaster vault verification

Rayblaster r82 on `972a9ea` ran Quality DLSS at 1280×720 to 1920×1080.
Both eyes evaluated successfully on frame 2516, and the saved half-SBS
image matched the packed eyes at every pixel. Both eyes showed the vault,
the objective and controller glyphs. Phase correlation on those HUD
regions measured less than 0.001 px displacement between the native-size
eyes. The pause menu entries had less than 0.05 px displacement along
each axis in the half-width panes. The blurred scene behind the entries
still differed slightly between eyes.

With 3× frame generation enabled, the next live trace recorded all 30
complete batches and no out-of-order presents. All 40 sampled generated
bands had two visible, distinct panes. Present intervals had a median of
16.65 ms. The low-speed pan did not yield enough qualified matches for a
motion interpolation measurement.

### Full-width Rayblaster gameplay

Rayblaster r84 on `5c30038` used the game’s 1920×1080 eye on a 3840×1080
Quiver side-by-side carrier. The captured startup movie filled both
1920×1080 panes, and all 2,073,600 pixels per pane matched. In the vault,
both Quality and native stereo frames packed their distinct 1920×1080
eye images exactly. The four controller glyph rings retained their
positions and measured 35×35 pixels in each eye, with the B glyph 36×35.

Two gameplay pans each produced 30 complete 3× batches. All 40 sampled
generated bands in each trace showed both visible, distinct eyes. Median
Present intervals were 16.67 ms at Quality and 16.67 ms at native
resolution with Super Resolution off. These are measured 60 Hz headless
display results on Rayblaster, with the game’s own vault save.

Live r93 repeated the full-width test on the combined SDR build `c6771a7`.
The NVIDIA startup movie and the Unity title each matched across both
1920×1080 panes. Both vault snapshots again packed the two distinct eyes
exactly and kept the objective and controller glyphs aligned. The native and
Quality pans each returned 30 ordered 3× batches, with 40 of 40 sampled
generated bands showing two visible and distinct eyes. Tracked motion in
both eyes progressed through the expected intermediate positions. Median
DXGI Present spacing was 16.673 ms at native size and 16.682 ms at Quality.
After an F9 off/on interval, the gap between generated presents was 17.227
and 17.219 ms in the first two recovered batches. The separate one-Present
interruption recovered both histories with gaps of 17.031 and 16.735 ms.

### Later-memory lab fixture

Rayblaster r83 tested the public MSoniSama Sequence 3 Ubisoft Connect save
in the disposable Steam Unity instance. The staged two numbered files
matched the archived checksums. After pressing A at the title, the game
opened the first-run Helix selection with *The Tragedy of Jacques de Molay*
available. It did not offer a later Paris continuation. This establishes
that the supplied files did not provide the intended checkpoint in this
specific Steam lab. The original numbered files, upload markers and game
INI were restored and verified byte for byte after stopping the test.

In r89, ordinary controller input from the original vault cleared the two
remaining prologue encounters, played the Bishop cinematic in its authored
story sequence, and reached controllable outdoor Versailles in Sequence 1
Memory 1. This 1920×1080 mono run confirms the story route. The numbered save
contents still matched the vault after a graceful exit. A 450-second watch
saw no numbered file events through the garden and the apple objective after
owner-write permission was restored. A restartable Versailles checkpoint
still needs a separate live verification.

Rayblaster r101 used the fixed Quiver fixture installer. The six
original save files matched the stopped clone by hash and were
owner-writable before launch. A watcher armed before boot observed
the game close `2.save.tmp`, rename the previous canonical save and
publish a new `2.save` as the first courtyard objective completed.
After a graceful exit, fresh run r102 used the untouched working save.
Continue loaded the first courtyard duel with the parry prompt, and
the player responded to controller input. The sealed four-file
`lab-courtyard-cold-r102` fixture matches the stopped r102 clone and
provides a verified starting point after the vault traversal. The
original clone, save bytes and modes, and display settings were
verified after restoration.

Rayblaster r110 installed that sealed courtyard fixture in the disposable
clone and reached the same duel after a fresh Continue. It completed both
duels, played the original Bishop cinematic and reached young Arno in
the Palais de Versailles. The preboot watcher saw a distinct canonical
slot-2 publication as Sequence 1 Memory 1 became playable. After a
graceful exit, r111 Continue explicitly identified Sequence 1 Memory 1,
loaded the Versailles gallery, and responded to movement and camera
input. The new four-file `lab-versailles-cold-r111` fixture matches the
stopped r111 clone. Save bytes and modes, clone configuration, and the
earlier sealed fixtures were verified after the original lab was restored.
Rayblaster r112 installed the sealed Versailles fixture and cold-continued
into the same gallery for the natural HDR frame-generation comparison.
The stopped restore check again matched the six original save hashes and modes.
[Natural HDR frame-generation measurements](ANVIL11_HDR.md#first-live-hdr-frame-generation-comparisons).

## The render size (live, r14-r33)

Lumière uses the shared [device ownership and display mode rules](GASLIGHT.md#which-device-owns-the-renderer).
The paired synthetic Framework tests covered the probe-first and probe-second cases with the same
Lumière proxy. Real Unity startup and scene presentation still need acceptance after this change.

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
  resize to the real desktop size a back buffer at the render size. At render scale 1 it changes only the shapes the game refuses ([Display shapes](#display-shapes)); the client rectangle and `WM_SIZE` then carry the real size.
- **Exact shape.** At 2560x1600 and scale 0.667 the per-axis size 1707x1067 makes the game exit
  9 s after launch (r27); 1600x1000 (scale 0.625, r28) and 1704x1065 (r29) run. The profile flag
  `exact_shape` showed each mode as a whole multiple of its reduced aspect (r30, r32, r33). It is
  replaced by `mode_shape`, which follows the game's own rule ([Display shapes](#display-shapes)):
  the game is shown 1708x1067 and renders 1707x1067 (r52).

## FSR 3.1 (built, not run in Unity)

Lumière shares the anvil11 engine's AMD FSR 3.1 upscaling and frame generation with Gaslight. The
keys are `[upscaler] backend=auto|dlss|fsr` (live), `fsr_sharpness`, `fsr_fp16` and `[fg]
backend=auto|dlss|fsr`, on the Options page "Upscaling and frame generation".

**Not run in Unity.** Rayblaster, where the `lumiere` instance lives, didn't answer for the whole
session (2026-12-12). The code paths are the ones Gaslight verified on framework (r5-r14).

**Shader compiler.** Neither Syndicate nor Unity ships a d3dcompiler_47.dll (static: Syndicate's install folder; for Unity,
no `d3dcompiler*` file in the `lumiere` lab clone of the Steam install on rayblaster, 2026-12-15). Since dev.8 the FSR
shaders are precompiled into d3d11.dll, so no compiler is needed at runtime ([FSR.md, "Precompiled shaders"](FSR.md#precompiled-shaders)).

The Gaslight results and the run Unity still needs are in
[FSR.md, "Gaslight and Lumière"](FSR.md#gaslight-and-lumière-anvil11).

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
| 2868x1320 | 1912x880 | r39, r40 (DLAA), r41 (no mod) | the game exits 9 s after launch, also without the mod (below); runs since r53 ([Display shapes](#display-shapes)) | - | - |

DLAA at the title (1920x1080): 2457 / 0 (r14). Lag 0 in every run. r34-r39 run the scene-size
engine (below); r37 and r38 check that 16:9 and 32:9 are unchanged by it (scene = render size).

- **32:9.** Hor+ (camera above), the HUD spans the full width (objective at the far left, button
  prompts at the far right), and the pause menu keeps its list in the middle with its panels over
  about 3700 of 5120 pixels, the world visible at the sides; nothing is stretched (r26;
  `img/lumiere-32x9-pause-menu.jpg`). The intro movies and the title were not checked at 32:9.
- **2868x1320 (a phone's shape, 2.17:1): Unity did not start** (fixed since r53: [Display shapes](#display-shapes)). With Lumière at Quality (shown
  as 1912x880, the exact shape 8 x 239:110; the floor stays at the scale since 1280x720 and
  1280x800 are shown), the game creates its swapchain, lists the modes and exits 3 s later, 9.4 s
  after launch, before the title (r39). It exits the same way with DLAA (no scaled desktop, r40)
  and with no mod at all (r41, 9.1 s): the shape is the game's own limit, not the port's.

## Frame Generation

Lumière shares Gaslight's experimental DLSS-G path. For a letterboxed or stretched scene, the
matched final copy supplies the viewport. The mod uses that region's colour with scene-space
depth and motion. It places the interpolated pixels back into the real image and preserves
the original pixels outside the viewport. With half- or full-SBS, each eye supplies its own
input and receives its own interpolation. A missing viewport, unmatched eye pair or invalid
extent produces a regular Present and restarts generation history (code inspection).

On Framework's RTX 5070 Laptop, the D3D11 interop test cropped and placed an off-centre
1040×576 scene at (111, 49) inside each 1280×720 eye. All 921,600 pixels per eye matched the
expected composition and both original images stayed byte-identical. The test rejected unequal
eye rectangles, out-of-bounds and zero-size viewports. In a separate NGX check at the cropped
size, 5× generated four distinct, ordered images per eye while holding a 96-pixel target
disparity to within 0.015 pixels. The fitted path still needs an in-game phone and tall-display
check. [Gaslight Frame Generation](GASLIGHT.md#frame-generation)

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

This is what the game does with `[display] view=game`. The default, `view=extend`, fills every
shape instead ([Display shapes](#display-shapes)): the 16:9 rectangle comes from a value in the
renderer's config, not from code, and Vert+ is done on the camera buffer.

## Display shapes

Lumière renders Unity natively at any display shape and size: the picture fills the display with
no bars and no stretch, wider shapes see more to the sides (Hor+), narrower ones more above and
below with 16:9's horizontal view kept (Vert+), and shapes the game refuses (a phone's 2868x1320)
start. Code: `src/ports/lumiere_desktop.cpp` (`mode_shape`), `src/ports/lumiere_game.cpp` (frame
fit), `src/ports/anvil11_sr.cpp` (`client_of`, Vert+). Found statically in a dump of the running
game's code (r46; the user allows dumping a lab process; dumps stay in the gitignored `build/re/`),
then checked live. The protected sections (`.UBX0`, `.UBX2` past the game's code) were not read.

### Why some shapes exit (static r46, live r48, r49)

- **Aspect classes.** When the game lists display modes (`0x215c270`, called from Settings::Apply
  at `0x215afb6`; the desktop's mode is added as one more entry, `0x22f0ad0`), each mode goes
  through `0x215c0b0(w, h, &key)`: `r = floor(w / h * 100) * 0.01`, compared within 2^-23 with
  the doubles at `0x3096870..0x3096890`: 1.25 -> 5:4, 1.33 -> 4:3, 1.77 -> 16:9, 1.6 -> 16:10,
  2.33 -> 21:9. Any other shape calls `0x21f6ba0` (Surround setup): after AMD's and NVIDIA's
  multi-display queries, a shape of w / h >= 2.3 (float at `0x2e85ac0`) counts as side-by-side 16:9
  screens (renderer `+0x18` = 1, `+0x1c` = h * 16 / 9, `+0x20` = w / (h * 16 / 9)) and gets the
  key (100, 100); otherwise the mode is **left out** of the tables (`0x5232c60` per output,
  `0x5232c80` output -> class lists, `0x5232c88` class -> resolution lists).
- **The exit.** ResolveMode (`0x216c830`) then finds no entry for the desktop's mode and returns
  -1; the WM_APP handler (`0x2178f80`) passes it to ChangeDisplayMode (`0x22f11a0`), whose lookup
  (`0x2305ee0`: `imul edx, edx, 0x1c` with index -1) reads outside the table: access violation at
  `0x2305ef3` on the main thread (live r49, Lumière's lab-only exit watch: a vectored exception
  handler and a hook on `NtTerminateProcess`, `src/ports/lumiere_lab.cpp`; call chain
  `0x22f121c` <- `0x2178fae`).
- That explains every case seen: 2868x1320 (2.17, r39-r41, also without the mod) and 1707x1067
  (1.5998 -> 1.59, r27) exit; 1704x1065 (1.6, r29), 1920x1080, 2560x1600 and 5120x1440 (3.55,
  Surround) run.

**What Lumière does** (profile hook `mode_shape`, Lumière only): every display mode the game is
shown (mode list, monitor info, system metrics, `EnumDisplaySettings`, `GetDeviceCaps`) keeps its
size when its shape has a class, and otherwise is shown at the nearest class's shape at the same
height (1707x1067 -> 1708x1067; 2868x1320 at Quality: 1912x880 -> 2024x880, 2.3, Surround). The
game picks that mode, which the engine maps back to the real one for the swapchain. Its window's
client size (`GetClientRect`, `WM_SIZE`) is the real mode at the render scale (1912x880), and the
game then resizes to that, so it renders the display's true shape (r53: `game's ResizeBuffers(1,
2024x880)`, then `(1, 1912x880)`, `swapchain is 2868x1320`). This replaces the earlier
`exact_shape` profile flag.

### The frame fit (static r46, live r50, r52)

- The renderer is a global (pointer at RVA `0x523e648`, read through the WM_APP handler's
  `mov rbx, [rip+...]` at `0x2178f96`); its config is at renderer `+0x50`. The config's int
  `+0xc0` is the **frame fit** every view takes (`0x2226e80` copies it into view `+0x244` when it
  differs; `0x21f69c0` turns it into the view's normalised rectangle at `+0x29c`; the final copy's
  viewport, `0x22edd0e`, uses it too): 4 = untouched, 1 and 3 = a 4:3 rectangle, 2 = a 16:9
  rectangle (scaled by the Surround screen count when `+0x18` is set), anything else = the whole
  back buffer. The game sets 2 (live r50: `02000000` at config `+0xc0`). Stretching is config
  `+0xda` (from the settings' `+0x7d`, `0x21826bc`).
- Live r50 (2560x1600, Quality): writing 0 there at the main menu re-laid the menu at once; in-world
  the scene filled 1704x1065 (`the game draws its scene at 1704x1065 in its 1704x1065 back
  buffer`), with the projection's x/y scale 1.52 / 2.44 (capture r50 cap-001, camera row 10/11:
  aspect 1.6, the vertical field of view kept, so 16:10 sees less to the sides than 16:9).
- `[display] view=extend` (default) writes 0 each frame it is not (log `game: frame fit 2 -> 0`);
  `view=game` puts the game's value back (live r52, both ways). Byte checks: the WM_APP handler,
  `0x2226e70`, `0x22edd0e` and the fit function's head; a mismatch leaves the option off with a log
  line.

### Borderless: the scene's size and the middle third (static r135 dump, live r164-r168)

- **The scene keeps its old size after a live change.** Each frame Unity compares its back buffer with the
  window's client size (`0x22f1250`). With window mode 1 (borderless) it then takes the scene's size from the
  current settings (`+0x40`, `+0x44`), not from the window. A mode request resolves those against the mode list
  read at startup. A size and refresh rate that aren't in it together become the desktop's mode. So after
  a live render scale change the back buffer had the new size and the scene the old one: r164 (1280x720 at
  120 Hz, the list had 60 Hz), r166 and r167 (`the composite draws into a 1440x810 ... target, not the 960x540
  scene: left alone`). DLSS and Frame Generation stopped until the next start. dev.16 has the fault too (r167).
  In exclusive fullscreen the scene followed (r44, r45, r54, r90, r92). Syndicate's follows in
  borderless too (Gaslight r212).
- **The fix (dev.18, not yet run in the game).** After Lumière's first mode request, the current settings' width and
  height follow the back buffer in borderless mode without HDR (`follow_buffer`, `src/ports/lumiere_game.cpp`; log
  `game: borderless scene size`). A lower resolution chosen in the game's own menu is then overridden while
  borderless. The game saves its settings on every apply, so `ACU.ini` gets the person's `DisplayWidth` and
  `DisplayHeight` back when it holds Lumière's.
- **The middle third.** In borderless mode Unity's last pass draws into the middle third of the back buffer
  (docs/ANVIL11_HDR.md, r16, r94, r105). HDR corrects it, and DLSS's own copy covers the display. Without HDR,
  every frame DLSS didn't take was squeezed: the startup videos, and the world after the fault above (r164, r166,
  r167). dev.18 corrects the viewport there too (`widen_third`, `src/ports/anvil11_sr.cpp`; the viewport test is
  checked in `tools/gaslight/stereo_scene_placement_check.cpp`). Why the game picks a third is not known.

### Vert+ (live r52)

With the whole back buffer the game keeps its vertical field of view, which is Hor+ for wider
shapes and loses width on narrower ones. The SR engine's `set_vert_plus(16/9)` (Lumière, while
`view=extend`) scales the main camera's clip x and y by k = aspect / (16/9) in every upload of the
camera buffer (the projection, both view-projections, and the inverses' first two columns), before
the jitter, so DLSS's motion vectors and the UI pass's world markers see the same camera. At
2560x1600 the horizontal view then matches the game's 16:9 picture and the view is taller (r52,
[game's 16:9 stretched vs extend](img/lumiere-16x10-extend-vs-game.jpg): the building at the left
and the brazier at the right sit at the same columns; the game's picture is stretched 11 % vertically).
The "Run" prompt over Arno and the off-screen target marker stay where they belong.

#### Culling (static r113, r116, r119; live r125-r128)

Unity culls on the GPU with constants of its own, not with b2's projection, so widening b2 alone
widened the picture but not what is drawn in it: geometry in the added margins (the outer 64 px
on each side and 40 px top and bottom at 1280x800, k = 0.9) popped in and out (the Deck stream
report, 2026-12-20, dev.7 with DLSS Quality; first seen in r116). Found statically in the
compute shaders' disassembly and the constant buffers of the r113 (vault, 2868x1320), r116 and
r119 (Versailles gallery, 1280x800) frame traces:

- **Frustum planes, cb8 (560 bytes)** of the instance and triangle culling shaders
  (`ed7163eb`, `0b699c2b`, `37f3ba9a`, `63a6e9a8`, `f9e8fb51`, `b7e934b4`, `4b510fd1`):
  row 0 the eye, row 1 the camera's back vector, rows 2-17 up to 16 planes (unit normal pointing
  out; a box wholly on a plane's positive side is culled), rows 18-33 "anti" planes, row 34 the
  counts and flags (16: test the planes, 4: test occlusion). The main camera has 6 planes (near,
  x pair, y pair, far) and no anti planes; the shadow cascades have orthographic boxes with the
  previous cascade as anti planes. The same buffer is refilled for several cameras in a frame.
- **Occlusion camera, cb7 (272 bytes)**: rows 1-4 world -> clip (x, y, depth, w) project each
  box into a 512x256 depth pyramid (row 5: its size and mips) built from the depth the main
  camera drew with b2 (r113: the pyramid's producer and its consumers bind the same b2). Left
  native, the test looks up the pyramid 11 % away from where the box is, toward the edges: it can
  hide objects anywhere off-centre, not only at the edges.

In the r116 Vert+ capture the main camera's planes ended 64 px inside the left and right edges and
40 px inside the top and bottom, and cb7's clip rows were b2's divided by 0.9 (relative difference
0.111).

**The fix** (`src/ports/anvil11_vert_cull.h`, applied in the SR engine's Map/Unmap and
UpdateSubresource hooks as each buffer is uploaded): the main camera's x and y planes are
rewritten as W ± kX from the uploaded pair (which also holds for an off-centre frustum), and cb7's
rows 1 and 2 are scaled by k, exactly as b2's. A buffer is taken as the main camera's only from
its contents: 6 unit planes whose near and far planes face along the back vector, two
perpendicular symmetric pairs, y scale / x scale = the scene's aspect within 0.5 %, an eye not at
the origin (the synthetic HUD camera's, whose b2 Vert+ also leaves alone); for cb7 a perspective w
row, perpendicular x and y rows of the scene's aspect, and a whole pyramid size. Everything else
(shadow cascades, the top-down camera, the HUD camera) is left as written. Vert+ itself now waits
for one of the culling shaders above to be created (`sr: culling shader ... created` in the log):
on a game whose shaders differ, the camera stays native (the game's vertical field of view: 16:10
then sees less to the sides than 16:9, but nothing pops). This replaces the earlier special case
which kept the native camera only at 1280x800 SDR mono with SR and FG off (80318d0): with DLSS on,
as in the report, Vert+ stayed on and culling stayed native.

Offline check (`tools/lumiere/vert_cull_check.py` | `vert_cull_check`, built from the same
header): in r116 cap-001 (Vert+ on, k = 0.9) all 74 main-camera cb8 uploads and all 50 cb7 uploads
are widened, and the 60 + 52 of other cameras rejected; the widened planes end within 0.0001 px of
the display's edges (before: 64 px and 40 px inside) and cb7's clip rows equal b2's to 8e-8. With
b2 widened in the checker, r119 (1280x800, the native Deck mode) gives the same counts and
agreement, and r113 at k = 0.8 (a 2868x1320 frame, 188 + 50 main-camera uploads) ends within
0.0001 px with no other camera touched. With k = 1 nothing changes.

Live (rayblaster lab, the Versailles gallery fixture `lab-versailles-cold-r111`, virtual clock).
The lab verb `quiver lab call lumiere sr cull fix|off|none` switches, for A/B only, between the
fix, culling left native (the old behaviour) and the main camera's GPU culling turned off (no
planes, no occlusion: everything in view is drawn, the reference). The camera was turned with the
pad's right stick in steps of about 2.4° (`quiver lab pad lumiere seq "rstick=0.42,0 200ms;
neutral"`; `quiver lab turn` does not move Unity's camera) and at each pose one screenshot was taken
in each mode; the table gives the mean absolute difference (0-255) from the reference in the outer
10 % of each side. The moving scene (cloth, people, light) alone gives 1-3 there and 1-5 in the
centre.

| run | display, SR, window | k | poses (edge) | native culling: worst side | fix: worst side |
|---|---|---|---|---|---|
| r125 | 1280x800, DLSS Quality (853x533), borderless | 0.9002 | 15 + 11 (left), 11 (right) | left 7.50, right 18.75 | 1.63 |
| r126 | 2560x1600, DLSS Quality (1707x1067), exclusive | 0.8999 | 15 (left), 11 (right) | left 9.56, right 9.15 | 2.88 (centre 5.00 at that pose) |
| r127 | 1280x800, SR off, exclusive | 0.9 | 13 (left) | left 11.82 (13.5 % of the band off by more than 24) | 2.13 (centre 4.71) |

With native culling the margins lose walls and door frames (the sky shows through) and get them
back a step later; with the fix the image equals the reference to the
scene's noise at every pose, in every run, and no fix margin differs more than the centre at that
pose ([left and right edges, r125](img/lumiere-vert-cull-edges.jpg): before, after, no culling;
the green line is where the native frustum ended). Capture checks of the same runs (one frame,
`quiver lab call lumiere capture 1`, the culling dispatches' cb8/cb7 against their b2, b2
unjittered): r125 cap-001 112 dispatches, 60 main-camera cb8 and 36 cb7 uploads widened, planes at
the display edges within 0.001 px, cb7 equal to b2 to 1e-15; r126 cap-001 138 dispatches, 78 and
50, 0.0001 px, 1e-16; r127 cap-001 (SR off) 134 dispatches, 74 and 50, 0.0001 px, exact. The
counters in `quiver lab call lumiere sr` (`vert.planes`, `vert.hzb`: main camera, other cameras)
kept climbing in all three runs (r126 after about 28000 frames: 204458 / 163577 and 350891 /
704439). At 1920x1080 (r128, DLSS Quality 1280x720, k = 1) nothing is widened: counters 0, no
`culling frustums widened` log line, and in an in-world capture (cap-002, 201 dispatches) every
cb8 and cb7 upload is as the game wrote it.

The first build widened cb8/cb7 whenever Vert+ was on. In r125, switching SR off live in
borderless left the game rendering at 853x533 at 1280x800 output, so `main_view` rejected b2
(its size row no longer matched the render size) and b2 stayed native while the culling buffers
were widened (cap-002: planes 47 px outside the picture, cb7 off by 0.1). The culling buffers are
now widened only within two frames of a main camera Vert+ widened, with that camera's aspect, so
both stay native together (static; the live SR toggle was not rerun with this build, r127 starts
with SR off).

Not widened (static, r116 cap-001): other passes that still take the native projection, so they
compute their effect for a camera 11 % narrower than the picture at 16:10. Quarter-resolution
full-screen passes with their own b2 (320x200, VS `43503d98`, PS `c929c308` and `5f09b0eb`);
the volumetric passes' b2 sized to their atlas (`a26ef1de`, `6b44d669`, `a2cb510a`, `d614203f`,
`438eba13`, `e1d7d6c3`, `a84c7516`, `e70997d5`, `178e9a03`, `705a5035`) with their view rays in
cb8 (64 bytes) and cb6 (4912 bytes, rows 298-299); and the inverse scales (1/sx, 1/sy) of the
ambient occlusion chain and other screen-space compute passes (cb5: 112 bytes in `e1a2b742`,
`d9f51975`, `cedfa582`, `c5ef2708`, `261b844c`, `8ee2d747`, `670e39f9`; 7008 bytes in `443e5180`;
5200 bytes rows 320-321 in `b4b57b82`, `cffa2faf`). None of these decides what geometry is drawn.
Widening the camera where the game builds it (its vertical field of view) would cover them all and
any CPU-side culling, but needs the unpacked rendering code (a lab dump; the r46 snapshot is gone).

Stereo uses the same widened b2 upload for both eyes. The Map/Unmap and UpdateSubresource hooks
record the bytes after the mono projection change. The stereo replay checks that the upload's
scale matches the current view, moves each eye from that projection, then applies render-pixel
jitter for SR. The depth witness and previous-frame motion use each eye's unjittered camera.
World markers inherit that same unjittered projection. The synthetic flat HUD camera also
matches the main perspective and render-size signature in r50 and r76, so it keeps its own
projection and exposure. A display projection change restarts stereo capture and temporal
history.

Offline checks used six real r50 world-camera blocks at 1704×1065 and four flat-camera blocks
from r50/r76. The 24 world cases included the archived dimensions and 5:4, portrait and 16:9
projection controls. Across both eyes the largest framing, disparity and jitter differences
from the analytic positions were below 0.003 render pixels. The zero-separation control was
byte-identical to the widened mono world camera. The inverse round trip differed by at most
0.00012 world units, and previous-eye reprojection by less than 0.00003 render pixels. Stereo
preserved the clip depth and W rows exactly. Applying the Gaslight shadow-resolve signature to
the recorded r50 world views yielded zero matches. The stereo camera guard also rejected all
four orthographic depth cameras and both quarter-resolution perspective cameras from r50.
Off-axis shadow coverage and HUD placement still need an in-game stereo image check at narrow
aspect ratios.

### Results (Quality unless noted, real clock, in-world prologue; `sr: frames` line)

| display | shown / render | run | DLSS ok / fail | framing | HUD | screenshot |
|---|---|---|---|---|---|---|
| 1920x1080 | 1280x720 / 1280x720 | r60 | 22542 / 0 | as before (at 16:9 the 16:9 rectangle is the whole frame) | unchanged | - |
| 2560x1600 (16:10) | 1708x1067 / 1707x1067 | r52 | 39107 / 0 | Vert+: the same width as the game's 16:9 picture, taller; `view=game` back to the stretched 16:9 picture live | full frame, true aspect (no longer stretched 11 %); markers on their targets | [extend](img/lumiere-16x10-world-extend.jpg), [game vs extend](img/lumiere-16x10-extend-vs-game.jpg) |
| 2868x1320 (phone, 2.17) | 2024x880 (2.3) / 1912x880 | r53, r54 | 27330 / 0, 17148 / 0 | Hor+, starts (exited before, r39-r41) | full width with margins; menus in a 16:9 middle | [world](img/lumiere-phone-2868x1320-world.jpg) |
| 5120x1440 (32:9) | 3413x960 / 3413x960 | r55 | 14145 / 0 | Hor+ (as before: Surround shape) | full width (objective left, buttons right); menus in the middle | [world](img/lumiere-32x9-world-extend.jpg) |
| 3440x1440 (21:9, 2.39) | 2293x960 / 2293x960 | r56 | 21346 / 0 | Hor+ | full width | [world](img/lumiere-21x9-world.jpg) |
| 1280x1024 (5:4) | 854x683 / 853x683 | r57 | 5144 / 0 | Vert+ (k = 0.70): 16:9's width, much taller | inset from the edges; "Follow" over de Molay | [world](img/lumiere-5x4-world-extend.jpg) |
| 2000x1200 (5:3, no class) | 1280x800 (1.6) / 1333x800 | r58, r59 | 20455 / 0, 26130 / 0 | Vert+ | as 16:10 | - |
| 2000x1200, DLAA (live from Quality) | 1920x1200 / 2000x1200 | r59 | (in the above) | Vert+ | as 16:10 | [world](img/lumiere-2000x1200-dlaa-world.jpg) |

### Live display options (live r54)

`[display] resolution` and `refresh` work as in Gaslight (`game | desktop | WxH`, `game | max |
Hz`), through the game's own apply path. The desktop faking follows the mode the game is asked
to switch to (the engine's `display_size`), so the window's messages at the new mode are told
scaled too: r54 at 2868x1320, `resolution=1920x1080` -> `the swapchain is 1920x1080`, the game
renders 1280x720, DLSS 1280x720 -> 1920x1080, and `resolution=desktop` back to 2868x1320 /
1912x880; 0 DLSS failures over 19800 frames. (In r53, before the faking followed the requested
mode, the window's `WM_SIZE` at 1920x1080 went through untold and the display went back to
2868x1320 by itself.) The gamescope output stays at the lab's display size, so a smaller mode is
shown in its corner (lab only). A live render scale works at any shape: r54 Quality ->
Performance at 2868x1320 rendered 1721x792 (the scale floor raised 0.5 to 0.6: the shown 16:9
modes stay 720 tall).

### HUD in the centred 16:9 area (`ui_area`, not built)

The HUD is laid out by the game for the frame's shape: with the whole back buffer it spreads to
the display's width (objective at the left, buttons at the right, r55 at 32:9, r53 at 2868x1320),
while the menus keep a 16:9 layout in the middle (r53, r55). The UI is drawn into its own layer
before the composite, so constraining the layer's viewport to the 16:9 core would squeeze a layout
made for the wider frame. A `ui_area = 16:9` option needs the game to lay the HUD out for 16:9
while the scene takes the whole frame. Plan:

1. Find what the HUD reads for its layout area (candidates: the view rectangle the fit writes at
   view `+0x29c`, renderer `+0x1c` / `+0x20`, which the Surround setup fills with one screen's
   width and the screen count, and the byte `+0x19`). Test by writing renderer `+0x1c` = h * 16 / 9
   and `+0x18` = 1 with `lmem write` and watching where the objective goes. (At 2868x1320 the
   game is shown a 2.3 mode, a Surround shape, and the HUD still spread to the full width, r53;
   the Surround fields there were not read.)
2. If the HUD follows a per-view rectangle, keep fit 2 for the UI view only (the views are
   separate; `0x2226e80` syncs each from the config, so a per-view value must be written after
   that sync, each frame) and 0 for the scene views.
3. Then the engine's UI pass redirect already draws the layer at display size; world markers are
   projected with the main camera (b2), which Vert+ already adjusts, and would need the same 16:9
   x scale if the UI view's projection is narrower.

### Pre-rendered 16:9 movies

The Rayblaster r64 trace at 2868×1320 recorded five full-frame conversions with vertex shader
`11dc3757bbff5a19` and pixel shader `e6114769e6f11784`. The vertex shader draws a full-screen
quad from vertex IDs. The observed bindings were a 1920×1080 luma plane, two 960×540 chroma
planes, and a 4×4 alpha plane. The draw writes the single-sample RGBA8 scene target through a
one-slice view before the game copies and composites it. The r66 trace shows the same draw at
1912×880 with DLSS enabled for a 2868×1320 display. The r68 runtime recorded 15 bound viewports.
The verified draw uses viewport 0, which Lumière resizes for the draw before restoring the
full viewport array.

An earlier comparison used the same disclaimer movie in a native 1920×1080 capture (r25) and
three 2868×1320 captures (r61–r63). The text's high-pass correlation was 0.998 when the wide
frames were scaled back at both axes and 0.248 when first cropped to the centre 16:9. This
measures a 22.2% horizontal stretch at the phone's resolution.

Lumière fits that opaque draw to the aspect ratio of the verified movie planes. A full-frame
movie at 2868×1320 takes a centred 2346.7×1320 area with black bars at the sides. On tall displays
the bars are above and below. The game then copies the fitted picture and draws its overlays.
Equal-aspect draws and the blended startup logo draws observed in r66 retain their original state.

The Rayblaster r68 check at 2868×1320 and 120 Hz with DLSS enabled measured 260 black pixels at
each edge of the disclaimer using a two-code-value threshold. The text's high-pass correlation
to the native 1920×1080 reference moved from 0.101 to 0.978 when comparing the centre 16:9 crop
before and after the correction. The r68 title screen, menu, and live gameplay captures fill
the entire 2868×1320 frame, including both side regions.

The Bishop scene from the iPhone report was identified in the 1920×1080
`videos/HE02_SC020_Bink.bk2` (file metadata read by `ffprobe`). For Rayblaster r71, a byte-identical
copy replaced `videos/en/warning_disclaimer.bk2` in the disposable lab. Startup playback matched
the report's Bishop shot, chair, and background. Four successive 2868×1320 captures each have
260 fully black columns on either side and a full-height 2348-pixel image between them. The
original story transition and its overlays remain unverified.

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
- **`[display]` resolution.** In r44 `resolution=1600x900` switched the display through the same
  path, but in fullscreen Unity then resized to its window's real size, 1600x900, which the desktop
  faking (keyed to the display's size at start) did not scale: DLSS ran 1:1. The faking now follows
  the mode the game is asked for, and `[display] resolution`/`refresh` are live options (r54,
  [Live display options](#live-display-options-live-r54)). The game's own Display items (Aspect
  Ratio, Resolution, Refresh Rate, Window Mode) were not tried with SR.
- **Borderless sizing**. In a private GE-Proton11-12-hypxr/DXVK fixture at 2868×1320 and Quality,
  the previous DLL gave the game a 1912×880 client and virtual texture at startup. After a
  `ResizeBuffers(2868,1320)` request the texture grew to 2868×1320 while the game still saw a
  1912×880 client. The synthetic lower-right marker ended at about (1911, 879) on the physical
  output. With the shared borderless fix, both dimensions stayed 1912×880 and the marker reached
  (2867, 1319). The DXVK output remained 2868×1320. An exclusive-fullscreen control kept its prior
  behavior. This fixture measured size and placement through the spatial fallback on AMD.

## HDR on a desktop monitor

The shared carrier is described in [ANVIL11_HDR.md](ANVIL11_HDR.md#hdr-on-a-desktop-monitor).

**Live** (rayblaster lab, headless HDR10, peak 1499 nits, `highlights=standard` unless noted; NVIDIA 620.85.02):

| Run | Display | Scaling | World max (nits) | DLSS ok / failed | Notes |
|---|---|---|---|---|---|
| r130 | 5120×1440@60 | Quality | 203 | 0 / 0 | dev.10's code: HDR and DLSS never ran (first fix below) |
| r134-r135 | 5120×1440@60 | Quality, 3413×960 | 811-816 | 2629 / 0 | median error against the CPU curve 0.2-0.9 % |
| r136, r138, r139 | 5120×1440@240 | Quality | 826; 937 with sky | 12198 / 0 | sky through windows: median 841 nits, 5-95 % 434-907 |
| r137 | 5120×1440@240 | off | 900 | - | night courtyard, fires |
| r141 | 2560×1600@240 | DLAA | 701 | 2519 / 0 | |
| r142 | 2560×1600@240 | Quality | 203 | 0 / 0 | picture in the middle third (second fix below) |
| r143 | 2560×1600@240 | Quality, 1708×1067, `strong` | 750 | 1696 / 0 | |
| r144 | 5120×1440@240 | Quality, SDR | - | 1361 / 0 | HDR off: unchanged, 229 fps |

- **The mode has to be in the list at startup.** Unity reads the DXGI mode list once and resolves a
  requested size to its closest entry. The HDR split starts at the monitor's size and then asks for
  the DLSS size, which was not in the list, so the game went back to the monitor's size (r130). With
  desktop HDR and DLSS below 100 %, Lumière now adds that size to the list, once for each refresh
  rate of the monitor's size, in place of the smallest modes (`add_mode`, `src/ports/anvil11.cpp`).
  If the game still leaves the mode, it is asked again up to five times (`mode_lost`).
- **One size on 16:10.** 2560×1600 Quality is 1707×1067, but Unity accepts only 1708×1067 and makes
  its targets that size. The copy correction needs equal sizes, so the picture stayed in the middle
  third (r142; probably also r126's 853 columns). With desktop HDR, a row that differs by at most 4
  pixels is now the render size too (`client_of`, `src/ports/anvil11_sr.cpp`).
- **HUD brightness.** `[hdr] hud_white=100` took the minimap from 203 to 100 nits and left the world
  unchanged (r134-r135). Full-screen menus and movies stay at paper white.
- **Reflex.** The driver's sleep held some runs at 10 fps; see "Reflex stuck at 10 fps" in
  [ANVIL11_HDR.md](ANVIL11_HDR.md).
- **Jitter and HUD (dev.12, r145).** HDR DLSS now jitters the camera, and the HUD is drawn at output
  size in play and the pause menu. See "Camera jitter in HDR, and the HUD at output size" in
  [ANVIL11_HDR.md](ANVIL11_HDR.md).
- **Full map (dev.13, r149-r151).** The map goes through DLSS with the output-size HUD, still at paper
  white. See "Full-screen filters" in [ANVIL11_HDR.md](ANVIL11_HDR.md).
- **Frame generation (dev.14, r154, r155).** DLSS Frame Generation runs in HDR with DLSS or DLAA on. See
  "Frame generation on a desktop HDR monitor" in [ANVIL11_HDR.md](ANVIL11_HDR.md).

Not verified: Unity on a physical monitor (only Syndicate's HDR has been played on one), the open garden or Paris by day, the sun in view, alt-tab, monitors
whose shape Unity has no class for (3:2, 2:1), and a change of quality while HDR runs (it needs a restart).

Unity-specific details (static, before the runs above):

- **Reshaped mode rows.** On a display whose shape Unity has no class for, the game is shown a
  neighbouring shape ([Display shapes](#display-shapes)): at 2560×1600 Quality it picks
  1708×1067 for a 1707×1067 render. The HDR plan takes both from the SR engine (`client_of`,
  `shown_of`), accepts a resize to the shown row as the same split, and passes the shown row to
  the signed echo check (`hdr_game_mode_matches`, the applied settings row). 5120×1440 is
  Surround-class: shown = render = 3413×960, as in Syndicate's r22.
- **Native scene targets.** With upscaling off or DLAA, once the carrier fills the monitor, Lumière
  asks Unity for the monitor's own mode through its settings path (the phone stream's request,
  `stream_game_mode_target`), so the tone map, grade and HUD are the buffer's size even when the
  saved mode differs. With DLSS the Quality request does this.
- **Final copy and Bink.** The malformed final-copy viewport correction and the 16:9 Bink fit run
  for the planned split of any size (they were pinned to 1280×720 → 1920×1080).
- **Vert+.** The camera HDR DLSS records is taken after Vert+'s clip scaling. Before, HDR SR
  rejected any camera with a Vert+ zoom, which would have left a 16:10 monitor without DLSS.
  `[display] view=extend` (the default) is assumed; with `view=game` on 16:10 the scene is smaller
  than the buffer and HDR DLSS is expected to decline (paper white world), not tested.

## Camera distance

`[camera] distance` (50-250 %) and `fov` (60-150 %) move the player camera back and widen its view, live. The
same code serves Gaslight (`src/ports/anvil11_camera.cpp`).

**The game (static from the r135 dump, live in r164).** The gameplay camera (vtable `0x3051cf0`) places itself at
`target + spherical(yaw +0x94c, pitch +0x954, distance +0x95c)` (`0x1e9d470`; world position at +0x8b0, vertical
field of view at +0x8d0). Yaw, pitch and distance come from an evaluator, a curve over pitch: in the Versailles hall
1.86 m looking up to 2.92 m looking down, with the field of view between 45 and 38 degrees. Collision and blending
follow. The camera's behaviours reach their functions through tables of {key, function} pairs in the game's
**writable data**. The evaluator's key is `4:dcd1eaa0` (Unity, entry `0x4ef6160`, function `0x1f63d10`) and
`5:dcd1eaa0` (Syndicate, entry `0x6e782d0`, function `0x1a4db30`; static, r25 dump); the first 16 bytes of the two
functions are the same. A second class with the entry blends two curves by calling it for each, so it is left alone.

**The option** replaces that one pointer with a wrapper that scales the returned distance and field of view, after
checking the key, the function and its first bytes. At 100 % both, the game's pointer is in place. No code is patched.
The `CameraData` presets (vtable `0x3042470`, 414 of them live; property names are CRC32) hold the turn speeds,
damping and look-at offsets, not the distance; scaling theirs did nothing here.

**Live.** Unity r165: 125, 150 and 130 % while walking and turning, field of view 120 %, and back to the game's.
Syndicate r173 (5120x1440 HDR): the same, plus two orbits at 200 % beside a wall; with the wall behind it the camera
moves in and the character fades, as in the game. Lab verb: `camera` (hook state, the game's own distance and field
of view). A fight, a death and a respawn at 200 % showed nothing wrong. At 32:9 a wall close to the camera can be
seen through at the edge of the picture; the game does this at 100 % too. Not tested: aiming, carriages, climbing
and cutscenes with a scale set.

## Cloth simulation rate

Unity needs no counterpart of Gaslight's `[cloth] mode`. Its cloth task (`UpdateMotionComponentsSim`,
0x1d96e10; step 0x1d96e80, the solver's only caller) steps at least once per rendered frame and has no
table of rates by distance (static, r135 dump). **Measured** (r140, `quiver lab call lumiere cloth probe
300`, which hashes each cloth's vertices at every Present): the 8 active cloths had a new pose on
96-100 % of frames standing (82 fps) and 97-100 % walking (78 fps). Only the prologue's Versailles hall
was measured, not a crowd. Static only: the step uses a fixed 1/30 s (mode 1, rate 0 = 30) however short
the frame is, so cloth may move faster than real time above 30 fps.

## Not verified

- 4:3 with DLSS (5:4, 5:3, 16:10, 21:9, 2.17 and 32:9 work, r52-r60). `window_mode` and `stretching` as live options
  (static only); the game's Display page (resolution, aspect ratio) with SR. Unity r16 drew the
  borderless UI into 213×120. The shared sizing fix still needs a live Unity check at that setting.
- Mouse aiming and menu hit testing in the actual game, focus loss and return, the in-game
  resolution menu with SR, Balanced/Performance scales at 32:9 and the scale floor there.
- Gaslight after the shared edits: live at 4ed9cee (r92, r93: 1080p and 5120x1440, live quality
  and resolution changes, 0 DLSS failures); after the display-shape edits (`mode_shape`,
  `client_of`, Vert+, `display_size`; Gaslight has no `mode_shape` and Vert+ off, so its sizes
  and camera are unchanged by construction): live r95 at 5120x1440, Quality, 3413x960 -> 5120x1440 as before, in-world (The Strand), 13392 DLSS frames, 0 failures; the 1080p and live-change checks were not rerun.
- Vert+ culling (r125-r128 above): with stereo and with frame generation (the same b2 upload
  and the same hooks, static only); the top and bottom margins (only turned left and right);
  CPU-side culling, which the GPU-culling-off reference would not show (no pose had anything
  missing with the fix); the passes listed under "Not widened"; switching SR off live in
  borderless with the current build. At 2560x1600 borderless (r126 before the live switch to
  exclusive) the menu's picture sat in the middle 853 columns: not investigated, possibly
  unrelated to culling.
- Display shapes: Vert+ shadows and screen-space effects (not inspected beyond the screenshots), cutscenes and the pause/map screens at 5:4 and 16:10
  with `view=extend`, `view` switched during a cutscene, and a real (non-gamescope) display's mode
  change with `[display] resolution` (the lab output keeps its size). The HUD's layout at 4:3.

### Mouse coordinates (isolated Proton/DXVK test)

A synthetic D3D11 window with the actual Lumière proxy reproduced the coordinate mismatch at
1600×1000 and 50% scale. `GetClientRect` and `WM_SIZE` reported 800×500, while
`ScreenToClient`, `WM_MOUSEMOVE` and click messages returned physical coordinates. The physical
centre arrived at `(800, 500)` in the 800×500 client.

The coordinate hooks learn and check Wine's Win32u entry codes and use the same client extent for
rectangle queries, size messages, client mouse messages and point conversions in both directions.
Screen-space wheel coordinates and `WM_INPUT` keep their existing units. Client points still cover
the whole client, including fitted bars, so the game can apply its current scene viewport.

The patched proxy matched physical corners, centre, a signed outside point and synthetic menu hits
in all coordinates tested. At 1600×1000 and 50% scale, `(1599, 999)` reached the game as `(799, 499)`
and a point in the 25-pixel top fitted bar stayed in that bar. The same harness passed 2048×864 at
58%, 1600×1000 at native scale and the 2560×720 Quiver SBS carrier at 50%. These tests cover the
Win32 coordinate boundary. The game's menu and aiming code and live SR option changes still need
verification in a game run.

For the shared window matching and stereo output protocol, see [Stereo display reporting in the shared D3D11 ports](GASLIGHT.md#stereo-display-reporting-in-the-shared-d3d11-ports).
