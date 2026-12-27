# The Direct3D 12 probe

A `d3d12.dll` that forwards every call and, on request, logs one frame. It answers the questions in
[STEREO_PLAN.md](STEREO_PLAN.md) for Shadows and Black Flag Resynced, and runs in Mirage too. It is a lab tool: not a
mod, never packaged.

**State, 2026-12-27:** passes its offline test. **It has not been loaded in any game.**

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
  their 16-byte digest. From constant buffers it logs only matrices shaped like a projection, and rigid transforms beside them.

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
`probe/frame-N.txt`. Turn frame generation off first: a captured frame lies between two presents.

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
- Matrices are found only in buffers the CPU can read. A root constant buffer has no size, so up to 4 KB is read, and
  matrices of the next block can appear; the report uses only the first of each kind.
- Lists recorded more than 3 frames before the captured one are named but have no contents.
- Don't measure performance with it on.

## The offline test

`tools/lab/probe-test` draws known frames with a small Direct3D 12 program, headless in gamescope, under Wine with the
vkd3d and DXVK of GE-Proton11-12, the Proton the Shadows instance uses. Built by
`cmake --build build --target anvil12-probe anvil12-probe-test`. Results on the laptop's RTX 5070:

- The picture is identical without the probe, with it off, with it on and capturing, and outside the lab (20 more runs also agreed).
- The capture holds what the program did: 4,000 draws recorded on 8 threads with their descriptors, two cameras with
  their exact values, indirect draw, compute queue, render pass, enhanced barrier, acceleration structure build,
  placed and reserved resources. The check fails on a capture with one draw removed.
- All 124 hooked methods declared in MinGW's header have the slot its C declarations give (a separate one-off check).
  Five newer list methods and one device method were compared with Microsoft's header by reading.

gamescope itself crashed once in about 14 runs, in its own exit handler after the test had passed. The runner then
returns 139 although it printed PASSED; run it again.

Not covered: DXIL shaders, mesh shaders, bundles, tile mappings, pipeline libraries, several devices, HDR, frame generation,
Streamline's wrapped objects, and system Wine differs from Proton's own Wine.
