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
   signatures, acceleration structure builds, the constants bound at `b0/space1`, and Route A's view count. It also
   shows whether a proxy loads at all.
3. **Route C** in Shadows or Resynced, whichever probe is simpler.
4. **Route B, zero separation, ray tracing off.** The go or no-go for the whole plan.
5. Real separation, marker and cursor depth, DLSS per eye.
6. Ray tracing on, then sharing: shadows first, then probes and simulation.

Mirage is not part of this plan. It is close to Valhalla, so Bifrost's existing path applies there first.

## Open questions

- Which game goes first. Resynced's ray tracing can be switched off everywhere (public), which favours it; Shadows
  can only limit it to the Hideout. The probe decides.
- Whether the camera layout matches between the games. Resynced's camera code differs a lot (static, its survey).
- Whether indirect arguments hold addresses, and which list interfaces are used.
- How either game's protection reacts to a proxy and hooks on Direct3D objects.
