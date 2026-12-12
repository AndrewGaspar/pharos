# AMD FSR 3.1 upscaler and frame generation

Pharos's second upscaler and frame generation backend, for GPUs without DLSS: the Steam Deck (RDNA2, 1280x800,
SteamOS, Proton/DXVK) first, and any AMD or Intel GPU. It replaces the engine's TAA resolve
exactly where DLSS does (docs/ENGINE_NOTES.md, "TAA") and is fed the same inputs.

## Selection

`[upscaler] backend` (dist/pharos.ini, Quiver option `upscaler.backend`, applied live):

| value | what runs |
| --- | --- |
| `auto` (default) | DLSS on an NVIDIA adapter whose NGX initialises; FSR on any other adapter, or if NGX fails |
| `dlss` | DLSS only; another vendor keeps the game's TAA (NGX is never loaded there) |
| `fsr` | FSR on any vendor, NVIDIA included |
| `bilinear` | debugging: no temporal AA |

The choice is resolved per frame (`upscaler: backend=auto -> fsr (not an NVIDIA adapter)` in
pharos.log when it changes), so editing the key in a running game switches backends; FSR's
shaders compile in the background the first time FSR is chosen, and frames keep the game's TAA
until they are ready. The code default is `auto` for Origins; the Odyssey port (aegis.ini) keeps
`dlss` until FSR is verified there.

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
  the `gpu/` headers), embedded in d3d11.dll at build time (cmake/embed_fsr_hlsl.cmake) and
  compiled for `cs_5_0` at runtime with the process's `d3dcompiler_47` (the route Pharos's own
  kernels take, dlss/kernels.cpp), on a background thread, with the defines the SDK's shader build
  uses (`FFX_HLSL_SM=50`: half types are `min16float`). Resource names and registers come from the
  passes' `#define FSR3UPSCALER_BIND_*` lines and the declarations in
  `ffx_fsr3upscaler_callbacks_hlsl.h`, so binding doesn't depend on the compiler's reflection
  data. Only the permutations the host will ask for are compiled: passes 0-8 with
  low-resolution motion vectors, inverted depth, the Lanczos LUT on AMD (the SDK's choice for
  32-64-lane devices), FP16 where available (a pass that fails in FP16 is retried in FP32), and
  the sharpening variant of the accumulate pass. fxc refuses a few DXC-only spots in the SDK's
  HLSL; they are patched as the headers are served (see "Shader changes for fxc" below). Measured
  compile time: 0.8-0.9 s for the upscaler, 1.6-2.7 s for frame generation, off the game thread
  (r87, r89).

Alternatives considered:

