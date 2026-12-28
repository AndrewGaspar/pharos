# The Direct3D 12 probe

A `d3d12.dll` that forwards every call and, on request, logs one frame. It answers the questions in
[STEREO_PLAN.md](STEREO_PLAN.md) for Shadows and Black Flag Resynced, and runs in Mirage too. It is a lab tool: not a
mod, never packaged. A second build of it can move the view sideways: [ANVIL12_VIEW.md](ANVIL12_VIEW.md).

**State, 2026-12-27:** passes its offline test. Resynced accepted it, off and logging, and one frame was captured there (live, its runs r4 and r5).
The search for derived camera data (below) was added afterwards and has only run offline. Not loaded in Shadows or Mirage.

## Rules for loading it

- Only in a lab instance with `net=quiver-only`, and only after that game's unmodified run has passed.
- If the game crashes, refuses to start or shows a protection message: take the DLL out and report. Don't try it
  under another name and don't hide it.
- If the log file is missing, the DLL was not loaded. That is no rejection, but ask the coordinator before trying another name.

## What it touches

- It hooks the tables of Direct3D 12 and DXGI objects, which belong to the runtime, and hands NVIDIA's
  `sl.interposer.dll` to the Streamline logger. Nothing in the game's executable or files changes.
- **Off by default.** With `enabled=0` it forwards and writes one line saying it loaded. Outside the lab (no run folder)
  or in another program it never turns on and writes nothing.
- Output goes to the run folder only: values and descriptions. No images, shader code or raw buffers. Shaders appear as
  their 16-byte digest. From constant buffers it logs only camera data, found by its shape: projections, the transforms beside them,
  view-projections, their inverses, frustum planes and camera positions (`src/ports/anvil12_shapes.h`).

## Use

`anvil12-probe.ini` beside the DLL:

```ini
[probe]
enabled=1
; capture at this present, 0 = only on request
capture_at=0
```

The instance needs the DLL loaded before Proton's own (`WINEDLLOVERRIDES=d3d12=n,b`). Create a file named `probe-capture` in the run folder to
capture a frame; the probe looks every 30 presents. It then records lists for 3 frames and writes the next frame to
`probe/frame-N.txt`. A captured frame lies between two presents. With frame generation on, write a number into the file (up to 16) and the
capture spans that many. At each request the log also gives the presents and the Streamline frames since the last one.

```sh
tools/lab/port-shaders shadows --all <install> shaders.tsv      # names for the digests; keep it out of the repository
tools/lab/probe-report frame-1.txt --names shaders.tsv [--passes]
```

The report lists calls per method (marking those Bifrost's second eye doesn't handle), queue order, camera views with their
draws, indirect work, acceleration structure builds, the memory a second copy would need, and ray-tracing, probe and
denoiser passes with their output sizes.

## Limits

- Calls made through NVIDIA's or vkd3d's own extension interfaces are not seen.
- Tables are read when the draw is recorded. A descriptor changed between recording and submission shows its old value.
- Camera data in any other form is missed: planes stored without their distance, corner points, half matrices, positions relative to the camera.
  A slot the report doesn't list is not proven free of it.
- Constants bound to a table are bound for every draw that uses the table, whether or not its shader reads them.
- Matrices are found only in buffers the CPU can read. A root constant buffer has no size, so up to 4 KB is read, and
  matrices of the next block can appear; the report uses only the first of each kind.
- Lists recorded more than 3 frames before the captured one are named but have no contents.
- Don't measure performance with it on.

## What it costs

Up to run r11 the probe slowed Resynced to about 30 presents a second. Found offline: every descriptor that the game wrote or copied took one global shared lock, and MinGW's is slow when
threads meet there. The lookup takes no lock now. Measured on the laptop with `anvil12-cost-test.exe` (made-up calls; run it as `anvil12-probe-test.exe`, a name the probe accepts):

| Per call | No probe | Before | Now |
|---|---|---|---|
| copy one descriptor, 1 thread | 8 to 14 ns | 383 to 395 ns | 31 ns |
| the same, 8 threads | 31 to 37 ns | 7,766 to 8,340 ns | 40 to 50 ns |
| constant view, 8 threads | 33 to 64 ns | 8,395 to 10,168 ns | 54 to 93 ns |
| texture view, 8 threads, a texture each | 88 ns | not measured | 180 to 188 ns |

