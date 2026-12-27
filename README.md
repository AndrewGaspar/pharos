# Pharos and ports

From-source rendering mods for five **Assassin’s Creed** PC games on Linux/Proton. Each mod ships
NVIDIA DLSS 4.5 Super Resolution and native-resolution DLAA. Pharos, the original mod for Origins
v1.62, is named after the Lighthouse of Alexandria.

| Game | Mod | Release features |
| --- | --- | --- |
| Origins | Pharos (D3D11) | Reflex, Frame Generation, experimental stereo 3D, denser crowds, longer draw distances and smoother cloth animation |
| Odyssey | [Aegis](docs/PORTS.md#aegis--odyssey) (D3D11) | Reflex, Frame Generation, experimental stereo 3D and Discovery Tour controls for phone streams |
| Valhalla | [Bifrost](docs/PORTS.md#bifrost--valhalla) (D3D12) | Native D3D12 Frame Generation in SDR, experimental stereo 3D and live render-scale controls |
| Unity | [Lumière](docs/LUMIERE.md) (D3D11) | Reflex, Frame Generation, experimental stereo 3D, HDR on the monitor, a full-resolution HUD, full-frame rendering on wide and tall displays, camera distance and field of view, and live display and graphics options |
| Syndicate | [Gaslight](docs/GASLIGHT.md) (D3D11) | Reflex, Frame Generation, experimental stereo 3D, HDR on the monitor, a full-resolution HUD, live render scale and display controls, camera distance and field of view, smoother cloth animation, and selected live graphics options |

[Every feature in every game](docs/FEATURES.md), with what is missing and what comes next.

The mods offer fixed 2× through 6× frame generation where the GPU and driver support it,
plus an automatic multiplier. Stereo renders both eyes from the same simulation step, with half-width
and full-width side-by-side output. In Origins, Unity and Syndicate it switches during play and works
with frame generation. In Odyssey and Valhalla it is chosen at launch, without frame generation.
Generated frames keep HDR highlights in every game but Valhalla, where frame generation is SDR only.
[Frame generation](docs/FRAME_GENERATION.md) and [stereo setup](docs/STEREO.md).

Aegis adapts Discovery Tour to portrait and landscape phone streams with tap-to-walk, touch camera
controls, maps, menus and tour information. Tap-to-walk follows the game’s navigation mesh where
it can find a route. [Touch controls](docs/TOUCH.md) and [Odyssey port notes](docs/PORTS.md#aegis--odyssey).

Lumière and Gaslight offer native HDR on an HDR monitor and in mono Quiver streams.
In a stream at 1920×1080 and 60 or 120 Hz,
HDR Super Resolution renders at 1280×720. Both ports can generate an intermediate
frame at fixed 2× while compositing the current HUD at 1080p. Gaslight also has an opt-in prototype
for 2868×1320 at 120 Hz, rendering at 1912×880.
[Quiver HDR setup and tested modes](docs/ANVIL11_HDR.md#quiver-mono-hdr-streams).

## Install with Quiver

Add the game’s mod to a [Quiver](https://github.com/AndrewGaspar/quiver) profile and launch that
profile. The mod’s Options page exposes the available rendering controls. **Skip intro videos** is a
separate fix for each game. It skips startup logos and localized notices. Quiver provides the Origins
fix. The repository includes packages for [Odyssey](dist/ports/odyssey-skip-intros),
[Valhalla](dist/ports/valhalla-skip-intros), [Unity](dist/ports/unity-skip-intros) and
[Syndicate](dist/ports/syndicate-skip-intros). Those for [Mirage](dist/ports/mirage-skip-intros),
[Shadows](dist/ports/shadows-skip-intros) and [Black Flag Resynced](dist/ports/blackflag-skip-intros)
are built but not yet checked in the game. [Build and install from source](#build-from-source).

## Pharos results (RTX 5070 Laptop, 2560x1600, Discovery Tour / Siwa village, uncapped)

Render scale 0.5 (DLSS Performance, 1280x800 -> 2560x1600), same view, GPU-bound:

| Mode | FPS | Upscaler GPU cost |
|---|---|---|
| No AA, bilinear upscale (reference) | 160 | 0.05 ms |
| Game TAA | 150 | — |
| DLSS, preset K (DLSS 4) | 140 | 1.6 ms |
| DLSS, preset M (DLSS 4.5) | 129 | 2.2 ms |

(Numbers before commit f6383a3 were inflated: a constant-buffer shadowing bug made ~70% of
frames silently fall back to the game's TAA.)

At the same render resolution DLSS is far cleaner than the game's TAA (which, below 100% scale,
is simply bilinear-upscaled by the UI composite).

### Latency (Ultra High, DLSS Performance, ~118 fps GPU-bound; `tools/latency-bench`)

Median input → frame finished on the GPU (mouse-look injection, 40 samples per fresh launch;
display scanout not included):

| | Reflex off | Reflex on |
|---|---|---|
| DLSS Performance | 48.6 ms | **36.5 ms** (no fps cost) |
| Game TAA (CPU-bound, 144 fps) | 27.0 ms | 26.5 ms (142 fps) |

### Pharos controls

Press **F10** in game (`toggle_key`) to switch between DLSS and the game's own TAA live.

Press **F9** in game (`[fg] toggle_key`) to turn DLSS Frame Generation on and off live (with
`[fg] mode=d3d12`, the default; `[fg] enabled` sets the state at start). Off presents each frame
straight away like `mode=off`, so the latency difference can be felt directly.

On RTX 50, `[fg] count=2..6` sets the number of frames presented per real frame. `count=auto`
adjusts the multiplier toward `[fg] target_hz`, which defaults to the detected display refresh.
[Multi Frame Generation](docs/FRAME_GENERATION.md#multi-frame-generation-2026-11-17).

`[world] npc_density` and `npc_distance` raise the crowd spawn cap and distance. Use
`[world] lod_distance` for distant geometry and `[cloth] mode=render` for cloth animation at the
render rate. [Pharos settings](dist/pharos.ini) and [engine notes](docs/ENGINE_NOTES.md).

## How Pharos works

Pharos builds with MinGW-w64 and loads as a `d3d11.dll` proxy. It leaves the game executable on
disk intact. Rendering changes happen at the D3D11 API level, and the crowd, LOD and cloth tweaks
adjust engine data in memory. [Origins frame structure](docs/ENGINE_NOTES.md).

1. **Pass classification** — shaders are classified at creation by names in their DXBC reflection
   data (`TemporalAA_*`, `ConvertLinearZParams_*`, `UICompositingParameters_*`), so all ~60 TAA
   permutations are recognised without hashes.
2. **Motion vectors and native TAA** — at the TAA pass, Pharos decodes the engine's packed
   velocity and uses its camera matrices to reproject sky and distant pixels. The game also
   runs its original TAA draw, keeping its scene and temporal history ready for fallback.
3. **DLSS evaluation** — Pharos splits the deferred command list and runs DLSS on the
   presenting NVIDIA device's immediate context. It supplies tonemapped colour, reversed-Z
   depth, motion vectors and the game's own sub-pixel jitter.
4. **Composite** — when the UI draw executes, Pharos uses the display-resolution scene only
   if the upscale succeeded for this frame, eye and scene target. Otherwise the draw samples
   the game's TAA result. The perf log reports the backend used for the presented scene.
5. **Texture LOD bias** — material samplers get `log2(render/display)` bias.

NGX is loaded dynamically from the driver (`_nvngx.dll`); NVIDIA's static loader library (MSVC
only) isn't used. `NVSDK_NGX_Parameter` is called through its MSVC vtable layout explicitly.

### Reflex

The game has no Reflex support, so it is injected at the frame boundary we control: right after
`Present` returns, the render thread calls `NvAPI_D3D_Sleep`, and the frame is delimited with
latency markers (`SIMULATION_START` after the sleep … `PRESENT_START/END`, one app frame per
Present). Under Proton this goes NVAPI (dxvk-nvapi) → DXVK's D3D11 low-latency device →
`VK_NV_low_latency2` in the driver. The sleep holds the render thread back just enough that the
frame reaches the GPU as it frees up, so the GPU render queue (~2 frames when GPU-bound) drains.

Markers matter: without them DXVK must make each sleep wait for its own submission thread to
finish the previous frame, which costs ~20% frame rate when the game is CPU-bound.

What injection can't reach is the game's own simulation → render pipeline (~3 frames from input
to the frame being recorded): the simulation thread's frame start isn't visible at the API level
(see docs/ENGINE_NOTES.md, "Threads and input").

## Build from source

Install CMake, Ninja, MinGW-w64 and Wine, then fetch the SDKs and build Pharos.

```sh
scripts/fetch-deps
scripts/package        # build/mod contains the Origins proxy, DLSS libraries and settings
```

The build runs Microsoft's shader compiler (`d3dcompiler_47.dll` from the Windows SDK's NuGet
package, which `scripts/fetch-deps` downloads and checks) under Wine. It precompiles the FSR 3.1
shaders for the D3D11 mods. It uses a private Wine prefix in `build/wine-fxc` and needs no display.
The compiler isn't part of any mod. To build without Wine, configure with
`-DFSR_PRECOMPILE=OFF`. FSR then compiles its shaders when the game starts, which needs Microsoft's
`d3dcompiler_47.dll` in the game folder ([docs/FSR.md](docs/FSR.md#precompiled-shaders)).

Package the ports with the commands below. Aegis and Bifrost read shader signatures from your
installed game and need a new signature table after a game update. Lumière and Gaslight use
embedded shader signatures.

```sh
scripts/package-port odyssey "/path/to/Assassin's Creed Odyssey"
scripts/package-port valhalla "/path/to/Assassin's Creed Valhalla"
scripts/package-port unity -
scripts/package-port syndicate -
```

Install the resulting `build/ports/<mod>/package` with Quiver. For example, run
`quiver mods 5059 install build/ports/aegis/package` for Odyssey, then add Aegis to a profile.
[Port packaging notes](docs/PORTS.md#build-and-run).

### Install Pharos manually

Copy the contents of `build/mod` next to `ACOrigins.exe`. Settings are in `pharos.ini` and the log
is `pharos.log`. Older installs can still use `aco_dlss.ini` when `pharos.ini` is absent. Under
Proton or Wine, add `WINEDLLOVERRIDES=d3d11=n,b` to the Ubisoft Connect runner’s environment so
the game loads the proxy. Enable NVAPI with `PROTON_ENABLE_NVAPI=1`, the default in GE-Proton.

Set the render resolution with the game's *Resolution Scale* option (or `render_scale` in
`pharos.ini`): 0.5 = Performance, 0.58 = Balanced, 0.667 = Quality, 1.0 = DLAA. Keep
*Adaptive Quality* off. See `dist/pharos.ini` for all options; most are reloaded live.

## Origins development and optical capture

Tests run in a disposable headless Quiver lab clone with gamescope and GPU access. The Origins lab
also supports virtual-clock recording of calibrated camera images and poses from animated
face-mounted or fixed world rigs. [Development workflow](CLAUDE.md) and
[sensor rig protocol](docs/SENSOR_RIG.md).

```sh
tools/lab/setup origins            # once: configure the instance for Pharos (d3d11=n,b, build/mod, aliases)
scripts/package
tools/lab/launch --dt giza-sphinx  # launch with build/mod, into Discovery Tour, teleport to Giza
quiver lab where origins           # player and camera
quiver lab set origins 'pharos:[reflex]fps_limit=60' --wait   # live pharos.ini edit
quiver lab shot origins out.png --settle 2
quiver lab logs origins            # the run folder: pharos.log, captures, DXVK and game logs
```
