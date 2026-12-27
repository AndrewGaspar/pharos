# AMD FSR 3.1 upscaler and frame generation

Pharos's second upscaler and frame generation backend, for GPUs without DLSS: the Steam Deck (RDNA2, 1280x800,
SteamOS, Proton/DXVK) first, and any AMD or Intel GPU. It replaces the engine's TAA resolve
exactly where DLSS does (docs/ENGINE_NOTES.md, "TAA") and is fed the same inputs.
Bifrost, the Valhalla D3D12 port, has the same backends through AMD's signed FidelityFX DX12 DLL
(section "Bifrost (Valhalla, D3D12)" at the end).

## Selection

`[upscaler] backend` (dist/pharos.ini, Quiver option `upscaler.backend`, applied live):

| value | what runs |
| --- | --- |
| `auto` (default) | DLSS on an NVIDIA adapter whose NGX initialises; FSR on any other adapter, or if NGX fails |
| `dlss` | DLSS only; another vendor keeps the game's TAA (NGX is never loaded there) |
| `fsr` | FSR on any vendor, NVIDIA included |
| `bilinear` | debugging: no temporal AA |

The choice is resolved per frame (`upscaler: backend=auto -> fsr (not an NVIDIA adapter)` in
pharos.log when it changes), so editing the key in a running game switches backends. The first
time FSR is chosen, its shader objects are created in the background from DXBC precompiled at
build time (see "Precompiled shaders"), which takes milliseconds; frames keep the game's TAA
until they are ready. The code default is `auto` for Origins and for Aegis, the Odyssey port (see
"Aegis (Assassin's Creed Odyssey)" below).

Related keys:

- `quality = custom | native | quality | balanced | performance | ultra_performance`: sets the
  render scale (the game's PixelDensity, as `render_scale` does) at the backend's own ratio: FSR
  1/1.5 (0.667), 1/1.7 (0.588), 1/2, 1/3 (AMD's FfxFsr3UpscalerQualityMode table); DLSS 0.667,
  0.58, 0.5, 0.333. `custom` (default) uses `render_scale` as set. Before an `auto` backend has
  resolved (at DllMain, when the game's ini is written) DLSS's ratios are used; the live apply
  moves to FSR's once auto picks FSR.
- `fsr_sharpness` (0..1, default 0.5): FSR's RCAS pass (the SDK's ACCUMULATE_SHARPEN + RCAS
  passes); 0 skips RCAS.
- `fsr_fp16 = auto | on | off` (restart): FSR's 16-bit shader variants; `auto` uses them when the
  device reports `D3D11_SHADER_MIN_PRECISION_16_BIT`.
- `jitter_x/y`, `mv_x/y`, `enabled`, `toggle_key`, `mip_bias*` apply to both backends.

## How it is built (and why)

Pharos runs FSR natively on D3D11 (`src/fsr/`):

- **Host code**: the FidelityFX SDK v1.1.4 (MIT, FSR 3.1.4) `ffx_fsr3upscaler.cpp`,
  `ffx_object_management.cpp` and `ffx_assert.cpp`, unmodified, compiled with mingw from
  `third_party/FidelityFX-SDK-1.1.4` (scripts/fetch-deps fetches a sparse checkout; it is not in
  git). It decides the passes, resources, constants and permutations exactly as AMD ships them.
- **Backend**: `src/fsr/fsr.cpp` implements the SDK's `FfxInterface` for D3D11 (written for
  Pharos from `ffx_interface.h`; no GPL code). D3D11 makes most of a backend's work implicit:
  resource state transitions and UAV barriers between dispatches are the runtime's (so
  `FFX_GPU_JOB_BARRIER` is a no-op), constants are a `Map(WRITE_DISCARD)` per dispatch, clears are
  `ClearUnorderedAccessView{Float,Uint}` per mip. The app inputs (colour, depth, motion vectors,
  output) are bound as the views Pharos already has: no copies.
- **Shaders**: the SDK's own HLSL passes (`sdk/src/backends/dx12/shaders/fsr3upscaler/*.hlsl` and
  the `gpu/` headers), compiled for `cs_5_0` **at build time** with Microsoft's `d3dcompiler_47`
  under Wine and embedded in the DLL as DXBC (see "Precompiled shaders" below), with the defines
  the SDK's shader build uses (`FFX_HLSL_SM=50`: half types are `min16float`). The HLSL itself is
  embedded too (cmake/embed_fsr_hlsl.cmake): the runtime reads the bindings from it, and compiles
  a variant missing from the precompiled table with the process's `d3dcompiler_47`, as every
  variant was compiled before. Resource names and registers come from the
  passes' `#define FSR3UPSCALER_BIND_*` lines (only those in the `#if` branches the permutation
  compiles: see "FP16 pyramids and the accumulate pass's motion vectors") and the declarations in
  `ffx_fsr3upscaler_callbacks_hlsl.h`, so binding doesn't depend on the compiler's reflection
  data. Only the permutations the host will ask for are compiled: passes 0-8 with
  low-resolution motion vectors, inverted depth, the Lanczos LUT on AMD (the SDK's choice for
  32-64-lane devices), FP16 where available on the passes AMD builds in FP16 (shading change,
  prepare reactivity, accumulate; a pass that fails in FP16 is retried in FP32), and
  the sharpening variant of the accumulate pass. fxc refuses a few DXC-only spots in the SDK's
  HLSL; they are patched as the headers are served (see "Shader changes for fxc" below). The
  runtime compile this replaced took 0.8-0.9 s for the upscaler and 1.6-2.7 s for frame
  generation, off the game thread (r87, r89); the precompiled shaders are ready in 2-25 ms.

Alternatives considered:

- **FSR's Vulkan backend on DXVK's VkDevice** (as Pharos's Vulkan FG experiment did): FSR would
  record into a Vulkan command buffer that has to be ordered with DXVK's own submissions, which
  needs DXVK's interop lock and a flush of its CS thread every frame (a CPU sync mid-frame, costly
  on the Deck's 4-core CPU), the device features FSR's SPIR-V wants (fp16, subgroups) enabled on
  DXVK's device, and a prebuilt Vulkan backend DLL or SPIR-V tool chain.
- **Compiling at runtime only** (how this backend began): it needs Microsoft's
  `d3dcompiler_47.dll` in the game's process, which Origins and Odyssey ship and Syndicate doesn't
  (Proton's builtin refuses FSR's HLSL), and costs 1-3 s per launch. Since the precompiled shaders
  it is only the fallback for a missing variant.

Inputs given to FSR (static, from upscaler.cpp's DLSS path and the TAA cbuffer):

- colour: the tonemapped LDR render-resolution image the engine's TAA resolves (no HDR flag);
- depth: R32F device depth, reversed-Z (`DEPTH_INVERTED`), with the camera's near and far planes:
  near 0.1 and far about 60 km in the world, near 1 and far 8 km on the world map. Up to Pharos v34
  the far plane was given as infinite (`DEPTH_INFINITE`); see "The world map" below;
- motion vectors: Pharos's RG16F vectors (UV units, previous minus current), scale
  `render size x mv_x/y`, i.e. the same `MV_Scale` DLSS gets;
- jitter: the TAA cbuffer's SubPixelJitter in pixels x `jitter_x/y`, as for DLSS;
- camera: near plane and vertical FOV from the engine's ClipXYZToViewPos (cb1), read for FSR the
  way Frame Generation reads it (fg/camera.cpp `camera_from`); FSR uses them in its
  disocclusion test;
- reset: on a skipped frame, a resize or a render-size change (the DLSS rules);
- output: the display-size RGBA8 texture the UI composite samples in place of the TAA output.

Each stereo eye has its own FSR context (history), like DLSS features.

## Frame generation (FSR 3.1 frame interpolation)

`[fg] backend = auto | dlss | fsr` (dist/pharos.ini, Quiver option `fg.backend`, applied at the
next start). With `[fg] mode = d3d12`:

| value | what runs |
| --- | --- |
| `auto` (default) | DLSS Frame Generation on an NVIDIA adapter; FSR 3.1 frame generation on any other adapter, and on NVIDIA when DLSS-G can't start (D3D12 device, NGX or the feature unavailable) |
| `dlss` | DLSS-G only; another vendor presents normally |
| `fsr` | FSR 3.1 on any vendor, NVIDIA included (how the lab tests it) |

pharos.log says which, once: `fg12: Frame Generation backend FSR 3.1 frame interpolation (auto:
the adapter isn't NVIDIA's, vendor 1002): shaders ready after 0.0 s` (1.6 s when the shaders still
compiled at runtime).

**How it is built.** The same shape as the upscaler: the SDK's own `ffx_frameinterpolation.cpp`
and `ffx_opticalflow.cpp` (FSR 3.1.4's frame interpolation 1.1.3 and optical flow 1.1.2, MIT)
drive the same D3D11 `FfxInterface` (`src/fsr/fsr.cpp`, `fg_*`), which now also handles
structured buffers (FI's counters) and copy jobs. The HLSL passes are compiled for `cs_5_0` at
runtime. Only the frame interpolation part of FSR 3 is used, not its swapchain
(`ffx_frameinterpolation_swapchain_dx12`). Pharos's own Frame Generation does the rest, the same
code that serves DLSS-G (`src/fg/fg_d3d12.cpp`):

- the HUD-less input;
- the proxy backbuffer and its present thread;
- the texture sets;
- the pacing (`pace=smooth`), the automatic cap, the reset rules and the toggle key.

With FSR no D3D12 device, NGX or shared texture exists. Per real frame, on the game's thread,
`generate_fsr` dispatches these on the immediate context, under Pharos's private device-context
state:

- FI's prepare;
- the optical flow passes, over the HUD-less frame;
- the FI passes, from the set's copies of the frame, its depth and its motion vectors, with the
  same camera, motion vector scale, jitter and reset as DLSS-G gets.

The generated frame is then complete in the GPU's order before the present thread copies it to
the swapchain. The evaluation holds the context lock and is exempt from the present thread's
context gate, like the upscaler; before that fix it stalled on the Deck (see Steam Deck,
Measured). A D3D11 event query tells the present thread when the GPU has finished it, so
pacing waits for real completion (`fsr_wait`).

Limits:

- 2x only (`caps_max_gen = 1`; `count = auto` stays at 2x).
- SDR back buffers only: with an HDR swapchain, frames present normally and one log line says so.
- No stereo frame generation: SBS stays DLSS-G only.
- In the Gaslight/Lumière ports since the anvil11 port (see "Gaslight and Lumière" below), inline
  on the game's present thread.

**Shader changes for fxc.** The SDK's HLSL is written for DXC (SM 6.x). Under `cs_5_0`, Microsoft's
`d3dcompiler_47` refuses four spots. Origins ships Microsoft's d3dcompiler_47.dll next to
ACOrigins.exe (static: the install folder), so r86/r87 used that compiler, not Wine's. Proton 11's
builtin compiler (vkd3d-shader's HLSL compiler) refuses much more: see "Gaslight and Lumière". The
build now precompiles with Microsoft's compiler (see "Precompiled shaders"); a runtime compile of
a missing variant names its compiler (`fsr: runtime shader compiler <path> (Microsoft's | Wine's
builtin ...)`). `src/fsr/hlsl.cpp` patches the headers as it serves them, for the build's
precompiler and the runtime alike, and each patch must match exactly once or that header is served
empty, so its passes fail visibly (in the build, the precompile step fails):

- **Optical flow search** (`ffx_opticalflow_compute_optical_flow_v5.h`):
  - Its wave reductions (`ffxWaveSum`, `ffxWaveMin`, `ffxWaveIsFirstLane`, the wave32 branch) are
    rewritten as 64-thread group-shared reductions.
  - The scene-change early return before group barriers (X4026) becomes a flag that stores zero
    vectors into the same texels.
- **Optical flow scale pass** (`ffx_opticalflow_scale_optical_flow_advanced_v5.h`): the same
  scene-change change.
- **Upscaler accumulate** (`ffx_fsr3upscaler_accumulate.h`): the pass's `params`/`data` structs
  are zero-initialised (X3508).
- **FI's `UnpackVectorFieldEntries`** (`ffx_frameinterpolation_common.h`): its `out` struct is
  zero-initialised (X3508).
- **SPD** (all effects) uses its LDS path (`FFX_SPD_NO_WAVE_OPERATIONS`).
- **Optical flow's msad4 path** (`FFX_PREFER_WAVE64`, the SDK's D3D12 choice for AMD) is not used:
  DXVK emulates msad4, and AMD's own Vulkan build of the pass uses the plain SAD loop.
  Measured on the Deck: optical flow 3.41-3.43 ms with msad4, 2.83-3.01 ms without (r3 against r4).
  `PHAROS_FSR_MSAD4=1` in the environment brings it back (its variants are precompiled too).

The patched passes compute the same results as the originals (static: the zeroed members are
written before use or unused; the reductions are the same sum/min over the group).

## Precompiled shaders

Since 2026-12-12 the D3D11 ports (Pharos, Aegis, Gaslight, Lumière) ship FSR 3.1's shaders as DXBC
compiled at build time. The game process needs no shader compiler, and the 1-3 s compile at
startup is gone. Bifrost is unaffected: it uses AMD's signed DX12 DLL.

**The compiler.** `scripts/fetch-deps` downloads Microsoft's official NuGet package
**Microsoft.Windows.SDK.CPP 10.0.26100.7705** (153 MB, sha256 `ff455660…a556424`, pinned and
checked). It keeps only `c/bin/10.0.26100.0/x64/d3dcompiler_47.dll` (file version
10.0.26100.7705), in `third_party/winsdk-10.0.26100.7705/x64/`. The package Microsoft names first
for build tools, Microsoft.Windows.SDK.BuildTools, has no fxc.exe or d3dcompiler_47.dll (checked:
10.0.22000.194, 10.0.22621.756 and 10.0.26100.7705). The DLL is never committed or packaged.

**The build step.**
- `fsr_precompile.exe` (src/fsr/precompile_main.cpp, built with mingw like the mod) runs under
  Wine (`cmake/fsr_precompile.sh`). It loads that DLL and calls its `D3DCompile`: the function
  fxc.exe wraps. It refuses to run if Wine's builtin compiler was loaded instead.
- It compiles with exactly the text, include handler, patches, defines, entry point, target
  (`cs_5_0`) and flags (`D3DCOMPILE_OPTIMIZATION_LEVEL3`) of the runtime compile. These now live
  in one place, `src/fsr/hlsl.cpp`, which the tool and the DLLs share.
- It strips reflection and debug data (`D3DStripShader`; bindings come from the HLSL source, not
  reflection) and stores identical blobs once.
- It writes `build/generated/fsr_dxbc.inc`. `src/fsr/precompiled.cpp` (one object, linked into
  every D3D11 target, built with `-g0` so the debug info doesn't repeat the data) embeds it.
- Wine runs in the build's own prefix, `build/wine-fxc`: `WINEDEBUG=-all`, no display
  (`DISPLAY`/`WAYLAND_DISPLAY` unset), winemenubuilder, mono and gecko off, and that prefix's
  wineserver stopped at the end. Nothing outside the prefix is written.
- The step reruns only when `fsr_precompile.exe` changes: the SDK's HLSL, the patches, defines or
  permutation list (hlsl.cpp), or the tool. A variant that fails to compile fails the build. An
  fp16 variant that fails in fp16 is stored without it, as the runtime did.
- `-DFSR_PRECOMPILE=OFF` builds without Wine. The table is then empty and every shader compiles
  at runtime as before.

**The permutation set** (`hlsl::all_variants()`, from the same functions `fsr.cpp` requests with):

| effect | passes | dimensions | variants |
| --- | --- | --- | --- |
| upscaler | 0-8 (prepare inputs .. RCAS; the debug view and reactive generators are never used) | Lanczos LUT (AMD) on/off x fp16 bit on/off (RCAS has no fp16 bit; only passes 3, 4, 6 and 7 are built with `FFX_HALF=1`, `hlsl::uses_half`) | 34 |
| frame interpolation | 0-9 (the debug view is never used) | fp16 bit on/off (built without `FFX_HALF` either way, as AMD's) | 20 |
| optical flow | 0-6 | fp16 bit on/off (likewise) x msad4 on/off (`PHAROS_FSR_MSAD4`) | 28 |

The fixed bits are low-resolution motion vectors and inverted depth, which are always set. HDR
input, jittered motion vectors and display-resolution motion vectors are never set. FORCE_WAVE64
is never set either: the backend reports SM 5.1. The infinite far plane has no permutation bit.
In all, 82 variants make 35 distinct blobs, 516,516 bytes (1,404,224 before stripping and merging;
36 and 517,328 before the FP16 fix below).

**Cost** (measured on framework, Ryzen AI 9 HX 370, wine-11.23):
- The precompile step takes 4.8-5.9 s of wall time on 16 threads (22-28 s of compile time),
  plus about 6 s the first time while Wine creates its prefix. Its output is bit-identical
  between runs.
- DLL growth: +522 KB, both with and without debug info. d3d11.dll for Origins is 7.24 to 7.77 MB
  stripped and Gaslight's 3.53 to 4.05 MB. Compressed (gzip -6), Gaslight's grows by 67 KB.

**Runtime.**
- `shaders.cpp` creates each shader object straight from its blob; no D3DCompile is called and
  d3dcompiler_47 isn't loaded.
- `pharos.log` (or the port's log) says, once, `fsr: shader compiler: none at runtime, shaders
  precompiled at build time (82 variants, Microsoft's d3dcompiler_47.dll 10.0.26100.7705)`, then
  `fsr: shaders ready: 9 precompiled, 0 compiled at runtime, 0 failed`.
- A variant missing from the table logs `fsr: no precompiled shader for <effect> pass N flags
  0xNN (<file>): compiling it at runtime` and takes the old path with the process's
  d3dcompiler_47.

### Verification (lab, framework RTX 5070 Laptop, 2026-12-12)

| run | game, setup | result |
| --- | --- | --- |
| Gaslight r15 | Syndicate (no d3dcompiler_47.dll in the install), real clock, 1280x720, `upscaler.backend=fsr`, FSR FG, `seq4-evie` | `fsr: shaders ready: 9 precompiled, 0 compiled at runtime, 0 failed, 1 ms` 22 ms after the upscaler started; FG `26 precompiled ... 2 ms`, `shaders ready after 0.0 s` (r11, with Microsoft's DLL beside the game: 1.0 s and 3.0 s). No `fsr: compiled` or compiler line. `sr: first FSR 3.1 evaluate ok: 853x480 -> 1280x720`, FSR 0.20-0.24 ms, `fg real 30.0 fps + generated 30.0 fps = 59.9 presents/s ... [fsr]`, FG 0.57-0.66 ms per generated frame. |
| Gaslight r16 | A/B: the same scene with an `FSR_PRECOMPILE=OFF` build and Origins' Microsoft DLL beside the game (scratch mod folder) | `0 precompiled, 9 compiled at runtime ... 628 ms`. The FSR Quality still matches r15's in detail and sharpness. Only the scene content differs (an NPC, swaying foliage, the light). |
| Gaslight r17 | shipped gaslight.ini (defaults) | DLSS unchanged: `sr: upscaler backend dlss (auto: NVIDIA adapter ...)`, `CreateFeature(1) -> Success`, upscaled ok, 0.56 ms. No `fsr:` line. |
| Pharos r94 | Origins, `tools/lab/launch --clock real --dt giza-sphinx upscaler.backend=fsr upscaler.quality=quality fg.backend=fsr` | Swapchain at 05.853, `9 precompiled ... 1 ms` at 06.029 (0.18 s after the swapchain, 16 ms after the request), FG `shaders ready after 0.1 s`. FSR 0.20 ms, `fg real 30.0 + generated 30.0 = 60.0 presents/s [fsr]`, FG 0.56-0.57 ms. Stills: FSR Quality (`show=real`) and a generated frame (`show=generated`), clean. |
| Pharos r95 | A/B: the same, `FSR_PRECOMPILE=OFF` build (Origins ships Microsoft's DLL) | `fsr: runtime shader compiler ...assassins-creed-origins\d3dcompiler_47.dll (Microsoft's)`, `0 precompiled, 9 compiled at runtime ... 803 ms`, FG `shaders ready after 1.5 s`. Its FSR Quality still matches r94's (below). |
| Aegis r38 | Odyssey, `upscaler.backend=fsr quality=quality`, `fg.backend=fsr`, title menu | `9 precompiled ... 1 ms`, FG `26 precompiled`, `shaders ready after 0.0 s`. `first FSR evaluate ok (render 854x480 -> 1280x720)` on the menu's 3D background, `fg real 30.0 + generated 30.0 = 60.0 presents/s [fsr]`. Not taken into the world. |

![FSR Quality at Giza: precompiled (r94, left) and runtime-compiled with the game's d3dcompiler_47 10.0.14393 (r95, right)](img/fsr-precompiled-ab-giza-r94-r95.jpg)

Not verified:
- Lumière: rayblaster was unreachable. It links the same code and table as Gaslight.
- A real AMD GPU and the Deck: the LUT (`lut=1`) and msad4 variants were compiled but not run in
  these runs.
- Bit-exact equality with runtime-compiled output: the compilers differ (10.0.26100.7705 at build
  time, 10.0.14393.33 in Origins' install), so the comparison is visual.

## NVIDIA dependencies and their fallbacks

Each one is inert on another vendor and says so once in pharos.log. These lines were observed
in r89 (static and live):

| dependency | on another vendor / without it |
| --- | --- |
| DLSS (NGX, nvngx_dlss.dll) | `backend=auto` picks FSR without loading NGX: `upscaler: backend=auto -> fsr (not an NVIDIA adapter)`; `backend=dlss` keeps the game's TAA: `... -> none (DLSS needs an NVIDIA GPU; the game's TAA)` |
| NGX failing on NVIDIA | `auto` falls back to FSR after `upscaler: no upscale output (NGX initialization or capability check failed ...)` |
| Reflex (nvapi64.dll) | not armed: `reflex: presenting adapter vendor=1002 is not NVIDIA: Reflex off ([reflex] fps_limit still holds, on the CPU)`; `fps_limit` is enforced by the CPU limiter (reflex.cpp `cpu_limit`) |
| DLSS Frame Generation (NGX D3D12, vkd3d-proton) | `[fg] backend=auto` uses FSR 3.1: `fg: presenting adapter vendor=1002 is not NVIDIA: Frame Generation uses FSR 3.1 ([fg] backend)`; with `backend=dlss`: `... DLSS Frame Generation off ([fg] backend=dlss)` and presents stay plain |
| texture LOD bias for the render scale | now applied on every vendor (it was NVIDIA-only because only DLSS upscaled) |

Stereo, world (NPCs, LOD, teleport), cloth and the lab channel have no vendor dependency. The
nvngx DLLs stay in the mod folder; nothing loads them on another vendor. In r89 no `ngx:` line
appears.

Under FSR, some FG log lines still name DLSS-G because the code is shared:
- `fg12: DXGI color space 0 format 28, DLSS-G SDR`;
- the `completion check` perf line, which counts 0 of 0 under FSR.

## Verification (lab, 2026-12-12)

The `origins` lab instance ran on an RTX 5070 Laptop GPU, GE-Proton11-12 and DXVK v3.1.1-174.
The game used the instance's `lab` graphics profile (the in-game Ultra High preset), in
Discovery Tour at `giza-sphinx`. The instance display was 1280x800 for these runs, then restored
to 1280x720@60.

| run | setup | result |
| --- | --- | --- |
| r86 | 1280x800@60, virtual clock, `upscaler.backend=fsr quality=quality`, `fg.backend=fsr` | Wine's d3dcompiler refused 4 headers. Upscaler: 7 of 9 passes, accumulate failed (X3508). FG: 19 of 26, with X3508 and X4026. The FG backend logged `shaders FAILED, presenting normally`, and the upscaler kept the game's TAA (each failure handled as designed). |
| r87 | same, with the fxc patches above | All shaders compile: upscaler 9/0 in 0.8 s, frame generation 26/0 in 2.7 s (background thread). FSR FG generates from the first frame (`reset=1`, then 0), HUD-less input, engine camera. Stills below. |
| r88 | 1280x800@**90**, **real clock**, the Deck preset: `fg.count=2 fg.target_hz=90 reflex.fps_limit=45`, FSR Quality, `fg.backend=fsr` | `fg real 45.0 fps + generated 45.0 fps = 90.0 presents/s (fail 0, resets 0, cpu waits 0)`; present trace below |
| r89 | as r88, with `upscaler`/`fg` backend **auto** and a simulated AMD GPU: `env.PROTON_ENABLE_NVAPI=0 env.DXVK_ENABLE_NVAPI=0`, `DXVK_CONFIG="dxgi.customVendorId = 1002; dxgi.customDeviceId = 163f; dxgi.hideNvidiaGpu = True"` | `adapter: ... vendor=1002 device=163f`. Both backends chose FSR (log lines in the table above). No `ngx:` line, no error. 45.1 + 45.1 = 90.2 presents/s. The FP16 and AMD (`FFX_PREFER_WAVE64`, msad4) shader permutations compiled and ran. |
| r90 | shipped defaults (auto) on NVIDIA, 1280x800@90 | DLSS unchanged: `upscaler: backend=auto -> dlss (NVIDIA adapter)`, `NVSDK_NGX_D3D12_Init -> Success`, `fg real 45.0 fps + generated 45.0 fps = 90.0 presents/s ... [d3d12]` |

**GPU cost** (measured from D3D11 timestamp queries, the `perf:` lines every 2 s; render
854x534 -> 1280x800, FSR Quality, steady state):

| pass | RTX 5070 Laptop | how |
| --- | --- | --- |
| FSR 3.1 upscale | 0.22 ms (0.25 ms with the AMD permutations, r89; 0.32 ms at native AA) | `upscale gpu X ms [fsr]`, r87/r88/r89 |
| FSR FG prepare | 0.012-0.017 ms | `perf: fsr-fg gpu ... prepare`, r88/r89 |
| FSR optical flow | 0.355-0.372 ms | same line |
| FSR frame interpolation | 0.23-0.25 ms | same line |
| FSR FG total per generated frame | 0.61-0.64 ms | same line |
| for comparison: DLSS Quality / DLSS-G per generated frame | 0.85 ms / 1.57 ms | r90, same scene and size |

In r87 under the virtual clock, some 2 s windows showed up to 1.4 ms for FG, mostly in prepare.
That is the GPU clocking down between the clock's bursts, not FSR work: real-clock runs are
steady at 0.61 ms.

**Pacing** (r88; present trace `[fg] trace_presents`, 1200 presents while
`quiver lab mouse origins 6000 0 --steps 1500` turned the camera; analysed with
`tools/fg-pacing.py build/fgtrace/fsr-r88 --hz=90`):

- 87.3 presents/s over 13.7 s, 600 generated and 600 real presents. The span includes one
  448 ms game stall: game arrival max 448 ms (streaming while turning).
- Present-call interval: p50 11.10 ms, p10-p90 10.59-11.57 ms (generated to real p50 11.11,
  real to generated p50 10.97).
- Generated frame placement: shift ratio p50 0.500 (p10-p90 0.488-0.514), 0 of 118 outside
  [0,1]. The generated image is midway between its real frames.
- No ordering violations and no dropped generated frames. The game never waited for the
  present thread. Present thread: generated frame presented 3.5 ms after the game's Present,
  real frame 14.6 ms after.
- Display models at 90 Hz (tools/fg-pacing.py, simulated from the timestamps; the lab's
  headless gamescope has no real vblank):
  - fifo: 25 % of vblanks repeat a frame, 2.6 % of frames never shown;
  - mailbox: 27 % and 4.4 %.

  Pharos's present thread paces on its own clock, at 11.1 ms. On a fixed 90 Hz scanout,
  presents land around vblank boundaries, so jitter of ±0.5 ms turns into repeats and skips.
  On the Deck, SteamOS's frame limiter and gamescope latch to the real vblank. Whether that
  hides it has to be checked on the Deck: see the recipe. With `[fg] pace=smooth` the generated
  frame lands half a measured frame interval before the real one, so a 45.0 fps base gives the
  even 11.1 ms cadence measured here.

Stills (r87, `[fg] show=real` for the upscaler modes, `show=generated` for a generated frame;
`--settle 3`; crops 0.30,0.25,0.30,0.35):

![Crops: game TAA at 0.667, FSR native AA, FSR Quality, Balanced, Performance, DLSS Quality, an FSR generated frame](img/fsr-modes-giza-r87.jpg)

- Full frames: [FSR Quality](img/fsr-quality-giza-r87.jpg), [an FSR 3.1 generated frame](img/fsr-fg-generated-giza-r87.jpg).
- Laplacian sharpness (`quiver lab shot --metrics`): game TAA at the same 0.667 scale 9.2, FSR
  Quality 17.8, Balanced 13.9, Performance 14.4, native AA 23.5, DLSS Quality 16.6, the FSR
  generated frame 16.7.
- FSR Quality resolves as much detail as DLSS Quality here. The jitter sign is right: a wrong
  sign gives a soft, crawling image, and this one is sharp and steady when still. Performance
  shows stair-stepping on the long shadow edges.
- The generated frame has no visible tearing or holes around Bayek or the eagle.
- Live switching worked in r87: FSR Quality to Balanced to Performance to native AA to DLSS, and
  `enabled=0/1`, all through `quiver lab set`, with no restart.

Not verified yet:

- A real AMD GPU and the Deck itself (r89 simulates only the vendor ID: NVIDIA hardware ran the
  AMD shader permutations).
- Motion artefacts of FSR FG in fast motion, beyond the pacing trace.
- `[fg] backend` switching live (it is `apply = restart`).
- HDR with FSR FG (refused by design).
- The Deck's real vblank behaviour.

## The world map (Deck report, 2026-12-15)

**The report:** on the Steam Deck with FSR 3.1 Quality, FG off, `fps_limit=45`, the High preset and
1280x800, the world map looks noisy while it pans or zooms. It looks fine when the map is still, and
gameplay looks fine. This happens on both the Discovery Tour map and the story map. The Deck run that
would reproduce it was stopped because the person was using the Deck, so **the cause on the Deck is
still open**. What was established on framework:

**Camera** (live: one log line per change since this fix, `upscaler: FSR camera near N far F fov D`;
r97-r100):

| view | near | far | vertical FOV | camera height |
| --- | --- | --- | --- | --- |
| world (Giza, Siwa) | 0.1 | 59,919 | 45 deg | on the ground |
| world map, as opened | 1.0 | 8,005 | 60 deg | about 1,000 m |
| world map, zoomed out | 1.0 | 8,005 | 60 deg | about 2,000 m |

Origins' projection has a **finite** far plane (static: `camera_from` reads it from ClipXYZToViewPos;
an infinite projection would give 1e7). In the world it is far enough that the infinite
approximation is off by under 2 % at 1 km. On the map the terrain lies at 1-4 km against an 8 km far
plane, so FSR's `DEPTH_INFINITE` reading of the map's depth was 14 % (1 km) to 50 % (4 km) too far,
and non-linearly so (static: reversed-Z device depth `n(f-z)/(z(f-n))` read back as `n/d`).

**Fix** (this commit): `evaluate_fsr` passes the camera's far plane (`fsr::Inputs::far_z`) whenever
it is finite (under 1e6), and FSR's contexts are created without `DEPTH_INFINITE`. FSR frame
generation in Origins and Aegis gets it too: before, only the anvil11 ports had it. `[upscaler]
debug=fsr_infinite` brings back v34's infinite far plane live, for A/B checks. FSR uses the planes
only to turn depth into view-space depth: in its disocclusion test (a relative threshold, 0.67 % of
the depth at 854x480), its velocity and distance factors (`ReconstructedDepthMvPxThreshold`, the
20 m accumulation factor) and the luma instability. So the fix corrects those, but it isn't
expected to remove a large artefact by itself: on NVIDIA the map looked the same both ways.

**Ruled out on framework** (RTX 5070 Laptop, 1280x720, FSR Quality 854x480, `fsr_fp16` auto = on):

| check | how | result |
| --- | --- | --- |
| camera read on the map | a per-frame log line in a test build (r97-r100) | valid every frame; `c.ok`, FOV in range, so the map's planes are used, not stale world values |
| resets, skipped frames | a counter in a test build (r97-r99) | 0 resets and 0 frame gaps per 60 FSR evaluations on the map; one TAA pass per present |
| motion vectors, panning | `debug=motion` vs the content shift between two consecutive frames (phase correlation, 3x3 patches; Siwa map, virtual clock, `d` held 20 frames) | content -4.5..-5.0 px per frame, MVs +4.5..+5.0 px (prev - cur): ratio 0.95-1.01, sign right |
| motion vectors, zooming | the same on a wheel step (4 frames in) | radial field, ratio 0.88-1.13 in the 8 outer patches (the scale change lowers the correlation peaks) |
| temporal stability, still | frame-to-frame RMSE over a 560x400 crop, 8 stepped frames (r97) | FSR 0.0045, DLSS 0.0065, game TAA 0.0030 (drifting cloud shadows included) |
| look while panning | stills mid-pan on the paused virtual clock, the same frame for each backend (r100, below) | FSR as clean as DLSS, with or without the far plane (no visible difference between them); the game's TAA is softer |
| FSR frame generation on the map | `fg.backend=fsr`, `show=generated` vs `show=real` (r98) | generated frames as clean as real ones |

![Siwa world map mid-pan, the same frame: FSR with v34's infinite far plane (top left), FSR with the far plane (top right), DLSS (bottom left), the game's TAA (bottom right); 2x crops](img/fsr-map-pan-siwa-r100.jpg)

**What only the Deck has** (the hypotheses as of 2026-12-15; on 2026-12-17 two bugs were found
statically, one of them in FSR's FP16 build: see "FP16 pyramids and the accumulate pass's motion
vectors" below):

1. **RADV and real 16-bit maths.** FSR's FP16 variants (`min16float`) most likely run in FP32 on
   NVIDIA under DXVK (not checked), so framework may never see FP16 precision. On RDNA2 they may run
   at 16 bits, and motion makes FSR
   reproject history and dilated depth and velocity. `fsr_fp16=off` (restart) on the Deck
   separates this.
2. **The Lanczos LUT variant** (`lut=1`, AMD only). On framework it ran only in r89 (simulated
   AMD, in the world), never on the map.
3. **45 fps and 1280x800.** Panning moves more per frame at 45 fps (about 4.3 render px, against 3.1
   at 62.5 Hz in r100, if the map pans at a fixed speed), and the aspect differs. On framework the
   real clock at 45 fps (r99) was only checked still, not panning.
4. **The far plane** (fixed here). It changes the disocclusion threshold by 1.1-2x on the map,
   enough to tip borderline pixels in motion.

**The Deck test to run** (when the person isn't using the Deck; the recipe above for the instance):

1. Upload a stripped build: `x86_64-w64-mingw32-strip` a copy of `build/mod/d3d11.dll`, plus
   pharos.ini and quiver-options.toml. The nvngx DLLs aren't needed on the Deck. The unstripped DLL
   is 54 MB, too slow over the Deck's Wi-Fi.
2. Launch with the person's settings: `upscaler.quality=quality fg.enabled=0
   reflex.fps_limit=45` (backend auto = FSR), the `deck` profile (High), real clock, `--dt
   giza-sphinx`, then `m` for the map.
3. Pan by holding `d` for about 1 s and zoom with the wheel (`quiver lab exec origins -- xdotool
   click 5`). Take a shot mid-motion (`--settle 0`) for each of `debug=none` (the fix),
   `debug=fsr_infinite` (v34) and `enabled=0` (the game's TAA), all live through `quiver lab set`.
4. Relaunch with `upscaler.fsr_fp16=off` and repeat step 3. If that is clean, hypothesis 1 holds.
5. Check pharos.log for `fsr: context ... fp16=1 lut=1 far plane finite` and the
   `upscaler: FSR camera near 1.000 far 8005` line when the map opens.

## FP16 pyramids and the accumulate pass's motion vectors (Deck report, 2026-12-17)

**The report:** on the Steam Deck (RDNA2, RADV, Proton/DXVK) FSR 3.1 Quality with FG off at 45 fps:
Odyssey (Aegis dev.49) is "a boiling mess except when the camera is in motion". In Origins (Pharos
v34) the world map is noisy while it pans or zooms. On framework (NVIDIA, FSR forced) both looked
clean (r97-r100, "The world map" above).

**Bug 1: the luma and shading change pyramids did nothing with FP16 on** (static, then measured
in the precompiled table). `fsr_fp16=auto` turns FP16 on where the device reports 16-bit min
precision. DXVK reports it on both framework and the Deck (`device min16 yes`). The SDK's host
code then sets `ALLOW_FP16` on every upscaler pass but RCAS, and Pharos compiled each of them with
`FFX_HALF=1`. AMD doesn't:
- AMD's blob accessors (`sdk/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp`,
  v1.1.4) use the 16-bit flag only for shading change, prepare reactivity, accumulate (and
  sharpen), RCAS on Xbox and the reactive generator. The luma pyramid, shading change pyramid,
  prepare inputs, luma instability and debug view passes take it as an unnamed, ignored
  parameter (static: the source, read 2026-12-17). The frame interpolation and optical flow
  accessors ignore it in every pass.
- The two pyramids can't work in FP16 anyway. In `ffx_fsr3upscaler_luma_pyramid.h` and
  `ffx_fsr3upscaler_shading_change_pyramid.h` the `FFX_HALF` versions of `SpdLoadSourceImageH`,
  `SpdLoadH` and `SpdStoreH` are stubs that return zero and store nothing (static).
- So Pharos's FP16 builds of passes 1 and 2 were the same 812-byte shader, against 23,620 and
  136,880 bytes in FP32 (measured: build/generated/fsr_dxbc.inc). They wrote no luma mips, no
  `FarthestDepthMip1`, no shading change pyramid and no frame info.
- What reads those: the accumulate pass's distance factor (`0.75 - FarthestDepthMip1 / 20 m`), the
  luma instability pass (also `FarthestDepthMip1`) and the shading change pass (the SPD mips), which
  feed the history weights and locks; the frame info's scene luma feeds the lock logic (static).
  The SDK clears the SPD mips and frame info only on a reset. `FarthestDepthMip1` is never cleared
  (it is one of the SDK's aliasable, discardable resources), so it held whatever memory D3D11/DXVK
  gave the texture: harmless on framework, evidently not on RADV. These terms weigh most when the
  camera is still (motion lowers the history weight by itself), which fits "boiling except in
  motion".

**Bug 2: the accumulate pass read the raw motion vectors** (static; vendor-independent). Its pass
file binds `r_dilated_motion_vectors` to t2 under `#if FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS`
and `r_input_motion_vectors` to t2 under `#else`. Pharos read the bindings from every
`#define *_BIND_*` line, ignoring the `#if`, so both were bound to t2 in turn and the input
vectors, bound last, won. With `mv_x/y=1` they have the dilated vectors' scale, so the history was
reprojected with undilated motion: wrong only at depth edges in motion.

**Fix** (both in `src/fsr/hlsl.cpp`, shared by the runtime and the build's precompiler):
- `hlsl::uses_half(key)` builds with `FFX_HALF=1` only the passes AMD builds in FP16 (shading
  change, prepare reactivity, accumulate and accumulate-sharpen; the reactive generator, unused).
  Keys keep the host's flag bits, so the table still has every variant the host asks for. Frame
  interpolation and optical flow build without `FFX_HALF` (their FP16 blobs were already identical
  to the FP32 ones: their passes `#undef FFX_HALF`).
- `hlsl::active_source(src, key)` drops the lines of inactive `#if/#ifdef/#ifndef/#else` branches
  before the bindings are read. Checked with a test program over every pass (under Wine): only
  the accumulate passes change, 14 -> 13 bindings, t2 = `DILATED_MOTION_VECTORS` with low-res
  motion vectors (`INPUT_MOTION_VECTORS` without).
- Precompiled table after the fix: the FP16 pyramids are 23,620 and 136,880 bytes like the FP32
  ones; 82 variants, 35 distinct blobs, 516,516 bytes.

**Affected:** every D3D11 port that uses `src/fsr`: Pharos (Origins), Aegis (Odyssey), Gaslight
(Syndicate) and Lumière (Unity), for the upscaler with `fsr_fp16` on or auto (the default) on any
GPU whose driver reports min16 (bug 1), and for the upscaler in every configuration (bug 2).
FSR frame generation is not affected by either. Bifrost (Valhalla) is not: it uses AMD's signed
DX12 DLL and AMD's own blobs.

**Live checks** (framework, NVIDIA, FSR Quality forced, `fsr_fp16=on`):
- Origins, virtual clock, Giza, before (r101) and after (r102) the fix: crop RMSE between stepped
  still frames 0.0042 -> 0.0020, pixels changing by more than 4/255 0.90 % -> 0.11 % (measured;
  the time of day differed between the runs, so indicative only).
- DLSS regression (Origins, defaults, real clock), r103 (after) and r104 (before): the same in
  both. `backend=auto -> dlss`, feature 854x480 -> 1280x720 ok, first evaluate ok, 30 fps, DLSS
  0.855 ms on the GPU. DLSS-G initialised (`available=1`) but generated no frames in either run:
  a lab condition that predates this change, not a regression.
- The user then ran the Deck with `fsr_fp16=off`: Odyssey still boiled with the camera still. So
  bug 1 was real but not the Deck's main cause; that is the LUT below.

## The Lanczos LUT on AMD GPUs (Deck report, 2026-12-17)

**The bug: the LUT that AMD GPUs reproject history with held 1.0 for every x < 1** (static, then
measured). The SDK's host code fills a 128-texel R16_SNORM table with `lanczos2(x) * 32767` for
x = 0..2. Only the accumulate pass's history reprojection reads it, and only in the LUT
permutation, which the SDK picks for devices whose wave lanes span 32..64. Pharos reports that
range for AMD adapters, so only AMD gets the LUT (`fsr.cpp`, `get_caps`).
`lanczos2()` begins `abs(value) < FFX_EPSILON ? 1.f : ...`. With only `<cmath>` included, MinGW's
unqualified `abs(float)` is the C library's `abs(int)`; MSVC's headers give it a float overload.
So every x below 1 truncated to 0 and got the weight 1.0. The bug was in the build, not the SDK:
- Measured: a test program built with the same flags prints `abs(0.5f)` as 0. With `-include
  math.h` (whose `using std::abs` adds the float overload to the global namespace) it prints 0.5.
  `-Wfloat-conversion` over the SDK host sources finds this line and the same function in
  `ffx_frameinterpolation.cpp`. Frame interpolation never uses it: it has no LUT resource.
- Live, Aegis r42 (framework, AMD simulated): a one-time readback of the LUT texture
  (`fsr: Lanczos LUT read back`) gave `[32]=32767 [48]=32767 [64]=-162`, where 18601 belongs at
  [32]. Texels 0..63 all held 1.0.
- Effect (static): even with no motion, the reprojection samples at x = 1 sit between texels
  63 (1.0) and 64 (about 0), so each frame filtered the history with weights of about
  [0.5, 1, 0.5]. The deringing clamp then cut it back to its four nearest texels. The history was
  blurred again every frame while the new jittered samples kept adding detail. The result was
  blotchy, "watercolour" history that shimmers with a still camera. In motion the history weighs
  less, so it looked better, which fits "boiling except when the camera is in motion".

**Reproduced on framework** (live, measured): Aegis in the `aegis` lab at 1280x800, real clock,
`fps_limit=45`, FSR Quality forced, FG off. AMD was simulated with `DXVK_CONFIG="dxgi.customVendorId
= 1002; dxgi.customDeviceId = 163f; dxgi.hideNvidiaGpu = True"` and NVAPI off, so the log read
`vendor 1002` and `lut=1`. `debug=fsr_lut_on|fsr_lut_off` (new, live) forces the permutation for an
A/B within one run. Detail is the Laplacian variance of a rock and grass crop, mean of 8 shots
(x1e-4). The scene was the Heir of Memories cliff, standing still. The camera sways 1-2 px by itself
and the grass moves in the wind, so frame-to-frame RMSE doesn't isolate the upscaler here; detail
does:

| run | LUT texture | FSR Quality, LUT on | LUT off | FSR at 0.5, LUT on | LUT off | game TAA |
|-----|-------------|--------------------:|--------:|-------------------:|--------:|---------:|
| r41 | broken | 21.6 | 50.4 | 10.7 | 24.9 | 4.2 |
| r43 | fixed (read back exact) | 47.9 | 48.8 | 26.8 | 25.6 | 4.6 |

On NVIDIA without simulation (r39), FSR Quality measured 40.2 and DLSS Quality 47.3. Shots are in
the session's scratchpad (`lut_fix_ab.jpg`: frames 4 and 5 of the crop, before and after). They
show the blotchy history before the fix and clean grass after.

**Fix:** `CMakeLists.txt` force-includes `<math.h>` for the SDK host sources. They stay unmodified.
`fsr.cpp` reads the LUT back once per process when the LUT permutation runs and logs `ok` or
`WRONG` with the largest error against `lanczos2`. That makes it a one-line check on a real AMD GPU.

**On the Deck** (live): Pharos v35 in a Deck lab (r9, 1280x800, FSR Quality, fp16 on) logged
`fsr: Lanczos LUT read back: ok (largest error 0/32767)` at 44.2 fps. On 2026-12-18 the user played
Aegis dev.50 and Pharos v35 on the Deck with `fsr_fp16` on and reported that Odyssey no longer boils
with the camera still, and that Origins' world map is clean while panning and zooming (user report,
not measured).

**Affected:** every D3D11 port built from this tree (Pharos, Aegis, Gaslight, Lumière) on AMD GPUs
(the Steam Deck included) with FSR, whatever `fsr_fp16` says. NVIDIA and Intel are not affected,
because they never get the LUT unless `debug=fsr_lut_on`. Neither is FSR frame generation, nor
Bifrost, which runs AMD's MSVC-built DLL.

**Other Deck questions, checked on framework** (live, Aegis r39-r43):
- The "50%" in Odyssey's menu: Options > Display > Resolution Modifier showed "50%" with
  `PixelDensity=0.66667` in the lab's ACOdyssey.ini and the log reading `render 854x534 ->
  1280x800`. The slider's label rounds an off-step value; the game renders at 0.667. Answering YES
  to the "apply changed settings" dialog left both unchanged. Aegis writes PixelDensity through
  `SHGetKnownFolderPath(FOLDERID_Documents)` inside the game process, the same Documents folder the
  game reads (static; a Quiver profile's own Documents copy was not checked on the Deck).
- Jitter: Odyssey's sequence has 8 phases (`distinct_jitters=8`) at both 0.667 (854x534) and 0.5
  (640x400). FSR's own sequence would have 18 and 32. Fewer phases cost some convergence, as they
  do for DLSS, which gets the same 8. They don't change with the render scale and are not the
  boiling.
- FSR at 0.5 with the fixed LUT keeps about half the detail of Quality (26.8 against 47.9 above),
  as expected for a quarter of the pixels.

**Not verified:** a desktop AMD card, and a measured before and after on the Deck itself.

## Gaslight and Lumière (anvil11)

The shared Anvil D3D11 engine (`src/ports/anvil11*`) that serves Gaslight (AC Syndicate) and
Lumière (AC Unity) links the same FSR backend (`src/fsr`) and frame generation code
(`src/fg/fg_d3d12.cpp`, `PHAROS_FSR_FG` is now defined in every build). The FSR upscaler takes the
inputs the port already builds for DLSS: the graded scene colour, the R32F depth copy (reversed Z,
near 0.1), the depth-derived camera motion vectors (RG16F, render-size units through
`motionVectorScale` = render size) and the jitter in pixels with the port's `jitter_x/y` signs. It
writes the port's RGBA8 output, so scene fit, Vert+, `mode_shape`, the live render scale, UI
redirection and the unjitter of UI draws are the same code for both backends.

AnvilNext 2.0 has a **finite far plane** (about 1200-3500 in the engine camera; Origins has an
infinite one), so `fsr::Inputs` and `fsr::FgFrame` gained `far_z`; 0 keeps DEPTH_INFINITE (Origins
and Aegis are unchanged) and a finite value creates the contexts without it. Static.

### Options (gaslight.ini / lumiere.ini, page "Upscaling and frame generation")

| key | values | applies |
| --- | --- | --- |
| `[upscaler] backend` | `auto` (default) \| `dlss` \| `fsr` | live (r6, r11) |
| `[upscaler] quality` | as before; FSR's ratios 1/1.5, 1/1.7, 1/2, 1/3 when FSR is the backend; `dlaa` = FSR native AA | live (r11, r13) |
| `[upscaler] fsr_sharpness` | 0..1, default 0.5 | live (read every evaluate; not compared visually) |
| `[upscaler] fsr_fp16` | `auto` \| `on` \| `off` | restart |
| `[fg] backend` | `auto` (default) \| `dlss` \| `fsr` | restart |

`[upscaler] backend=auto` picks DLSS only when the physical adapter (Vulkan interop) **and** the
DXGI vendor are NVIDIA's (DXGI unknown counts as NVIDIA) and NGX isn't unavailable; otherwise FSR.
The physical vendor matters because a DXVK game profile can present an AMD GPU as 10de to ACS; the
DXGI vendor because DXVK presents an NVIDIA GPU as 1002 when NVAPI is off. `dlss` keeps the old
physical-only check, so it behaves as before. `[fg] backend=auto` uses the same rule
(`anvil11::sr::nvapi_adapter`), and also falls back to FSR on NVIDIA when DLSS-G can't start
(as in Origins: before this, a failed D3D12 device meant no frame generation). Static and live
(r12 log lines below).

Fallbacks without NVIDIA, one log line each (live, r12):

- NGX: not loaded (no `ngx:` line); `sr: upscaler backend fsr (auto: DXGI presents the NVIDIA
  adapter as another vendor (NVAPI off); adapter vendor 10de, DXGI 1002)`.
- NGX warm-up device: not created (it belongs to the NGX start, which only `dlss` runs).
- Reflex / NVAPI: `reflex: presenting adapter (vendor %04x, DXGI %04x) is not an NVIDIA adapter
  with NVAPI: Reflex off, NVAPI not loaded ([reflex] fps_limit still holds, on the CPU)`.
- DLSS-G: `fg12: Frame Generation backend FSR 3.1 frame interpolation (auto: the adapter isn't
  NVIDIA's, vendor 1002): shaders ready after 1.7 s`; with `[fg] backend=dlss`: `fg: adapter vendor
  %04x is not NVIDIA: DLSS Frame Generation off ([fg] backend=dlss)`.

Limits (static): HDR Super Resolution and HDR frame generation stay DLSS-only. On an HDR swapchain
with FSR selected, one `sr:` / `fg:` line says so and the game's own path runs, as in Pharos.
Stereo SR uses FSR's two eye contexts but is unverified. Stereo FG stays DLSS-G only, with one
`fg12:` line.

### The shader compiler (solved by the precompiled shaders)

Since the precompiled shaders (see "Precompiled shaders"), Gaslight and Lumière need no shader
compiler at runtime: Gaslight r15 ran FSR SR and FSR FG from them, with no d3dcompiler_47.dll in
the install. What follows is why they were needed.

Syndicate ships no d3dcompiler_47.dll (static: its install folder), and neither does Unity (static: no `d3dcompiler*` file
in the `lumiere` lab clone of the Steam install on rayblaster, 2026-12-15), so the process gets
Proton's builtin. In GE-Proton11-12 that is vkd3d-shader's HLSL compiler, and it refuses FSR 3.1's
HLSL (measured):

- **r6, upscaler:** 5 of 9 passes compiled; prepare_inputs, luma_pyramid, shading_change_pyramid
  and accumulate failed.
- **r5, frame interpolation and optical flow:** 6 of 17 compiled.
- **Errors (E5xxx, not fxc's X codes):**
  - `Function "ffxFract" / "ffxLerp" is already defined`, because `min16float` overloads collide
    with `float` ones;
  - `Unexpected modifier used on a function`;
  - `Unknown modifier "globallycoherent"`;
  - `Failed to evaluate constant expression` and duplicate `case`.

The fallbacks work as designed. The upscaler logs `sr: FSR 3.1's shaders failed to compile: the
game's own rendering (see fsr: lines)` and the game renders natively with its own AA (r6). Frame
generation presents normally (r5). In both cases, `[upscaler] backend=dlss` live still worked (r6).

With Microsoft's d3dcompiler_47.dll placed next to ACS.exe, everything compiles: upscaler 9/0 in
0.9 s, frame generation in 2.4-3.0 s. For the lab runs, the copy came from the Origins install and
was put in a scratch mod folder only; it was not committed or packaged.

**Shipping question, closed.** The packages don't include that DLL, and the repo carries no SDK
binaries. Before the precompiled shaders, FSR in Gaslight and Lumière worked only where the person
had Microsoft's compiler (winetricks `d3dcompiler_47`, or a copy next to the game). Of the two
fixes considered (precompiled DXBC for the permutations the host asks for, or HLSL changes that
vkd3d-shader accepts), the first is now built.

### Verification (Gaslight, framework RTX 5070 Laptop, lab, 2026-12-12)

All runs used the `gaslight` instance on framework, the `seq4-evie` fixture (imported from
rayblaster's cache) and the real clock. The Aegis and Bifrost agents ran Odyssey and Valhalla on
the same 8 GB GPU throughout, so **every timing is rough**. VRAM sat at 7.6-7.7 of 8.1 GB with
three games.

| run | setup | result |
| --- | --- | --- |
| r5 | 1280x800, defaults + `fg.enabled=1`, Wine's compiler | DLSS SR as before. DLSS-G: `D3D12CreateDevice -> 0x80004005` (VRAM pressure, see r14), so `auto` fell back to FSR FG, whose shaders failed (11 of 17), and presents stayed normal. The game later exited with an Xlib `GLXBadContextState` error. |
| r6 | 1280x800, `upscaler.backend=fsr`, Wine's compiler | FSR shaders failed, the game's own rendering, one log line. Live `backend=auto` then gave `sr: upscaler backend dlss (auto: NVIDIA adapter ...)`: NGX started lazily, and the first DLSS evaluate was ok. |
| r7, r8 | 1280x800, FSR SR + FSR FG, Microsoft's compiler | Both generated (r7: `fg real 30.5 fps + generated 30.5 fps = 61.0 presents/s [fsr]`, 0.66 ms per generated frame). Then r7 froze about 65 s in, during a VRAM-starved stretch (2-10 real fps), and r8 exited with an Xlib `BadAlloc` (GLX). |
| r9, r10 | 1280x800, FSR SR, **FG off** | r9 also exited with `BadAlloc` (GLX), so the exits aren't FG's. r10 never presented, and a container restart cleared it. The exits match the host's VRAM pressure; ACS.exe itself makes the GLX call. |
| r11 | 1280x800, FSR SR, Microsoft's compiler, then FG live | Stills below. `quality` was switched live to Quality 853x533, Balanced 753x471 and Performance 640x400; native was 1280x800. `backend` fsr→dlss→fsr live: one `sr: upscaler backend` line each and no failures. `[fg] enabled=1` live: FSR FG ready in 3.0 s, then a pacing trace (below). |
| r12 | 1920x800, simulated AMD (`env.PROTON_ENABLE_NVAPI=0 env.DXVK_ENABLE_NVAPI=0 DXVK_CONFIG=dxgi.customVendorId=1002`), defaults + `fg.enabled=1` | Both `auto`s picked FSR (lines above), and nothing loaded NGX. **The game's own rendering was corrupt** with the vendor faked, even with SR off (`on=false`, native 1920x800). Syndicate itself takes vendor-specific paths, so this run checks only selection, not images. |
| r13 | 1920x800 (2.4:1), FSR SR, Microsoft's compiler | Stills: Quality 1280x533, Balanced 1129x471, Performance 960x400, native 1920x800. Vert+ framing, HUD in the 16:9 core. |
| r14 | 1920x800, shipped gaslight.ini (defaults), no extra DLL | DLSS regression: `sr: upscaler backend dlss (auto: NVIDIA adapter ...)`, first DLSS evaluate ok at 1280x533 → 1920x800, image as before. `[fg] enabled=1` live: D3D12 device ok, `FrameGeneration available=1, MultiFrameCountMax=5`, `fg real 30.0 + generated 30.0 = 60.0 presents/s [d3d12]`, 2.2 ms per generated frame. DLSS-G is unchanged. |

**Stills** (r11, 1280x800; r13, 1920x800; Quality/Balanced/Performance and native, idle camera):

- No ghosting, shimmering or broken areas in the scene or on the character.
- The HUD is unaffected.
- The images look as expected for each ratio.
- They were not committed: the main-menu frames show the account name, and in-world frames were
  only inspected.

**FSR FG pacing** (r11, trace of 1200 presents during a slow right-stick yaw, `tools/fg-pacing.py`):

- 60.1 presents/s: 600 generated and 600 real.
- Present-call interval: G→R 16.71 ± 0.07 ms, R→G 16.62 ± 1.54 ms.
- 0 ordering violations.
- Position residual against present time: σ 0.021 px (1.0 ms).
- The game's arrivals were 33.3 ± 1.7 ms apart (the 30 fps cap from the auto cap at 60 Hz).

**GPU time** (rough, under contention; `quiver lab gpu` held the lock but Odyssey kept running):

| what | 1280x800 | 1920x800 |
| --- | --- | --- |
| FSR SR (camera motion + upscale, Quality) | 0.24-0.28 ms (r11) | 0.28-0.32 ms (r13) |
| DLSS SR (same, Quality) | 0.58-0.63 ms (r11) | about 1.0 ms (r14, one sample) |
| FSR FG per generated frame | 0.61 ms = optical flow 0.36 + interpolation 0.24 (r11) | not measured |
| DLSS-G per generated frame | not measured | 2.2 ms (r14) |

Not verified:

- **Lumière:** its instance is on rayblaster, which didn't answer for this whole session. It
  shares every line of the engine code (only the profile, game and camera files differ), but no
  run exists.
- ~~Without Microsoft's compiler, FSR doesn't run at all in either port.~~ Fixed by the
  precompiled shaders (Gaslight r15; Lumière static only).
- A real AMD GPU and the Deck: Syndicate is owned but not installed on the Deck, and Unity isn't
  listed there.
- Stereo with FSR SR.
- HDR (DLSS-only by design).
- `fsr_sharpness` visually.
- FSR FG in fast motion.
- `[fg] backend` live (it is `apply = restart`).

Lumière run to do on rayblaster (`lumiere`, 1920x1080@60):

1. Run the same matrix as r11/r13/r14 with the packaged mod alone (precompiled shaders; no
   compiler in the mod folder). The log should say `fsr: shaders ready: 9 precompiled, 0 compiled
   at runtime, 0 failed`.
2. Check that Unity's camera and finite far plane reach FSR: look for the `sr: first FSR 3.1
   evaluate ok ... near/far/fov` line.

A Deck test needs:

- Syndicate installed on the Deck;
- the checklist below with the port's ini instead of pharos.ini.

## Steam Deck

### The presets

Measured on a Steam Deck OLED at its 15 W limit (below): frame generation can't hold a 45 fps
base there. Two Quiver presets (dist/options/pharos.toml) cover the Deck:

| preset | upscaler | frame generation | base cap (`reflex.fps_limit`) | output | panel |
| --- | --- | --- | --- | --- | --- |
| `steam-deck-45` | FSR 3.1 Quality (`backend=auto`) | off (`fg.enabled=0`; the F9 key turns it on) | 45 | 45 fps | 90 Hz |
| `steam-deck-fg-72` | FSR 3.1 Quality | FSR 2x (`fg.backend=auto`, `count=2`, `target_hz=72`) | 36 | 72 presents/s | 72 Hz, game graphics one step below High on Shadows, Ambient Occlusion, Fog and Environment |

The ini's shipped defaults stay desktop defaults (`quality=custom`, `fps_limit=0`).

SteamOS settings, from the quick-access menu, Performance tab:

- **Frame limit: off.** gamescope's limiter counts presents, and with FG every generated frame
  is one. A limit at the base rate would halve the output. Pharos's own `fps_limit` is the base
  cap.
- **Refresh rate:** 90 Hz for `steam-deck-45`, 72 Hz for `steam-deck-fg-72`. In general the
  refresh rate is twice the FG base cap, with `fg.target_hz` set to it.
- **Allow tearing: off.**
- **Half-rate shading: off.**
- In the game: VSync off, frame-rate cap unlimited (Pharos caps), the 1280x800 display.

The pre-measurement estimate was right that 45 + FG doesn't hold, but for the wrong reason.
- The limit is GPU time at the clocks the shared 15 W leaves the GPU (1.0-1.3 GHz).
- FSR FG costs 5.2-6.4 ms per generated frame there, at least 2.5x the estimate's low end.
- The CPU, which public reports name, is not the limit in Discovery Tour.

### Measured on the Deck (lab, 2026-12-12)

All runs are on the user's Steam Deck OLED as a Quiver lab machine:

| item | value |
| --- | --- |
| APU | "AMD Custom GPU 0932", RADV VANGOGH, vendor 1002 device 1435 |
| GPU clock range | 200-1600 MHz |
| power cap | 15 W (`power1_cap`), shared by CPU and GPU |
| Proton / DXVK | GE-Proton11-16, DXVK v3.2-11 |
| lab instance | `origins` with headless gamescope, real clock |
| settings | 1280x800, Discovery Tour |
| graphics profile `deck` | tools/lab/profiles/deck.set: High, the values from the Deck's own ACO.ini |
| graphics profile `deck-lower` | tools/lab/profiles/deck-lower.set: High with Environment 2, Fog 0, Shadow 2, SSAO 0 |
| locations | `giza-sphinx` (desert) and `alexandria-port` (Alexandria harbour market) |

Discovery Tour's Alexandria has a few dozen people at the port, not a story-mode crowd, so its
CPU load is a lower bound for the city.

Method: `quiver lab set` applies each setting live. After it settles for 6 s, 12 s of Pharos
`perf:` lines (2 s windows) are averaged. Over the same 12 s, GPU busy %, clock and power are
sampled from amdgpu's sysfs, and CPU utilisation from /proc/stat. The pacing traces are 1200
presents while `quiver lab mouse` turns the camera, analysed with `tools/fg-pacing.py --hz=<panel>`.

**Two bugs, found and fixed on the Deck.**

1. **Stalls (r1, r2).** With FSR FG on, the game froze for 0.4-1.4 s every 5-10 s, and the
   frozen times were exact multiples of 20 ms.
   - Cause: the present thread raises the context gate, then needs the context lock. The FSR FG
     evaluation holds that lock and wasn't exempt from the gate, so each of its roughly 70
     context calls waited out the gate's 20 ms deadline. The `fsr-fg: slow evaluation` line
     showed 960 ms in optical flow and 400 ms in interpolation.
   - Fix: the evaluation is exempt from the gate while it holds the lock, as the upscaler already
     is.
   - After the fix (r3-r8): 0 slow evaluations, and worst frames of 44-100 ms, except at setting
     changes.
2. **Optical flow's msad4 path.** Under DXVK it is emulated, and AMD's own Vulkan build doesn't
   use it.
   - With `PHAROS_FSR_MSAD4=0` (r4 against r3, Giza, Quality, same clocks), optical flow took
     2.83-3.01 ms instead of 3.41-3.43 ms.
   - The plain SAD loop is now the default on every vendor; `PHAROS_FSR_MSAD4=1` brings msad4
     back.

**GPU costs on the Deck** (timestamps, 1280x800 output, GPU at 1.0-1.3 GHz under the 15 W cap):

| pass | Quality (854x534) | Balanced | Performance (640x400) |
| --- | --- | --- | --- |
| FSR 3.1 upscale | 2.9-3.6 ms | 2.8-3.0 ms | 2.5-2.8 ms |
| FG prepare | 0.18-0.20 ms | 0.14 ms | 0.10 ms |
| optical flow (plain SAD) | 2.8-3.3 ms | 2.84 ms | 2.95-3.4 ms |
| interpolation | 2.6-2.9 ms | 2.4 ms | 2.2-2.5 ms |
| **FG per generated frame** | **5.7-6.4 ms** | 5.4 ms | 5.2-5.8 ms |

These costs barely depend on the render scale, because FG runs at the 1280x800 output size.

**Base and output rates.** FG on unless noted; "45/90" means `fps_limit=45`, `fg.target_hz=90`.

| run | graphics | location | setting | base fps (worst frame) | presents/s | GPU | CPU |
| --- | --- | --- | --- | --- | --- | --- | --- |
| r1 | High | Giza | Quality, FG off, cap 45 | **45.0** (41 ms) | 45 | 98 %, 1.0 GHz, 14.7 W | – |
| r3 | High | Giza | Quality 45/90 | 38.9-39.4 (54-83 ms) | 78.5-78.9 | 98-100 %, 1.23-1.27 GHz, 15 W | – |
| r3 | High | Giza | Balanced 45/90 | 39.0-41.9 | 78-84 | 99-100 % | – |
| r3 | High | Giza | Performance 45/90 | 42.1-44.0 (52-81 ms) | 85-88 | 97-99 % | – |
| r4 | High | Giza | Quality 45/90, plain SAD | 37.6-39.6 | 75-79 | 95-99 % | 70-73 % |
| r4 | High | Giza | Performance 45/90, plain SAD | 41.5-43.5 | 83-87 | 98-99 % | 75-79 % |
| r3 | High | Alexandria | Quality, FG off, cap 45 | 44.2 (66 ms) | 44 | 98 %, 0.97 GHz | – |
| r3 | High | Alexandria | Quality, FG off, uncapped | 46.3 | 46 | 95 % | – |
| r3 | High | Alexandria | Performance, FG off, uncapped | 49.4-49.8 | 50 | 97-99 %, 1.0 GHz | **92 %** |
| r3 | High | Alexandria | Quality 45/90 | 38.2 (93 ms) | 76.5 | 99 % | – |
| r3 | High | Alexandria | Performance 45/90 | 42.6 (92 ms) | 85.3 | 100 % | – |
| r3 | High | Alexandria | Performance 40/80 | 37.3 | 74.6 | 99 %, 1.05 GHz | 83 % |
| r3 | High | Alexandria | Quality 36/72 | 35.2 | 69.6 | 99 % | 80 % |
| r7 | High, 80 Hz panel | Giza | Quality, cap 45 (40 intended), target 80 [1] | 38.3-40.2 | 77-80 | 97 %, 1.2-1.3 GHz, 15.3-15.8 W | 71-73 % |
| r7 | High, 80 Hz panel | Alexandria | Quality, cap 45 (40 intended), target 80 [1] | 40.3 (101 ms) | 80.5 | 100 % | 75 % |
| r5 | deck-lower | Giza | Quality, FG off, uncapped | **53.1** (47 ms) | 53 | 99 %, 1.25 GHz | 81 % |
| r5 | deck-lower | Alexandria | Quality, FG off, uncapped | **55.2** (46 ms) | 55 | 100 % | 88 % |
| r5 | deck-lower | Giza | Quality 45/90 | 38.2-40.8 | 76-82 | 93-98 % | 71-73 % |
| r5 | deck-lower | Alexandria | Quality 45/90 | 38.3-40.0 | 77-80 | 100 % | 81-82 % |
| r5 | deck-lower | Alexandria | Quality 40/80 (90 Hz panel) | 38.7-39.4 | 77-78 | 98-99 % | 81-82 % |
| r5 | deck-lower | Alexandria | Performance 45/90 | 42.0 | 84.2 | 94 %, 1.1 GHz | 86 % |
| r5 | deck-lower | Giza | Quality 36/72 | 36.0 (61 ms) | 72.0 | 96 %, 1.07 GHz | 67 % |
| r5 | deck-lower | Alexandria | Quality 36/72 | 34.1-35.9 | 69-72 | 99 %, 1.0 GHz | 77-78 % |
| r8 | deck-lower, 72 Hz panel | Giza | Quality 36/72 | 35.6 (90 ms) | 71.2 | 95 %, 1.02 GHz, 14.4 W | 62 % |
| r8 | deck-lower, 72 Hz panel | Alexandria | Quality 36/72 | 35.4 (70 ms) | 71.6 | 96 %, 1.02 GHz | 75 % |

[1] Launched with `reflex.fps_limit=40`, but the `deck` graphics profile's
`pharos:[reflex]fps_limit=45` won. tools/lab/launch can only re-apply overrides from a local
profile file, so the cap was 45 with `target_hz=80`. The 36/72 rows of r8 were set live
(`quiver lab set`) after the same happened.

**Pacing** (fg-pacing.py at the panel's rate; `pace=smooth` unless noted):

| run | setup | present interval p50 (p10-p90) | G->R / R->G p50 | shift ratio p50 | fifo model: frames never shown |
| --- | --- | --- | --- | --- | --- |
| r7 | Giza, High Quality, base 42, 80 Hz | 11.1 (8.1-16.1) ms | 9.3 / 14.5 ms | 0.499 | 4.7 % |
| r7 | same, `pace=content` | 11.3 (8.2-16.9) ms | 11.5 / 11.0 ms | 0.499 | 4.7 %; position residual 3.05 px against 1.88 with smooth |
| r8 | Giza, deck-lower Quality 36/72, 72 Hz | **13.8 (12.0-16.0) ms** | 13.8 / 13.3 ms | 0.499 | **2.5 %** (0.8 % repeats) |
| r8 | Alexandria, same | 13.6 (11.2-17.0) ms | 13.3 / 14.4 ms | 0.498 | 2.7 %, with 10.6 % repeats: game frames arrive unevenly while turning (sd 6.3 ms) |

The generated frame is always at the midpoint (shift ratio 0.50). Only an uneven base makes the
output uneven. `pace=content` was worse on the Deck, so `pace=smooth` stays.

**Findings:**

- **A 45 fps base with FG 2x doesn't hold at 15 W, on any setting tried.**
  - With FG on, the base settles at 38-42 fps whatever the render scale or graphics level:
    Quality 38-40, Performance 42-44, deck-lower 38-41.
  - FG plus FSR cost 8.5-10 ms of GPU time per real frame at the clocks the shared 15 W allows
    (1.0-1.3 GHz).
  - Lowering the game's own GPU work moves the base only a little: deck-lower runs at 53-55 fps
    without FG, but still only 38-41 with it.
- **The game wait and the 45-50 ms present delay are GPU-bound queueing, not the stall bug.**
  - The fix removed the stalls, but while the base can't reach its cap, the game waits for the
    present thread 50-70 times per 2 s. Then the generated frame is presented about 40 ms and
    the real one about 47 ms after the game's Present.
  - With a reachable cap (36) the waits drop to 8-14 per 2 s and the delays to +28-31 / +41-43 ms.
  - That remaining delay is the price of interpolation at this frame time: the GPU needs most of
    a 28 ms frame to finish frame N, then FG, then half a frame of pacing.
- **CPU:** in Alexandria the CPU is 75-92 % busy at 3.15 GHz, with ACOrigins.exe at about 700 %.
  The engine's job threads spin, so this overstates the real work. But the CPU's draw is what
  leaves the GPU 1.0-1.2 GHz of the 15 W.
  - Without FG, Alexandria and Giza run within 2-4 fps of each other: the city isn't
    CPU-limited at these frame rates in Discovery Tour.
  - A story-mode crowd would add CPU load (not measured: no story fixture on the Deck, and the
    user's saves were not copied).
  - Untested: on the user's device, the Performance overlay's manual GPU clock or a lower CPU
    clock would move power from the CPU to the GPU. The lab doesn't change the Deck's power
    settings.

**Recommendation** (the presets in dist/options/pharos.toml):

1. **`steam-deck-45` (the default for the Deck):**
   - FSR 3.1 Quality, frame generation off, `fps_limit=45` on the 90 Hz panel, High.
   - Holds 45.0 at Giza (worst frame 41 ms) and 44.2 in Alexandria (r3).
   - With deck-lower graphics it has 8-10 fps of headroom (53-55 uncapped, r5).
   - It has the lowest latency of these options.
2. **`steam-deck-fg-72` (smoothness over latency):**
   - FSR 3.1 Quality plus FSR FG 2x on a 36 fps base: 72 presents per second.
   - Set the panel to 72 Hz and the deck-lower graphics (High with Shadow, SSAO, Fog and
     Environment one step down).
   - Giza is steady: present interval p50 13.8 ms, fifo model 2.5 % frames never shown (r8).
   - Alexandria holds a 35.4-35.9 base, with uneven arrivals while turning.
   - The real frame shows about 43 ms after the game's Present.
3. **Not recommended at 15 W:**
   - 45/90 with FG: 38-44 fps base, 76-88 presents per second, never steady.
   - 40/80 with FG: 37-40 fps base, not steady either.

### Deck lab recipe

For when the Deck is a paired lab machine (`quiver --machine deck lab ...`). Run it only when
the person isn't playing there.

1. **Before every launch**, check that nothing is playing:
   - `quiver --machine deck playing`, plus the usual checks;
   - `quiver --machine deck lab host` (limits, GPU).
2. **Package:**
   - `scripts/package` here (mingw cross-build), then upload with `--mod build/mod`.
   - The same d3d11.dll runs on the Deck: no NVIDIA-only DLL is loaded there, and the nvngx DLLs
     stay unused.
3. **Instance:**
   - `quiver --machine deck lab create` (or reuse) an `origins` instance with
     `display=1280x800@90`, `clock=real` and the game's High preset.
   - Copy tools/lab/profiles/deck.set (High) and deck-lower.set into the Deck's
     `~/Games/quiver-lab/profiles/3539/`, and tools/locations.txt into
     `~/Games/quiver-lab/fixtures/3539/`. tools/lab/setup does this only on the local machine.
   - Set `quiver --machine deck lab edit origins dll.d3d11=n,b file.pharos=install:pharos.ini
     file.aco=... graphics=deck` and the rest as in tools/lab/setup.
   - The profiles set `pharos:[reflex]fps_limit=45`, and this wins over a launch override,
     because tools/lab/launch re-applies overrides only from a local profile file. Set any other
     cap live, with `quiver --machine deck lab set origins 'pharos:[reflex]fps_limit=36' --wait`.
4. **Launch the preset** with the defaults otherwise:

   ```sh
   QUIVER_MACHINE=deck QUIVER_SOURCE=agent:pharos-fsr tools/lab/launch --clock real --dt giza-sphinx \
     upscaler.quality=quality fg.count=2 fg.target_hz=90 reflex.fps_limit=45
   ```

   Then, for each location: `quiver --machine deck lab teleport origins <loc>`. Locations:
   - `giza-sphinx` (desert);
   - `alexandria-port` and `memphis-temple` (cities; Discovery Tour's crowds are light);
   - `siwa` (tools/locations.txt).

5. **Read in `quiver --machine deck lab logs origins`, pharos.log:**
   - **Backends:**
     - `upscaler: backend=auto -> fsr (not an NVIDIA adapter)`;
     - `fg12: Frame Generation backend FSR 3.1 frame interpolation (auto: the adapter isn't NVIDIA's, vendor 1002): shaders ready after X s`.
   - **Shaders:** `fsr: shaders ready: 9 precompiled, 0 compiled at runtime, 0 failed` (upscaler)
     and `26 precompiled, ...` (FG). A `no precompiled shader for ...` line means a variant is
     missing from the build's table (then the Deck's Proton compiler is used for it); send the log.
   - **Base rate:** `perf: 45.0 fps (22.2 ms avg, X ms worst) | upscale gpu X ms [fsr] render 854x534 -> 1280x800`.
     The fps column is the base rate, and the worst frame shows the CPU stalls.
   - **Output rate:** `perf: fg real 45.0 fps + generated 45.0 fps = 90.0 presents/s (fail 0, resets N, cpu waits N) ... [fsr]`.
     The target is 90.0 with `fail 0`. A rising `cpu waits` count means the GPU didn't finish
     the generated frame in time.
   - **FG GPU cost:** `perf: fsr-fg gpu X ms per generated frame = prepare A + optical flow B + interpolation C`.
     These are the Deck's GPU costs to record.
   - **Present thread:** `perf: fg12 present thread: game waited for it N times ...; generated presented +X ms, real +Y ms; generated frames dropped N`.
     Y-X should be about half the base interval. Many waits (50-70 per 2 s) mean the base can't
     reach its cap: the GPU is the limit.
   - **Stalls:** `fsr-fg: slow evaluation` and `fg12: slow present job` lines (a diagnostic, over
     50 and 200 ms) name the step that held a frame. After the gate fix there should be none.
   - `fg12: auto cap ...` lines (every few seconds) show the limiter's sleep per frame. On the
     Deck this is the CPU headroom: near 0 ms means the base rate is CPU-bound.
6. **Pacing trace** at each location, while turning the camera:
   - Start `quiver --machine deck lab mouse origins 6000 0 --steps 1500` in the background, then
     touch `fgtrace-start` in the run folder.
   - Wait for `fg12: trace written`, fetch `fgtrace/`, and run
     `tools/fg-pacing.py <dir> --hz=<panel Hz>`.
   - Record the present-interval p10/p50/p90, the shift ratio and the display models at the panel rate.
7. **Frame-time overlay:**
   - MangoHud (`env.MANGOHUD=1`; SteamOS's performance overlay level 3-4 on the device) shows
     gamescope's view of the presents.
   - Compare its frame time with the present cadence (13.9 ms at 72 Hz). A sawtooth between 0 and twice that
     means the present thread and vblank are out of phase.
   - Then try `[fg] pace=content`, which is live.
8. **Record:**
   - base fps and worst frame per location;
   - FSR upscale ms and FG ms (prepare, optical flow, interpolation);
   - presents/s and the pacing numbers;
   - APU power and clocks: the overlay, or amdgpu's sysfs (`gpu_busy_percent`, `hwmon/*/freq1_input`,
     `power1_average`, `power1_cap`), read-only;
   - whether the cities hold 45.

   Add them to the Verification section with the run numbers.

### Deck test checklist (by hand on the device)

Settings (Quiver options page "Upscaling" and "Frame generation", or the `steam-deck-45` /
`steam-deck-fg-72` presets):

1. Upscaling: `backend = auto`, `quality = quality` (then `balanced` and `performance`),
   `fsr_sharpness = 0.5`.
2. Frame generation: either off with `[reflex] fps_limit = 45` (`steam-deck-45`), or `mode = d3d12`
   (On), `backend = auto`, `count = 2`, `target_hz = 72`, `[reflex] fps_limit = 36`
   (`steam-deck-fg-72`).
3. SteamOS: frame limit off, refresh rate 90 Hz (or 72 Hz with FG), tearing off. In the game:
   1280x800, VSync off, frame-rate cap unlimited, and the render scale is set by Pharos (leave it).
   With FG, one step below High on Shadows, Ambient Occlusion, Fog and Environment.

What to look at:

- **Frame rate:**
  - The base rate (`perf: N fps`) and the presents per second (`perf: fg real ... presents/s`).
  - The frame time with F9 (FG on/off) and F10 (FSR / game TAA).
  - The SteamOS overlay's frame time should be a flat line at the panel interval with FG on (13.9 ms at 72 Hz).
- **Stills:** edges and thin geometry (ropes, palm fronds, scaffolding) should be steady when the
  camera stops, and text on signs sharp at Quality.
- **Motion:**
  - Pan past palm trees against the sky and run past NPCs.
  - Look for ghosting trails behind moving NPCs, smearing on the horse's legs, and particles
    (fire, dust) leaving trails.
  - With FG, look for doubled edges on fast pans and broken HUD-adjacent edges. The HUD itself
    is never interpolated (HUD-less input).
- **Latency:** FG adds latency: on the Deck at 36/72 the real frame shows about 43 ms after the game's Present (r8), and Reflex is unavailable on
  AMD. Compare aiming and camera feel with FG off.

Reading pharos.log (in the game folder): the lines listed in step 5 of the recipe, plus these:

- `fsr: FidelityFX FSR 3.1.4 upscaler on D3D11, vendor 1002; loading its shaders (fp16=1: device min16 yes)`;
- `fsr-fg: FidelityFX frame interpolation 1.1.3 + optical flow 1.1.2 on D3D11, vendor 1002; loading their shaders (fp16=1)`;
- `fsr: shader compiler: none at runtime, shaders precompiled at build time (82 variants, ...)`;
- `fsr-fg: contexts 1280x800 format 28 ...` and `fsr-fg: first generated frame: 1280x800 from render 854x534, hudless=1 ...`;
- `reflex: presenting adapter vendor=1002 is not NVIDIA: Reflex off ...` and
  `fg: presenting adapter vendor=1002 is not NVIDIA: Frame Generation uses FSR 3.1 ([fg] backend)`.
  Both are expected on the Deck.

## Bifrost (Valhalla, D3D12)

Bifrost, the AC Valhalla port (`ubisoft:13504`, D3D12 under vkd3d-proton), has the same two
backends. FSR replaces DLSS at the same points and takes the same inputs. Code:
`src/ports/bifrost_fsr.cpp` (the FidelityFX API), `bifrost_backend.cpp` (adapter, backend
choice, quality ratios), `bifrost_sr.cpp` and `bifrost_present.cpp`.

### Shader route: AMD's signed FidelityFX DLL

Bifrost does not compile FSR itself. It loads **`amd_fidelityfx_dx12.dll`** from the FidelityFX
SDK v1.1.4 tag (`PrebuiltSignedDLL/`, MIT; sha256 `12a50812…f93a6`, checked by
`scripts/fetch-deps`). That DLL is the SDK's own DX12 backend, with AMD's DXC-compiled DXIL
permutations built in. It exports the C entry points `ffxCreateContext`, `ffxConfigure`,
`ffxQuery`, `ffxDispatch` and `ffxDestroyContext`. Bifrost loads it with `LoadLibraryExW`
from its own folder and calls those entry points from mingw code through the SDK's
`ffx-api/include` headers. The SDK's docs/getting-started/ffx-api.md asks for exactly this
("An application using the FidelityFX API must use one of the provided signed DLLs. This can be
loaded at runtime with LoadLibrary and GetProcAddress").

Established statically:
- The DLL's imports are KERNEL32, USER32, MSVCP140, VCRUNTIME140(_1), the api-ms-win-crt
  DLLs, WINMM and dxgi. Proton provides all of them.
- It loads D3D12.dll and `amdxc64.dll` dynamically.

It works live (r83 onwards): `FSR: ...\amd_fidelityfx_dx12.dll loaded (FidelityFX API, DX12
backend)`, then upscaler provider 3.1.4 and frame generation provider 1.1.3.

`scripts/fetch-deps` sparse-clones only `LICENSE.txt`, `ffx-api/include/` and the DLL into
`third_party/FidelityFX-SDK-1.1.4-dx12`. The DLL is not in the repo. `scripts/package-port`
copies it and `LICENSE-FidelityFX.txt` into the mod.

Rejected alternatives:
- **Compiling `ffx_dx12.cpp` with mingw, plus permutations from Linux DXC.** This would mean
  rebuilding FidelityFX_SC's permutation and reflection headers for about 35 passes.
- **Compiling at runtime with dxcompiler.** Proton doesn't ship dxcompiler.dll.
- **Pharos's route (FSR's HLSL to DXBC with Microsoft's d3dcompiler_47, precompiled at build
  time, above).** On D3D12 it needs an own backend instead of the SDK's, and Pharos needed source
  patches to get it working.

### Frame generation without the FidelityFX swapchain

Bifrost keeps its own swapchain and pacer (docs/PORTS.md, Bifrost pacing), so FSR frame
generation runs in the provider's no-swapchain mode:
1. Configure with `FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY`, a null `swapChain`
   and the HUD-less color.
2. Each frame, `DispatchPrepare` gets depth, motion vectors, jitter and the camera.
3. `DispatchFrameGeneration` follows, with:
   - `presentColor` (the finished backbuffer copy);
   - `outputs[0]` (the generated frame);
   - one generated frame and an SRGB transfer;
   - a frame ID that increases by 1 per real frame.

Both dispatches record onto Bifrost's own command list on the presenting queue, where DLSS-G is
evaluated. This was verified in `ffx-api/src/ffx_provider_framegeneration.cpp`: the provider
runs optical flow and interpolation directly on the given list. The pacer then shows the
generated frame and the real one exactly as it does for DLSS-G, and its 5 s report names the
backend (`FSR FG 0.61 ms`).

FSR FG accepts the SDR formats RGBA8 and BGRA8 (and their sRGB variants) and RGB10A2. On any
other format it logs one line and presents plain frames.

### Options

These are in dist/bifrost.ini and on Quiver's Upscaling and Frame Generation pages
(dist/options/). All are live (the options poll runs once a second; verified
in r83–r86).

| key | values | notes |
| --- | --- | --- |
| `[upscaler] backend` | `auto` (default), `dlss`, `fsr` | `auto`: DLSS on an NVIDIA adapter whose NGX initialises, else FSR. `dlss` on another vendor keeps the game's TAA. `enabled=0` still turns SR off. |
| `[upscaler] quality` | `custom` (default), `native`, `quality`, `balanced`, `performance`, `ultra_performance` | Sets the render scale through Bifrost's live PixelDensity path, at the backend's ratio: FSR 1/1.5, 1/1.7, 1/2, 1/3; DLSS 0.667, 0.58, 0.5, 0.333. `custom` uses `render_scale`. |
| `[upscaler] fsr_sharpness` | 0–1, default 0.5 | FSR's RCAS. 0 turns it off. |
| `[fg] backend` | `auto` (default), `dlss`, `fsr` | `auto`: DLSS-G on NVIDIA with D3D12 NGX FG, else FSR 3.1. FSR is 2x only (the multiplier is capped at 2). `dlss` on another vendor presents plain frames. |

There are no Deck presets, because Valhalla has not been measured on the Deck. The Deck could
not be reached from framework during this work (`quiver --machine deck playing`: "deck can't be
reached").

### Fallbacks without NVIDIA (one log line each)

Bifrost reads the presenting adapter's vendor through DXGI (`GetAdapterLuid`, then
`EnumAdapterByLuid`). It uses no NVAPI or Reflex, so NGX is its only NVIDIA dependency. Lines
observed in r85 (simulated AMD, below):

| situation | line |
| --- | --- |
| another vendor | `presenting adapter vendor=1002 is not NVIDIA: NGX is not loaded (DLSS and DLSS Frame Generation off; [upscaler] and [fg] backend=auto use FSR 3.1); Bifrost uses no NVAPI or Reflex` (no `ngx:` line follows) |
| upscaler auto | `upscaler: backend=auto -> fsr (not an NVIDIA adapter)` |
| upscaler dlss | `upscaler: backend=dlss -> none (DLSS needs an NVIDIA GPU; the game's TAA)` |
| FG auto | `frame generation: backend=auto -> fsr (not an NVIDIA adapter)` |
| FG dlss | `frame generation: backend=dlss -> none (DLSS Frame Generation needs an NVIDIA GPU; frames present normally)` |
| NGX failing on NVIDIA (static only) | `no upscale output (NGX unavailable); backend=auto falls back to FSR` and `DLSS Frame Generation unavailable (no D3D12 NGX)`; `auto` then picks FSR for both |

### Valhalla's own FSR is FSR 1 (static)

Valhalla ships its own AMD FidelityFX Super Resolution. It is **FSR 1** (spatial), not a
temporal FSR 2 or 3. This was established statically from the install files only (no memory
dump):
- The install has no FidelityFX DLLs. Its only AMD DLL is `amd_ags_x64.dll`.
- ACValhalla.exe contains `FsrIntermediateTexture` and the wide string `FSRQuality`.
- The game's shader bank (`shaders.tsv`, extracted by the packager) has only `CS/fsr.hlsl`
  `CS_FsrEasu` (FsrEasu, FsrEasuHalfSupported, …Budget) and `CS_FsrRcas` (FsrRcas, FsrRcasHdr,
  FsrRcasHalfSupported…). These are FSR 1's EASU upscale and RCAS sharpen.
- ACValhalla.ini `[Graphics]` has `FSRQuality=0`, beside `PixelDensity` and `AdaptiveQuality`.

So there is no temporal integration to drive or upgrade, and the plan above is unchanged.

How the game's FSR 1 interacts with Bifrost (reasoned from the code, not tested):
- Bifrost's SR replaces the scene input of the UI composite with its own display-size image.
  While Bifrost's SR runs, the game's FSR 1 output is never shown and its GPU cost is wasted.
  Keep `FSRQuality=0` (the lab instance's value) when Bifrost's upscaler is on.
- With `[upscaler] enabled=0`, the game's FSR 1 works as it does without the mod.

### FSR 4 under vkd3d-proton (static, not built for)

The signed 3.1.4 DLL can upgrade itself to FSR 4 through `amdxc64.dll`
(`AmdExtD3DCreateInterface`, `UpdateFfxApiProvider`). Both come from the system on Windows.
Under Proton:
- GE-Proton11-12 ships its own `amdxc64.dll`. It implements that interface and loads
  `amdxcffx64.dll`. Its strings include "FSR4 FP8 supported!", "FSR4 FP16 emulation is not
  recommended, please use FSR 4.1.1" and "FSR4_UPGRADE".
- GE-Proton's protonfixes (`upscalers.py`) download `amdxcffx64.dll` and set `FSR4_UPGRADE=1`
  when `PROTON_FSR4_UPGRADE` is set.

So FSR 4 looks reachable for Bifrost on RDNA4 under GE-Proton with `PROTON_FSR4_UPGRADE=1`. The
SDK headers also have a version-override descriptor (`ffxOverrideVersion`). Bifrost does
nothing for FSR 4, and the route is unverified: no RDNA4 GPU was available. On NVIDIA and on
the Deck (RDNA2), the 3.1.4 providers run.

### Verification (lab, 2026-12-12)

The `bifrost` instance ran on an RTX 5070 Laptop GPU with GE-Proton11-12 and vkd3d-proton:
- **Display:** the instance display and the game's FullscreenHeight were 1280x800@60 for these
  runs, then restored to 1280x720@60.
- **Clock:** real clock. The game's own 30 fps cap gives 60 presents/s with FG.
- **Scene:** the Ravensthorpe longhouse interior, from Continue (the `ravensthorpe-stereo-baseline`
  fixture from r84 on).
- **Contention:** two other agents' lab games (Odyssey and Syndicate) shared the GPU the whole
  time (`quiver lab host`: GPU 77–99%, 7.7 of 8.1 GB VRAM). **All timings are rough.**

| run | setup | result |
| --- | --- | --- |
| r82 | defaults, title only | Adapter `vendor=10de`; NGX SR=1 FG=1; `auto -> dlss` for both (DLSS path unchanged). |
| r83 | `backend=fsr` for both, `quality=quality` | DLL loaded. Contexts took 474 ms (upscaler) and 518 ms (FG) to create the first time, from cold vkd3d pipelines on the game thread; later recreations took 11–73 ms. In world: `FG presents 60.0/s (30.0 real), interval 16.67 ms sd 1.00 ... FSR FG 0.63 ms; late 0, dropped 0`; `SR gpu 0.30–0.33 ms [fsr 3.1.4]` at 854x534 -> 1280x800. Live stills of every mode, TAA and DLSS (below). |
| r84 | same, Ravensthorpe fixture | Live `fsr_sharpness` 0 → 1 → 0.5: the still sharpness metric went 11.85 → 13.22 → 12.32. Live `[fg] backend` fsr → dlss → fsr: `native FG create ... Success`, then `FSR frame generation 1.1.3 context ... created in 34 ms`; 60.0/s throughout. FSR FG pacing trace below. |
| r85 | defaults, **simulated AMD**: `PROTON_ENABLE_NVAPI=0 DXVK_ENABLE_NVAPI=0 DXVK_CONFIG="dxgi.customVendorId = 1002; dxgi.customDeviceId = 163f; dxgi.hideNvidiaGpu = True"` | `vendor=1002`; no `ngx:` line; both `auto -> fsr (not an NVIDIA adapter)`; `FG presents 60.0/s (30.0 real)`, sd 0.9–1.0 ms, `FSR FG 0.77 ms`. Live `quality=performance` gave render 640x400. `fg.backend=dlss` and `upscaler.backend=dlss` gave the fallback lines above. |
| r86 | defaults (env restored) | **DLSS/DLSS-G regression:** `auto -> dlss` for both; `SR gpu 0.88–1.0 ms [dlss]`; `FG presents 60.0/s (30.0 real)` with DLSS-G, 0 dropped; DLSS-G pacing trace below. Live `upscaler.backend` dlss → fsr (`FSR upscaler 3.1.4 context ... created in 73 ms`) → auto (back to `dlss`). |

The spoofed vendor also changed the game's ini. Valhalla saw a new adapter at startup and
rewrote ACValhalla.ini: it updated AdapterVendorID/AdapterDeviceID and reset `PixelDensity`
to 1.00000. So r85 started at 1280x800 native until `quality` was set. The game's ini was
restored afterwards.

**Stills** (r83, same camera, 1280x800, `quiver lab shot --settle 4 --metrics`; sharpness is the
tool's Laplacian metric):

| mode | render scale (size) | sharpness |
| --- | --- | --- |
| game TAA, native (`enabled=0`) | 1.0 | 14.23 |
| game TAA | 0.667 (854x534) | 11.86 |
| FSR native (AA only) | 1.0 | 16.21 |
| FSR Quality | 0.667 (854x534) | 14.06 |
| FSR Balanced | 0.588 (752x470) | 13.70 |
| FSR Performance | 0.5 (640x400) | 13.03 |
| FSR Ultra Performance | 0.333 | 12.29 |
| DLSS native (DLAA) | 1.0 | 14.09 |
| DLSS Quality | 0.667 (854x534) | 13.41 |

- FSR Quality is sharper than the game's TAA at the same render size, and slightly sharper
  than DLSS Quality. Part of that is RCAS at 0.5.
- Back-to-back FSR and DLSS Quality frames at one camera matched in content and exposure (means
  20.0 and 20.6).
- No FSR artefacts were visible in the stills. Motion quality (ghosting, disocclusion) was not
  judged, because the camera was still.

**Pacing** (`touch <run>/fgtrace-start`, `tools/fg-pacing.py`, 1,200 presents):

| | FSR FG (r84) | DLSS-G (r86) |
| --- | --- | --- |
| presents/s over the trace | 46.0 (one 5 s stall, below) | 58.7 |
| G→R interval p50 / p99 | 16.72 / 25.18 ms | 17.00 / 19.11 ms |
| R→G interval p50 / p99 | 16.38 / 79.8 ms | 16.61 / 26.3 ms |
| ordering violations | 0 | 0 |

The FSR trace began about 10 s after the save loaded, while the game was still streaming (4.8
real fps in that 5 s window). One real present waited 5.0 s on the GPU during that window. The
stall is not attributed to FSR: no context was being created, and the GPU was contended. Outside
that window the 5 s reports read `60.0/s (30.0 real), interval 16.66 ms sd 0.75–1.04`. DLSS-G
read `16.66–16.70 ms sd 0.78–2.46` in the same scene.

**GPU time** (rough, contended; SR timestamps around the evaluation, mean over 5 s):
- **FSR upscaler**, 854x534 → 1280x800: 0.30–0.55 ms. Higher readings: one of 0.82 ms, and
  1.4–2.2 ms while another agent's load peaked in r86.
- **DLSS**, same sizes: 0.55–1.0 ms, and 3.4 ms at that peak.
- **FG copy plus first evaluation** (the pacer's CPU-side stamps): FSR FG 0.6–0.8 ms, DLSS-G
  1.1–1.7 ms. DLSS-G read 3.6–5.5 ms in r86 under the heavier load.

None of this was measured exclusively under `quiver lab gpu`, because two other agents' games
held the GPU.

### Unverified

- Any real AMD or Intel GPU, and the Steam Deck. The AMD path was simulated with a DXVK vendor
  spoof on NVIDIA, so the FSR shaders ran on NVIDIA hardware.
- FSR 4 (above).
- Motion quality of FSR SR and FG (ghosting, HUD handling in motion).
- FSR FG on HDR output. It is refused by design (SDR formats only).
- FSR with stereo, and on the legacy `present_thread=0` path. Both exist in code but were not
  run.
- The hitch the first time FSR is chosen in a session: the 0.5 s context creation runs
  synchronously on the game thread.
- The NGX-failure fallback on NVIDIA (static only).

## Aegis (Assassin's Creed Odyssey)

Aegis, the Odyssey port, builds the same D3D11 renderer, so it gets both FSR backends, the
fallbacks and the selection logic described above unchanged. Only its configuration and options
are its own. The defaults are the same as Pharos v33: `[upscaler] backend=auto`, `quality=custom`,
`fsr_sharpness=0.5`, `fsr_fp16=auto`, `[fg] backend=auto` and `[reflex] fps_limit=0`
(dist/aegis.ini). They appear on Quiver's Upscaling and Frame Generation pages (dist/options/).
Backend, quality, sharpness and frame cap apply live. `fsr_fp16` and `[fg] backend` apply at the
next start. `render_scale` shows only with quality Custom. The shared labels are in
dist/options/catalogue.toml.

### Odyssey specifics (static, then live where noted)

- **SR hooks.** Odyssey's TAA replacement is the shared renderer's hook, with Odyssey's slots and
  constant-buffer ranges (docs/PORTS.md). FSR is fed at the same point and with the same inputs as
  DLSS: colour, depth, motion, jitter, camera near plane and fov. Odyssey's far plane reads about
  39946 in-world, effectively infinite, so the FSR contexts' `DEPTH_INVERTED | DEPTH_INFINITE`
  flags apply as they do for Origins (live: no artefacts in r34's stills). `src/ports/aegis_sr.cpp`
  is not part of the main build. It is a probe (an offscreen NGX reset-frame capture behind
  `QUIVER_LAB` and `AEGIS_SR_CAPTURE=1`), so it has nothing to port.
- **A render larger than the output.** A windowed portrait Odyssey can render larger than the
  window on one axis (docs/PORTS.md, dev.38). DLSS has handled this with an intermediate
  "mid" texture box-filtered down to the output. FSR now does the same: it writes the mid texture
  through a UAV at max(render, output), then the same blit filters it down (`src/dlss/upscaler.cpp`,
  `evaluate_fsr`). Live in r34 with render scale 1.25 at 1280x800:
  `upscaler output 1600x1000, box-filtered to 1280x800`, a clean image, 0.69 ms GPU.
- **Render scale while running.** Aegis dev.47's live PixelDensity apply follows FSR's ratios.
  Live in r32 (1280x720) and r34 (1280x800): quality Quality, Balanced, Performance, Native and Ultra
  Performance gave renders of 854x480, 752x424, 640x360, 1280x720 and 426x240 (r32), and 854x534,
  752x470, 640x400 and 1280x800 (r34). Each size arrived within about 0.15–0.3 s, with the texture
  LOD bias following.
- **Touch and phone modes.** While Aegis holds a virtual swapchain (core/vswap.h: portrait dialogue,
  map and menus on a phone), frame generation is off for either backend (`fg_d3d12.cpp`: no
  generation while `vswap_active()`). The FSR upscaler goes through the same path as DLSS,
  including the down path above. Only static: no phone stream was run with FSR.
- **Stereo.** Each eye has its own FSR context, as each has its own DLSS feature. Stereo frame
  generation stays DLSS-G only (`if (S.fsr) return false` in the stereo path). Not run live with FSR on Odyssey (Pharos's per-eye FSR is verified on Origins).
- **HDR.** FSR FG runs on SDR back buffers only. With Odyssey's scRGB HDR output it logs one line
  and presents normally, while DLSS-G keeps its HDR path (Aegis dev.6). Static only.

### Verification (lab, 2026-12-12)

Instance `aegis` (framework: RTX 5070 Laptop, GE-Proton, DXVK), story save at the Heir of
Memories cliff, in-game graphics as the instance has them. Display 1280x800@60 (and the game's
FullscreenHeight=800), 1280x720 in r32. The instance and the game's ini were restored afterwards.
The lab's virtual clock doesn't engage for Aegis (Aegis presents through its own hooks), so every
run is effectively real clock. With frame generation on, the auto cap gives 30 real + 30
generated at 60 Hz.

**All GPU numbers here are rough.** Agents porting Bifrost and Gaslight shared the GPU during these
runs, and in r33 the 8 GB GPU ran out of memory with three games loaded (Xid 109 for
ACOdyssey.exe: a hang, environmental, killed and relaunched as r34).

| run | setup | result |
| --- | --- | --- |
| r32 | 1280x720, `upscaler.backend=fsr quality=quality`, `fg.backend=fsr` | Shaders: FSR FG ready 1.9 s after start. First FSR evaluate 854x480 -> 1280x720. `fg real 30.0 fps + generated 30.0 fps = 60.0 presents/s (fail 0, resets 0, cpu waits 0) ... [fsr]`. **Live switching** with `quiver lab set`: quality through all five modes (sizes above), backend fsr -> dlss -> auto -> fsr (`upscaler: backend=dlss -> dlss (as set)`, `first DLSS evaluate ok`, back to FSR without a restart), `fsr_sharpness` 0 / 1 / 0.5, `enabled=0` (the game's TAA, LOD bias back to +0.00). |
| r33 | as r34 | GPU out of memory (see above); no data |
| r34 | 1280x800@60, as r32 | Stills below (FSR Quality / Balanced / Performance / native AA, DLSS Quality, the game's TAA at 0.667, an FSR FG generated frame), backend fsr -> dlss -> fsr live, render scale 1.25 through the down path. |
| r35 | shipped defaults (auto) on NVIDIA | **DLSS regression:** `upscaler: backend=auto -> dlss (NVIDIA adapter)`, `fg12: NVSDK_NGX_D3D12_Init -> Success`, `first DLSS evaluate ok (render 854x534 ...)`, `fg real 29.9 fps + generated 29.9 fps = 59.9 presents/s ... [d3d12]`; present trace below |
| r37 | FSR Quality + FSR FG | Present trace below. GPU numbers in the table. Run with `PHAROS_FSR_FG_DEBUG=2`, a new diagnostic that draws the SDK's reset and scene-change bands into generated frames (not otherwise used here). |

![Odyssey 1280x800: the game's TAA, FSR native AA / Quality / Balanced / Performance, DLSS Quality, an FSR FG generated frame (r34)](img/aegis-fsr-modes-r34.jpg)

**GPU cost** (D3D11 timestamp queries, the `perf:` lines every 2 s; medians; rough, see above):

| pass | RTX 5070 Laptop, shared | how |
| --- | --- | --- |
| FSR Quality 854x534 -> 1280x800 | 0.27 ms (r34, n=191; 0.24 ms in r37) | `upscale gpu X ms [fsr]` |
| FSR Balanced 752x470 / Performance 640x400 | 0.57 / 0.52 ms (n=5 / 4) | same; few samples, taken while switching |
| FSR native AA 1280x800 / render scale 1.25 (down path) | 0.83 / 0.69 ms (n=4 / 14) | same |
| FSR FG per generated frame | 0.59–0.78 ms (r32), 0.60–1.13 ms (r34), 0.64–1.02 ms (r37): prepare 0.026 + optical flow 0.36–0.51 + interpolation 0.26–0.49 | `perf: fsr-fg gpu ...` |
| for comparison: DLSS Quality / DLSS-G per generated frame | 1.24 ms (r35, n=140, min 0.80) / 2.1–2.5 ms | r35, same scene and size |

**Pacing** (`tools/fg-pacing.py <trace> --hz=60`, 20 s traces while the camera turns; the
trace starts when `<run>/fgtrace-start` appears):

| | FSR FG (r37) | DLSS-G (r35) |
| --- | --- | --- |
| presents/s, real | 60.1, 30.0 | 60.0, 30.0 |
| present interval G->R p50 (p1–p99) | 16.66 (16.57–17.05) ms | 16.67 (16.58–17.03) ms |
| present interval R->G p50 (p1–p99) | 16.40 (12.71–22.51) ms | 16.35 (12.26–22.55) ms |
| generated-frame shift ratio p50 (p10–p90) | 0.501 (0.490–0.519) | 0.502 (0.494–0.509) |
| fifo @60 Hz: repeated vblanks / frames never shown | 0.0 % / 1.2 % | 0.3 % / 1.0 % |

FSR places its frames at the midpoint as DLSS-G does. Its shift ratio has a wider tail (sd 0.218,
with values from -0.9 to 1.0 in 117 frames, against sd 0.008 for DLSS-G). A few frames came out
equal to the current real frame (ratio 1.0), which is what the SDK outputs on a reset or a detected
scene change. Not investigated further. An earlier trace (r34) read
1.000 everywhere: `[fg] show=real` was still set from the stills, and that mode puts the real frame
in the generated slot. Note for anyone tracing: `[fg] show=compare` shows black on the right with
FSR, because it reads DLSS-G's output-real texture. Use `compare_gen`.

### Not verified

- The simulated-AMD run (vendor 1002 with NVAPI off, as Pharos's r89) and stereo with FSR: not run.
  The lab had to stop while the person played on the Deck. `auto` resolves the backend in the same
  shared code as for Origins, where r89 verified it, but on Odyssey that is static only.
- A measured run on a real AMD GPU or Intel. The person played dev.50 with FSR on their Steam Deck on 2026-12-18
  and reported that Odyssey no longer boils with a still camera ("On the Deck" under the LUT fix). No lab run
  was made there.
- FSR FG motion quality beyond the pacing numbers: no artefact survey (fine edges, HUD, cuts).
- `[fg] backend` switching (restart only, by design), HDR with FSR FG (refused by design, not run),
  and phone streams and portrait with FSR.

### Steam Deck: no presets yet

Aegis has no `steam-deck-*` presets. Pharos's (`steam-deck-45`: FSR Quality, FG off, 45 fps;
`steam-deck-fg-72`: FSR Quality + FG 2x at 36/72) come from Origins measured on the Deck. Odyssey
is a heavier game and hasn't been measured there. The person has played it on the Deck (2026-12-18), but no
frame rates were recorded. A Deck test would need:

1. An `aegis` lab instance on the Deck, display 1280x800@90 with the
   real clock, the Deck graphics profile (High, as `deck` for Origins) and a story save in
   the open world (these runs used the Heir of Memories cliff).
2. Aegis built with `scripts/package-port odyssey` and launched with `upscaler.backend=fsr
   quality=quality`. Then two settings, as for Pharos: `fg.mode=off reflex.fps_limit=45` and
   `fg.backend=fsr fg.count=2 reflex.fps_limit=36 fg.target_hz=72`. For each, check the
   `perf:` lines (base rate held? `fsr-fg gpu`, `upscale gpu`) and take a present trace for
   tools/fg-pacing.py with `--hz=90` / 72.
3. Presets only for the settings that hold their rate over a few minutes, in
   dist/options/aegis.toml and aegis.ini together (the "Deck lab recipe" above applies,
   including its fixes).
