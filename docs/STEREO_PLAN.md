# A rendered second eye for Shadows and Black Flag Resynced

Decided 2026-12-27: stereo in every port is a really rendered second view, as in Origins. A second eye guessed
from depth is not a goal. This plan covers Shadows and Resynced, which are one renderer family
([SHADOWS.md](SHADOWS.md)). Differences in Resynced are from its own survey and marked **R**.

Nothing here has been run. **Static** means read from the two games' shader banks and executables, or from
Bifrost's source. **Measured** is from our released ports. The rest is marked as expected or unknown.

## Recommendation

**Route B: record every command list twice, once per eye, as Bifrost does in Valhalla.** The left eye is the
game's own. The right eye owns a copy of everything the GPU writes. Origins does the Direct3D 11 version of this.
Route C (alternate eyes) is a step inside B: it finds the camera constants before anything is duplicated.
Route A (the engine draws both) stays open as one question for the first capture, and is dropped if that finds nothing.

Why B fits this renderer better than it first looks: Bifrost duplicates all GPU-written resources by default. So
depth pyramids, visibility tables and denoiser histories get a right-eye copy without being identified first, and
simulations run twice from equal state instead of stepping twice. Sharing is an optimisation for later, not a
condition for a correct picture.

## Facts the plan rests on

| Fact | Established |
|---|---|
| No ray-tracing pipelines in either bank: ray tracing is inline, in compute shaders (290 in Shadows, 80 in Resynced) | static: shader kinds and feature flags |
| No shader uses a view id, so there is no hardware multi-view path to switch on | static: feature flags |
| No shader indexes the descriptor heap directly; large tables are bound as unbounded ranges (2,069 and 2,765 shaders) | static. Bifrost's second descriptor heap can work |
| Every shader carries its own root signature | static |
| Of 5,801 shaders with the same full name in both games, 4,809 use the same constant buffer slots and 2,781 all the same slots | static. One mod base, but per-game tables |
| The main per-view constants are probably `b0/space1`, as in Valhalla | inferred: 4,947 and 5,998 shaders use it. The layout is unknown |
| Virtual geometry culling has its own constants (`b0/space4` and `b0/space5`), and so do the NRD denoiser and TAA | static |
| 11 mesh shaders in Shadows, 16 in Resynced, beside vertex-shader paths | static |
| Streamline's DLSS calls take a viewport number | public, NVIDIA's guide, per the Resynced survey |

Bifrost today mirrors the first command list interface only. It has no handling for acceleration structure builds,
`DispatchMesh`, enhanced barriers, render passes, reserved resources or the newer resource creation calls (static).

## What each eye needs, and what they can share

| Part of the frame | Second eye needs | Can be shared |
|---|---|---|
| Main camera constants | A copy with the eye's matrices, including last frame's | |
| Virtual geometry culling | Moved culling constants; own instance, node and cluster tables; own `MPHPrevFrameHZBTexture` | Scene data, geometry pages |
| Visibility buffer, materials | Own visibility buffer, material depth, G-buffer | Material data |
| Virtual geometry streaming | Nothing at first: the game reads back the left eye's requests only | Page pool. The right eye may briefly get a coarser cluster at the picture's edge (expected) |
| Virtual textures | Same as streaming | Page tables and pages |
| Shadow maps, far and static shadows | | All, including their depth pyramids |
| Acceleration structures | | All. **Must** be shared: instance records hold GPU addresses |
| World-space light probes, radiance caches, GI volumes | | All, once per frame |
| Screen-space GI rays, reservoirs, hit lighting | Own rays, reservoirs, hit buffers | |
| Denoisers: NRD, A-trous, MSD | Own histories and constants | |
| Reflections, ambient occlusion | Own histories (`SSSLR_*`, `GTAOTemporalResult`) | |
| Fog, clouds, sky | Own fog volume and cloud history; moved camera copies | Cloud shadows, sky tables |
| Water, particles, hair, skinning, wind, snow | Own drawing | Simulation |
| TAA, DLSS, FSR, XeSS | Own history: a second viewport or context | |
| Interface | Depth for markers and cursor, as in our other ports | Its textures |
| **R** only | Three upscale histories each for GI and reflections, previous reflection lighting, sky and cloud view history, shadow visibility pyramid, more TAA stages, forward and G-buffer cube map passes | Radiance caches |