One captured frame of Resynced (r11) makes 33,764 descriptor copies, so this can explain the slowdown. **Not confirmed in the game yet:** until a run has shown it, don't read frame times with the probe loaded.
Views of one texture from eight threads at once still cost about 2,500 to 3,300 ns against 350 to 450: the probe's record hangs on the object as private data, which has a lock of its own.

**`SetPipelineState`** (same program, two runs each, 2026-12-27). The view build looks up the pipeline's record twice per call, for the stamps and for the move, and each lookup takes that lock:

| Per call | No DLL | Probe | View build |
|---|---|---|---|
| own pipelines, 1 thread | 12 to 18 ns | 17 to 22 ns | 60 to 65 ns |
| own pipelines, 8 threads | 22 to 29 ns | 22 to 30 ns | 98 to 103 ns |
| the same two pipelines, 8 threads | 25 to 27 ns | 21 to 30 ns | 1,081 to 1,400 ns |

The last line is the worst case: eight threads that do nothing else. For Resynced's 1,156 calls a frame that would be 1.2 to 1.6 ms, summed over the threads (calculated). Not fixed.

## Streamline

`src/ports/anvil12_streamline.cpp` wraps four exports of `sl.interposer.dll` (`slSetConstants`, `slSetTag`, `slSetTagForFrame`,
`slEvaluateFeature`) by changing the module's export table in memory while it loads. Arguments and results pass through unchanged,
and the probe calls nothing else in Streamline. The log says for each function whether it was wrapped or isn't exported.

- *Logged:* the camera (projection, clip to previous clip, lens matrix, jitter, position, axes, planes, field of view, flags) per
  viewport; each tagged buffer's purpose, lifetime, area, size, format and state; each evaluation and its result; errors.
  The two inverse matrices are left out. Structures of an unknown type are named by type only.
- *Where:* calls with a command list appear between the passes recorded on it. Constants have no list, so they appear when they
  are set. The latest constants per viewport are repeated at the start of the capture, since they may have been set before it.
- *Outside a capture:* only the first call of each kind, in `anvil12-probe.log`.
- *Not logged:* options set through `slGetFeatureFunction` (DLSS mode, frame generation count, Reflex), and frame numbers: the token
  is NVIDIA's object, so only its address is shown. The same address may be reused in a later frame.
- A game that looks a function up before the module's load notification, or by its own means, is not seen.

The structure layouts were compiled against NVIDIA's public headers v2.7.30, v2.8.0 and v2.11.1 (a one-off check). Shadows ships
2.7.15, which has no public tag, so there they rest on the type check.

## The offline test

`tools/lab/probe-test` draws known frames with a small Direct3D 12 program, headless in gamescope, under Wine with the
vkd3d and DXVK of GE-Proton11-12, the Proton the Shadows instance uses. Built by
`cmake --build build --target anvil12-probe anvil12-probe-test`. Results on the laptop's RTX 5070:

- The picture is identical without the probe, with it off, with it on and capturing, and outside the lab (20 more runs also agreed).
- The capture holds what the program did: 4,000 draws recorded on 8 threads with their descriptors, two cameras with
  their exact values, indirect draw, compute queue, render pass, enhanced barrier, acceleration structure build,
  placed and reserved resources. The check fails on a capture with one draw removed.
- Streamline is played by a stand-in DLL with the same four functions. All 320 calls arrive and return unchanged, with the probe and
  without, and the capture holds their values in order. The check fails with any of three notes removed. NVIDIA's own DLL was not used.
- Camera data other than plain matrices: a view-projection in both storage orders, its inverse, four side planes in both orders and the position, for
  a camera 6,000 units from the origin, bound through a table. All six are found and the check fails without one. On random blocks there was no false hit
  (1,485 blocks), and a game-sized frame takes about 0.4 s to search, once per capture (both a one-off check on the laptop).
- All 124 hooked methods declared in MinGW's header have the slot its C declarations give (a separate one-off check).
  Five newer list methods and one device method match the slots in Microsoft's own header.

gamescope itself crashed once in about 14 runs, in its own exit handler after the test had passed. The runner then
returns 139 although it printed PASSED; run it again.

Not covered: DXIL shaders, mesh shaders, bundles, tile mappings, pipeline libraries, several devices, HDR, frame generation,
Streamline's wrapped objects, and system Wine differs from Proton's own Wine.