- **FSR's Vulkan backend on DXVK's VkDevice** (as Pharos's Vulkan FG experiment did): FSR would
  record into a Vulkan command buffer that has to be ordered with DXVK's own submissions, which
  needs DXVK's interop lock and a flush of its CS thread every frame (a CPU sync mid-frame, costly
  on the Deck's 4-core CPU), the device features FSR's SPIR-V wants (fp16, subgroups) enabled on
  DXVK's device, and a prebuilt Vulkan backend DLL or SPIR-V tool chain.
- **Precompiled DXBC (fxc at build time)**: avoids the runtime compile, but needs Microsoft's
  fxc.exe run under Wine in the build, which was not available to this work; it remains the
  natural next step if the runtime compile proves slow or fragile on some Proton.

Inputs given to FSR (static, from upscaler.cpp's DLSS path and the TAA cbuffer):

- colour: the tonemapped LDR render-resolution image the engine's TAA resolves (no HDR flag);
- depth: R32F device depth, reversed-Z, infinite far plane (`DEPTH_INVERTED | DEPTH_INFINITE`;
  near plane from the camera, about 0.1);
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
the adapter isn't NVIDIA's, vendor 1002): shaders ready after 1.6 s`.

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
the swapchain. A D3D11 event query tells the present thread when the GPU has finished it, so
pacing waits for real completion (`fsr_wait`).

Limits:

- 2x only (`caps_max_gen = 1`; `count = auto` stays at 2x).
- SDR back buffers only: with an HDR swapchain, frames present normally and one log line says so.
- No stereo frame generation: SBS stays DLSS-G only.
- Not in the Gaslight/Lumière ports (`ANVIL11_FG` builds compile it out).

**Shader changes for fxc.** The SDK's HLSL is written for DXC (SM 6.x). Under `cs_5_0`, Wine's
and Windows' `d3dcompiler_47` refuse four spots. `src/fsr/shaders.cpp` patches the headers as it
serves them, and each patch must match exactly once or that header is served empty, so its
passes fail visibly:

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

The patched passes compute the same results as the originals (static: the zeroed members are
written before use or unused; the reductions are the same sum/min over the group).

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

## Steam Deck

### The preset

The goal is 90 presents per second on the Steam Deck OLED's 90 Hz panel: FSR 3.1 Quality,
then FSR frame generation 2x on a 45 fps base.

Quiver preset `steam-deck-90` (dist/quiver-options.toml) sets:

| key | value |
| --- | --- |
| `upscaler.enabled` | 1 |
| `upscaler.backend` | auto |
| `upscaler.quality` | quality (render 853x533 at 1280x800) |
| `fg.mode` | d3d12 |
| `fg.backend` | auto |
| `fg.enabled` | 1 |
| `fg.count` | 2 |
| `fg.target_hz` | 90 |
| `reflex.fps_limit` | 45 (the base rate, held by the CPU limiter, since Reflex is off on AMD) |

The ini's shipped defaults stay desktop defaults (`quality=custom`, `fps_limit=0`). The
pharos.ini `[fg] backend` comment names the preset.

SteamOS settings, from the quick-access menu, Performance tab:

- **Frame limit: off, or 90.** gamescope's limiter counts presents, and with FG every generated
  frame is one. A limit of 45 would halve the output to 45 presents/s and drop the generated
  frames or make the game wait. Pharos's own `fps_limit=45` is the base cap.
- **Refresh rate: 90 Hz.** At a lower panel rate, set `fg.target_hz` to it and `fps_limit` to
  half: for example 80 Hz with 40.
- **Allow tearing: off.**
- **Half-rate shading: off.**
- In the game: VSync off, frame-rate cap unlimited (Pharos caps), the High preset, the
  1280x800 display.

### Is a 45 fps base on High reachable on the Deck? (estimate)

This is an estimate, not a measurement.

- **GPU** (estimated from measured ratios):
  - The Deck's GPU (RDNA2, 8 CU at up to 1.6 GHz, 1.6 TFLOPS FP32, 88 GB/s shared LPDDR5) is
    about 4-5x slower in bandwidth and over 10x in compute than this lab's RTX 5070 Laptop.
  - Scaling the measured 0.22 ms (upscale) and 0.61 ms (FG) gives roughly 1-2.5 ms for FSR
    upscaling and 2.5-6 ms per generated frame on the Deck. That is 4-9 ms of a 22.2 ms frame:
    a real but bearable cost, because these passes are bandwidth-bound, short and run in FP16
    there.
  - FSR Quality renders 0.44x the native pixels, which roughly halves the game's
    resolution-bound GPU work.
- **CPU** (the limit, by public reports):
  - Origins on the Deck: SteamDeckHQ recommends a 30 fps cap
    (https://steamdeckhq.com/news/every-assassins-creed-tested-on-steam-deck/).
  - A ProtonDB report holds a mostly locked 40 fps with lowered settings
    (https://protondb.com/users/1978120721).
  - The AnvilNext engine is heavily CPU-bound in cities on a 4-core Zen 2, and frame generation
    doesn't reduce CPU work.
- **Estimate:**
  - 45 fps base on High is unlikely to hold in Alexandria and Memphis.
  - It may hold in the desert and the open countryside, where GPU time dominates.
  - Expect a 35-45 fps base in cities, plus whatever Medium shadows and draw distance recover.
- **Fallback:**
  - If 45 doesn't hold, a 40 fps base at 80 Hz (`fps_limit=40`, `fg.target_hz=80`, panel at
    80 Hz) keeps the cadence even.
  - Don't let the base float under a 90 cap: an uneven base makes the generated frames uneven.
  - Pharos's `[fg] auto_cap` can find the rate on its own, with `fps_limit=0`.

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
   - Write a `deck` graphics profile like `tools/lab/profiles/measure.set`, with the High preset
     values and without the 30 fps `fps_limit`.
4. **Launch the preset** with the defaults otherwise:

   ```sh
   QUIVER_MACHINE=deck QUIVER_SOURCE=agent:pharos-fsr tools/lab/launch --clock real --dt giza-sphinx \
     upscaler.quality=quality fg.count=2 fg.target_hz=90 reflex.fps_limit=45
   ```

   Then, for each location: `quiver --machine deck lab teleport origins <loc>`. Locations:
   - `giza-sphinx` (desert);
   - `alexandria-port` and `memphis-temple` (cities, the CPU limit);
   - `siwa` (tools/locations.txt).

5. **Read in `quiver --machine deck lab logs origins`, pharos.log:**
   - **Backends:**
     - `upscaler: backend=auto -> fsr (not an NVIDIA adapter)`;
     - `fg12: Frame Generation backend FSR 3.1 frame interpolation (auto: the adapter isn't NVIDIA's, vendor 1002): shaders ready after X s`.
   - **Shaders:** `fsr: shaders ready: 9 compiled, 0 failed` (upscaler) and `26 compiled, 0 failed`
     (FG). Any `failed to compile` line or `changed shape; not patched` means the Deck's Proton
     compiler differs; send the log.
   - **Base rate:** `perf: 45.0 fps (22.2 ms avg, X ms worst) | upscale gpu X ms [fsr] render 854x534 -> 1280x800`.
     The fps column is the base rate, and the worst frame shows the CPU stalls.
   - **Output rate:** `perf: fg real 45.0 fps + generated 45.0 fps = 90.0 presents/s (fail 0, resets N, cpu waits N) ... [fsr]`.
     The target is 90.0 with `fail 0`. A rising `cpu waits` count means the GPU didn't finish
     the generated frame in time.
   - **FG GPU cost:** `perf: fsr-fg gpu X ms per generated frame = prepare A + optical flow B + interpolation C`.
     These are the Deck's GPU costs to record.
   - **Present thread:** `perf: fg12 present thread: game waited for it N times ...; generated presented +X ms, real +Y ms; generated frames dropped N`.
     Y-X should be about 11.1 ms, and the waits and drops should stay at 0.
   - `fg12: auto cap ...` lines (every few seconds) show the limiter's sleep per frame. On the
     Deck this is the CPU headroom: near 0 ms means the base rate is CPU-bound.
6. **Pacing trace** at each location, while turning the camera:
   - Start `quiver --machine deck lab mouse origins 6000 0 --steps 1500` in the background, then
     touch `fgtrace-start` in the run folder.
   - Wait for `fg12: trace written`, fetch `fgtrace/`, and run
     `tools/fg-pacing.py <dir> --hz=90`.
   - Record the present-interval p10/p50/p90, the shift ratio and the 90 Hz display models.
7. **Frame-time overlay:**
   - MangoHud (`env.MANGOHUD=1`; SteamOS's performance overlay level 3-4 on the device) shows
     gamescope's view of the presents.
   - Compare its frame time with the 11.1 ms present cadence. A sawtooth between 0 and 22 ms
     means the present thread and vblank are out of phase.
   - Then try `[fg] pace=content`, which is live.
8. **Record:**
   - base fps and worst frame per location;
   - FSR upscale ms and FG ms (prepare, optical flow, interpolation);
   - presents/s and the pacing numbers;
   - APU power and clocks from the overlay;
   - whether the cities hold 45.

   Add them to the Verification section with the run numbers.

### Deck test checklist (by hand on the device)

Settings (Quiver options page "Upscaling" and "Frame generation", or the `steam-deck-90` preset):

1. Upscaling: `backend = auto`, `quality = quality` (then `balanced` and `performance`),
   `fsr_sharpness = 0.5`.
2. Frame generation: `mode = d3d12` (On), `backend = auto`, `count = 2`, `target_hz = 90`;
   `[reflex] fps_limit = 45`.
3. SteamOS: frame limit off (or 90), refresh rate 90 Hz, tearing off. In the game: 1280x800,
   VSync off, frame-rate cap unlimited, and the render scale is set by Pharos (leave it).

What to look at:

- **Frame rate:**
  - The base rate (`perf: N fps`) and the presents per second (`perf: fg real ... presents/s`).
  - The frame time with F9 (FG on/off) and F10 (FSR / game TAA).
  - The SteamOS overlay's frame time should be a flat 11.1 ms line with FG on.
- **Stills:** edges and thin geometry (ropes, palm fronds, scaffolding) should be steady when the
  camera stops, and text on signs sharp at Quality.
- **Motion:**
  - Pan past palm trees against the sky and run past NPCs.
  - Look for ghosting trails behind moving NPCs, smearing on the horse's legs, and particles
    (fire, dust) leaving trails.
  - With FG, look for doubled edges on fast pans and broken HUD-adjacent edges. The HUD itself
    is never interpolated (HUD-less input).
- **Latency:** FG adds about half a base frame (11 ms at 45 fps), and Reflex is unavailable on
  AMD. Compare aiming and camera feel with FG off.

Reading pharos.log (in the game folder): the lines listed in step 5 of the recipe, plus these:

- `fsr: FidelityFX FSR 3.1.4 upscaler on D3D11, vendor 1002; compiling its shaders (fp16=1: device min16 yes)`;
- `fsr-fg: FidelityFX frame interpolation 1.1.3 + optical flow 1.1.2 on D3D11, vendor 1002; compiling their shaders (fp16=1)`;
- `fsr-fg: contexts 1280x800 format 28 ...` and `fsr-fg: first generated frame: 1280x800 from render 854x534, hudless=1 ...`;
- `reflex: presenting adapter vendor=1002 is not NVIDIA: Reflex off ...` and
  `fg: presenting adapter vendor=1002 is not NVIDIA: Frame Generation uses FSR 3.1 ([fg] backend)`.
  Both are expected on the Deck.