## Route A: the engine draws the second view

- **Patched per view:** nothing in the graphics API; instead the game's code would be made to build its frame for
  two cameras. All histories would have to exist per view inside the engine.
- **Shared:** in theory everything the engine knows is view-independent, so the lowest GPU cost of the three.
- **Evidence:** against. The named passes hold one opaque view. Photo mode and portrait capture are full-screen
  passes. Only the dynamic cube map is a second camera with virtual geometry, and its lighting is a simpler set of
  shaders. It would also mean studying and patching code in a protected executable, which our rules avoid.
- **First experiment:** in the probe capture below, count perspective views that get both a G-buffer and full
  lighting, in play, in a dialogue, the inventory, photo mode and a loading transition.
- **Kill:** no frame has two. **Proof:** one does; then find what selects it before any other work.

## Route B: two command lists

- **Patched per view:** the camera constants above, wherever they are copied. Everything else follows from owning
  a second copy.
- **New work beyond Bifrost:**
  1. The newer interfaces listed above, mirrored.
  2. Acceleration structures and their inputs shared. They are GPU-written buffers, so Bifrost's rule would copy them.
  3. GPU addresses inside GPU-written arguments. If virtual geometry's indirect draws carry buffer addresses, the
     right eye would read the left eye's buffers. Translate the tables they come from, or share those buffers.
  4. Work on several queues. Names suggest asynchronous compute for ray tracing, shadows and visibility.
  5. A second DLSS viewport, with the first one's own commands kept out of the mirroring. The game's own frame generation stays off; ours handles pairs since Pharos v40.
- **First experiment:** both eyes with zero separation, ray tracing off. This is how Origins was proved.
- **Kill:** differences beyond noise that trace to state the API doesn't show, or a protection reacting to the
  hooks. A slow result is not a kill at this stage.

## Route C: alternate eyes, for diagnosis only

- **Patched per view:** only the camera constants, moved left on even frames and right on odd ones.
- **Shared:** everything, so temporal effects smear by design. It is never a shippable mode.
- **Cost:** the same as one eye.
- **What it answers:** which constant buffers hold the camera, whether virtual geometry culls correctly for a moved
  camera, and which effects keep a camera of their own. Bifrost has this mode (`preview_pair=1`).
- **Kill for B as well:** geometry culled wrongly with every camera copy found and moved. That would mean culling
  depends on something decided on the CPU.

## GPU cost

| Case | Expected cost of both eyes | Basis |
|---|---|---|
| B, everything twice | about 2 to 2.2 times one eye | measured in family: Odyssey kept 0.45 of its frame rate on an RTX 5090 at 1280x720; Origins 50.6 of 97 fps at 2560x1600, not GPU-bound |
| B, with shadows, probes, simulation and ray-tracing structures shared | 1 + the view-dependent share of the frame | the share is unmeasured |
| A | similar to B with sharing | expected |
| C | 1 | by design, not useful for play |

**The target sets the bar.** The glasses take 1920x1080 per eye at 90 Hz. With 2x frame generation that is 45 real
pairs a second, 22.2 ms a pair. At 2.2 times one eye, the game must run at about 100 fps at 1080p output in one eye
with the chosen settings. Without frame generation it would be about 200 fps.

Video memory: every GPU-written resource twice. Unmeasured; likely fine in 32 GB, doubtful in 8 GB.

## Sharing ray-traced lighting between the eyes

For after a working Route B, not before. Main reference: Olegård's thesis [1]; the person picked it.

**The idea.** The second eye treats the first eye as its "previous frame". Lighting that already reuses light samples
over time (reservoirs) then reuses the first eye's samples too, and each eye still shades with its own view. The
second eye gets the first eye's *current* surface data, reservoirs and camera bound as the previous ones, plus one surface
buffer and one reservoir buffer of its own to write. A pixel is reused only if one of 8 random pixels within
8 pixels matches in depth and normal; otherwise a new sample is made. Newly visible pixels get 10 extra spatial samples
within 50 pixels. The previous view-projection matrix must be the first eye's current one: the thesis first counted
the camera's movement twice.

**Both games have such a pass (static: shader names and bindings).** `restir.hlsl` has the same 20 variants in Shadows and
Resynced, among them `TemporalReservoirUpdate`, `SpatialReservoirUpdate` and a validation pass. The temporal update has
the same slots in both: 10 inputs, 3 outputs and two constant buffers. Both executables name
`SpatialReservoir...Previous` and `...Current` sets. Here they serve indirect light (`RTGI ReSTIR`); the
thesis tested direct light only. Which variants run, and which slot is which history, is for the probe.

**What we could do without changing the game's shaders:**

| Step | Needs | Gives |
|---|---|---|
| 1. Bind the left eye's current reservoirs, surfaces and camera as the right eye's previous ones | Descriptor and constant changes, and eye-to-eye motion vectors for that pass | Probably a cleaner right eye. **No time saved**: the game still traces every ray |
| 2. Also leave out the right eye's own trace | Not recording its trace and hit-lighting dispatches, and clearing their outputs | Saves the right eye's diffuse rays. Newly visible areas get no sample of their own, only what the game's spatial pass and denoiser spread there |
| 3. Trace only where the left eye has no match | Our own compute pass that writes a mask or ray list | What the thesis does. Possible without their shader only if the game takes its rays from a list or a mask it reads |

In the thesis the saving comes from step 3, a shader change. Judgement: step 1 is realistic from outside, step 2 is worth one
experiment, and step 3 depends on what decides the number of rays.

**What it may be worth.** The thesis measured 30.1 %, 29.7 % and 7.7 % less frame time in three scenes on an
RTX 3060 Ti, both eyes included. Its limits: no denoiser, no headset, nothing moving in the scenes, and visibly
more noise in newly visible areas of one scene. Its author suspects a CPU limit behind the 7.7 %. The games trace indirect light, then
denoise it, so these numbers don't carry over.

**Filtering the finished picture across the eyes [2].** One pass after TAA or DLSS blends each eye with the other,
reprojected, weighted per pixel by variance and difference: 0.31 to 0.48 ms at headset resolutions on an RTX 3090.
It works from colour and eye-to-eye vectors, which we can compute from depth, so it could sit in our own presenter. It evens out
noise that differs between the eyes. It saves time only if fewer rays are traced elsewhere, and its authors call it limited
on specular reflections. Judgement: easy to build, useful only if the eyes visibly disagree.

**Sharing the scene the rays hit [3].** UEVR does this from outside in Hogwarts Legacy: the right eye uses the left
eye's acceleration structure and skips its own build. Self-reported: 32.8 to 37.9 fps on an RTX 4090 laptop, against 58.5
with ray tracing off. Two cautions on reading it:

- The saving is **CPU time** (3.3 to 5.5 ms a frame on one thread, 1.7 to 3.9 on another), because Unreal rebuilds the
  scene for each view. The text doesn't say how the remaining cost splits between tracing and the CPU.
- "Identical eyes" was measured with nobody wearing the headset, when both eyes had the same view. It doesn't
  test the sharing at real eye separation.

It breaks when the pairing is wrong: instance numbers belong to one eye's own list, a scene must not be cleared before the second eye is
done, and a pipeline that finished compiling between the eyes has no entry in the shared tables. It checks 240 frame pairs first and
stops sharing on any violation; we should copy that habit. Our case is simpler: these games trace inline, so there are no
such tables, and Route B shares the structures from the start. Its licence reserves all rights: **ideas only, no code**.

**Diffuse and reflected light differ.** Diffuse light is nearly the same from both eyes and good to share. Reflections depend on
the eye. The games trace them in separate passes (`rtgideferred_*` and `rtgispecular`, static), and light probes in the
world (`rtgiprobes`) need no second eye at all.

**Questions for the first capture:**

- Which reservoir and history passes run, in what order, and which resources they read as "previous".
- Whether the number of rays comes from a shader, a constant or an indirect argument. Names suggest indirect arguments
  for lighting the hits in both games (`RTGIScreenRaysLightingArgs`) and for tracing reflections in Resynced
  (`RTGISpecularRaytracingArgs`).
- Which outputs are diffuse and which are reflections, at what resolution, and where the denoiser sits.

Sources:
[1] [Olegård, "An investigation into using ReSTIR ray tracing for stereoscopic virtual reality rendering", KTH 2024](https://www.diva-portal.org/smash/record.jsf?pid=diva2:1886983), chapters 4 to 6.
[2] [Philippi, Frisvad, Jensen, "Practical Temporal and Stereoscopic Filtering for Real-time Ray Tracing", EGSR 2023](https://diglib.eg.org/items/25d39acb-b94d-45db-9258-28d98ce15cb0/full).
[3] mopiclabs/UEVR pull requests [24](https://github.com/mopiclabs/UEVR/pull/24) and [26](https://github.com/mopiclabs/UEVR/pull/26), November 2026.

## Settings for a first version

| Setting | First version | Why |
|---|---|---|
| Ray tracing | Off (**R** `gi_mode` off); in Shadows "Hideout only", tested outside the Hideout | Removes the rays, reservoirs and denoisers, the costliest per-eye part |
| Upscaler | The game's TAA, then DLSS | TAA's history is copied automatically; DLSS needs the second viewport |
| Game's frame generation, dynamic resolution | Off | One less history, and equal sizes in both eyes |
| Hair strands, fog, clouds, reflections | Lowest | Fewer passes with their own camera copy |
| Virtual geometry | Lowest quality first | It can't be turned off, by Ubisoft's account; whether the setting removes a pass is unknown |
| Motion blur, depth of field | Off | |

Once zero separation matches, turn these back on one at a time. Each either matches or names its own fix.

## Order of work

Steps 2 on load our code into the game, so each needs a go after the unmodified slots.

1. **Unmodified slots** (Shadows and Resynced). Frame time at three render sizes with ray tracing off and on. The
   part that grows with pixels is a lower limit for the second eye. Compare with the 100 fps bar.
2. **Passive probe**: a `d3d12` proxy that forwards everything and logs one frame. API versions, queues, indirect
   signatures, acceleration structure builds, the constants bound at `b0/space1`, Route A's view count, and the
   ray-tracing questions above. It also shows whether a proxy loads at all. If a game crashes, refuses to start or shows a
   protection message with it, the probe comes out and we report; it is not tried under another name.
3. **Route C** in Shadows or Resynced, whichever probe is simpler.
4. **Route B, zero separation, ray tracing off.** The go or no-go for the whole plan.
5. Real separation, marker and cursor depth, DLSS per eye.
6. Ray tracing on, then sharing: shadows first, then probes and simulation, then the lighting ideas above.

Mirage is not part of this plan. It is close to Valhalla, so Bifrost's existing path applies there first.

## Open questions

- Which game goes first. Resynced's ray tracing can be switched off everywhere (public), which favours it; Shadows
  can only limit it to the Hideout. The probe decides.
- Whether the camera layout matches between the games. Resynced's camera code differs a lot (static, its survey).
- Whether indirect arguments hold addresses, and which list interfaces are used.
- How either game's protection reacts to a proxy and hooks on Direct3D objects.
