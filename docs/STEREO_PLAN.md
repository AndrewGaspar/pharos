# A rendered second eye for Shadows and Black Flag Resynced

Decided 2026-12-27: stereo in every port is a really rendered second view, as in Origins. A second eye guessed
from depth is not a goal. This plan covers Shadows and Resynced, which are one renderer family
([SHADOWS.md](SHADOWS.md)). Differences in Resynced are from its own survey and marked **R**.

No second eye has been drawn yet in either game; the shared base draws one in a test program (measured, offline). Mirage has one (live), through Bifrost; what it taught is in the design below.
Shadows doesn't start in the lab yet: it quits right after its licence token (live, r1 and r2), so Resynced goes first. **Captured** means seen in the one frame the probe logged in Resynced
(its run r5, 2026-12-27: opening ship, night, rain, DLSS Quality 1280x720 to 1920x1080, ray tracing "Standard"); Shadows has not
been run, so for Shadows it is only a strong hint. **Static** means read from the two games' shader banks and executables, or from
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
| The main per-view constants are at `b0/space1`, as in Valhalla, 5,376 bytes, through a descriptor table | captured. View to world at rows 4 to 7, the previous frame's at 8 to 11, projection at 28 to 31 and 40 to 43: other rows than Valhalla. For Shadows inferred: 4,947 shaders use the slot, the layout is unread |
| The same camera is also in other blocks: pass culling (`b0/space4`, 1,280 bytes), the MSD denoiser and its upscale (`b0/space3`, 768 bytes), a depth reprojection pass (`b0/space3`) and one drawing pass (`b0/space5`) | captured. A lower limit: the probe then saw plain projections and transforms only, not view-projections or frustum planes. It does now |
| Indirect arguments carry no buffer addresses | captured: 658 indirect calls, and none of the 3,390 signatures the game had made has one |
| All work ran on one queue. The compute queue got 11 lists with nothing in them. With frame generation at 2x, two more queues get one list each after the game's own: compute (about 220 calls) and a copy | captured (r5, r11) |
| One acceleration structure build in the frame, top level | captured |
| 110 of the 748 shaders that ran are not in the shader bank | captured: none is a compute shader, so probably materials (inferred). Our tables can't name them |
| Of the other 638, 477 have a shader of the same name in Shadows with the same constant buffer slots; 43 have it with other slots, 118 don't have it | captured, compared with Shadows' bank (static) |
| Virtual geometry culling has its own constants (`b0/space4`), and so do the NRD denoiser and TAA. In Resynced it reads `b0/space1` as well, in Shadows only `b0/space4` | static. **In Shadows, moving `b0/space1` alone will not move the culling** |
| 11 mesh shaders in Shadows, 16 in Resynced, beside vertex-shader paths | static |
| Streamline's DLSS calls take a viewport number | public, NVIDIA's guide, per the Resynced survey |

Bifrost today mirrors the first command list interface only. It has no handling for acceleration structure builds,
`DispatchMesh`, enhanced barriers, render passes, queries or the newer resource creation calls. Reserved buffers get a
right-eye copy in Mirage only (static).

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
- **So far:** in Resynced's captured frame only one view has a G-buffer and full lighting. The others draw depth maps and square images of up to 1536 pixels.
  Dialogue, inventory, photo mode and loading are still to be looked at.

## Route B: two command lists

- **Patched per view:** the camera constants above, wherever they are copied. Everything else follows from owning
  a second copy.
- **New work beyond Bifrost:**
  1. The newer interfaces listed above, mirrored.
  2. Acceleration structures and their inputs shared. They are GPU-written buffers, so Bifrost's rule would copy them.
  3. GPU addresses inside GPU-written arguments: **not needed in Resynced** (captured). To be checked in Shadows.
  4. Work on several queues: **not seen** in Resynced's own frame; frame generation at 2x adds two queues with work after it (captured, r11). Names suggest asynchronous compute, so another scene may use it.
  5. A second DLSS viewport, with the first one's own commands kept out of the mirroring. The game's own frame generation stays off; ours handles pairs since Pharos v40.
- **First experiment:** both eyes with zero separation, ray tracing off. This is how Origins was proved.
- **Kill:** differences beyond noise that trace to state the API doesn't show, or a protection reacting to the
  hooks. A slow result is not a kill at this stage.

## Route C: alternate eyes, for diagnosis only

- **Patched per view:** only the camera constants, moved left on even frames and right on odd ones.
- **Shared:** everything, so temporal effects smear by design. It is never a shippable mode.
- **Cost:** the same as one eye.
- **Built, not run in a game:** the same move by a set distance in one picture, with the list of every place the camera reaches and
  the faults to look for: [ANVIL12_VIEW.md](ANVIL12_VIEW.md).
- **What it answers:** which constant buffers hold the camera, whether virtual geometry culls correctly for a moved
  camera, and which effects keep a camera of their own. Bifrost has this mode (`preview_pair=1`).
- **Kill for B as well:** geometry culled wrongly with every camera copy found and moved. That would mean culling
  depends on something decided on the CPU.

## Design of the second eye in the shared base

Written on 2026-12-27, before any of it was built. Milestones 1 to 3 now run in a test program, none of it in a game: see "Where it stands" below. It is Route B for Resynced and Shadows, with what Mirage's second eye showed. Counts are from Resynced's
captured frame unless another source is named.

### Rules

1. **The left eye is the game's own.** The first version leaves it exactly where it is and puts the right eye the whole separation to its right. Moving
   both by half comes later, with the off-centre projection for the screen's distance.
2. **What the GPU writes gets a right-eye copy, or a stated reason to be shared.** A shared resource is written by the left eye only.
3. **A right list repeats a command only if everything it writes has a copy.** Writes to memory the CPU reads are not repeated. This also keeps
   progress markers (534 `WriteBufferImmediate`), timestamps and streaming requests the game's own.
4. **Nothing may fail silently.** Each shared resource that both eyes would write, and each call the base doesn't know, is counted and named in the log.
5. **3D off means no second lists and no copies.** What the hooks then still cost is milestone 1.

### The five lessons

**Reserved resources.** *Mirage (live):* its 11 GPU-written reserved buffers were shared, and the left eye got bright tiles in 15 of 50 pictures; with copies,
in none of 50. *Resynced (captured):* 20 of them, all buffers, 1.3 GB of address space; at least 5 were bound for writing in this frame.

- First version: as in Mirage, an ordinary buffer of the full size per copy. Simple, no tile mappings to repeat, up to 1.3 GB.
- Later, only if memory is short: a reserved copy with the game's `UpdateTileMappings` repeated onto a heap of our own.
- A reserved *texture* the GPU writes has no copy yet: the base refuses 3D and says so. None was seen in either game.

**Queries and predication** are two different things here (captured):

| | What the frame does | Right eye |
|---|---|---|
| Predication | 9 times, from two 8-byte buffers that compute shaders fill earlier in the frame (`visibilitydepthreproject`, water). It skips water and mask passes | Both buffers are GPU-written, so they have copies. The right list must name **its own copy**. Bifrost passes the left eye's |
| Visibility queries | 9, around full-screen and water draws, resolved into memory the CPU can read (custom heap, inferred from the heap and the use) | The game probably decides in a later frame whether to draw. Something only the right eye sees would be left out |
| Timestamps | 10, resolved together at the end | Not repeated |

For the visibility queries the right eye gets a query heap of its own, and its resolve goes to a buffer of ours. A small compute pass adds the left and right counts,
and the sum is copied to where the game reads. The game then draws what either eye sees. The sum must arrive before the fence the game waits for, so it belongs at the end of
the same right list.

**Command order between the eyes.** *Mirage (static):* each call is recorded at once on a second list, and lists are submitted alternately: left 1, right 1, left 2, right 2.
Resynced submits 95 lists in one call, with 75 calls in the middle one and 624 in the longest.

- Keep the alternation. All left lists before all right ones would break shared data in reused memory, which a later left list overwrites; there are 513 aliasing barriers in the frame.
- The danger is a shared resource. A right list sees it as the left list *left* it, not as it was in the middle. So either the resource has the same
  state and content at the end of the left list as at the point of use, or it gets a copy. The base checks this per list and logs each case.
- A right list doesn't repeat barriers on shared resources: their state has already changed.
- Several queues: only one had work, apart from the two that frame generation adds at 2x. Submissions to another queue are repeated on that queue in the same order. The game's fences then cover both eyes without a change.

**Reading the camera at submission.** *Mirage (live):* the block is empty while the pass is recorded and right at `ExecuteCommandLists`. Resynced has the camera in at least five
slots, all through descriptor tables, so Bifrost's way (one camera slot turned into a root constant buffer) doesn't fit.

- **The right eye gets a copy of the constants' upload memory.** All but one of the 1,664 constant blocks lie in one 45 MB upload buffer, 2.4 MB in total. A
  constant view the game creates into it is written into the right heap with the same offset in our buffer. No descriptor has to change at submission.
- Just before a submission, the blocks its lists bind are copied over, and the camera fields **on an allow-list** are moved: by pipeline, slot, declared size and row, each
  confirmed by a shader that reads it as a camera. The first plan moved whatever `anvil12_camera` finds. Slot 2 showed that this isn't safe: the search also hits leftover memory, slot and size
  don't name a layout, and moving every find hung the GPU in Resynced (live, r8; which find did it isn't known). The search stays as the tool that proposes candidates and as a check that a
  listed row really holds the camera. First list for both games: [ANVIL12_VIEW.md](ANVIL12_VIEW.md).
- A block with a camera in a row that isn't listed is named in the log, by rule 4. The game's own memory is no longer changed, so the races noted for the move disappear.
- What is not reachable this way (camera-relative data in instance buffers, constants the CPU can't read) is listed in [ANVIL12_VIEW.md](ANVIL12_VIEW.md) and stays a risk.

**Cost per call.** *Mirage (measured by its agent in the game: RTX 5090, a street by day, standing still, real clock, no other game, 1280x720 at half width, DLSS native):*

| Per frame | 2D, mod in (r21) | 3D, old code (r22) | 3D, new code (r19, r24) |
|---|---|---|---|
| Frame rate | 155 fps | 13.3 fps | 100 fps |
| Frame time | 6.5 ms | 75 ms | 10 ms |
| CPU cores in use | 7.7 | 2.1 | 7.2 |

What cost the most in the game was reading camera blocks back from upload memory with a plain copy: 110 microseconds a block, about 475 reads a frame, behind one lock.
With streaming loads a read takes about 5 microseconds with the wait for the lock. Now the GPU is the limit, and no longer the CPU. The probe's test program had pointed elsewhere, at
`SetPrivateData` with a block of state on every call (about 1.1 microseconds each, because it allocates), at one lock around a map of all descriptors, and at one for address translation.
So a test program finds costs, but only the game ranks them. Reading private data takes 0.1 microseconds from one thread, but it takes the object's lock: see milestone 3.

Resynced's frame has 11,597 calls: 4,413 barriers, 2,761 tables, 1,156 pipelines, 658 indirect, 631 dispatches, 127 draws. The base therefore avoids those costs from the start:

- A twin is made with its object and found without a lock. Descriptor handles are translated by adding a fixed offset per heap; there are few heaps.
- Buffer addresses are looked up in a sorted table that is replaced as a whole when a buffer is made or freed, so readers never wait.
- List state is a plain structure per list. Only one thread records a list at a time.
- Per descriptor only a constant view's address and size are kept, in a flat array per heap, copied along with the descriptors.
- **Budget (judgement):** 0.2 microseconds of our own work per repeated call, 2.3 ms for this frame over all threads. The driver's own work for the second list comes on top.

### DLSS for the right eye

Mirage calls NVIDIA's library itself, and there Bifrost repeats the call with a second feature (live). Resynced goes through Streamline: one `slEvaluateFeature` for viewport 0, with the four images
passed in the call (captured). The right eye gets the same call on its own list, with its copies of the images, the same frame token and viewport 1, whose constants carry the moved camera.
Commands Streamline records for the left eye must not be repeated: the base stops mirroring during that call. Whether Resynced's Streamline accepts a second viewport is untested.

### Milestones

Each has a test that can fail, and a switch that must make it fail: a test that passes with the feature broken proves nothing. 1 to 3 are offline.

| | Built | Passes if | Must fail when | If it can't pass |
|---|---|---|---|---|
| 0 | The move in one picture (ANVIL12_VIEW.md), only rows on the allow-list. **First try, every find moved: the GPU hung (r8)** | Near things move by the predicted pixels; nothing inside the picture vanishes at 0.5 m; frame time stays as at distance 0 | `skip=b0/1` | Geometry wrongly culled, or a hang, with every listed camera moved: Route B stops |
| 1 | Hooks and twins, 3D off | In the test program the picture is identical. In the game, frame time within 2 % of the unmodified run, same spot, `quiver lab gpu` | an artificial 1 microsecond per call is added | Find the cost before going on |
| 2 | A test program with two eyes: placed memory that is reused, reserved buffers, predication, visibility queries, indirect draws, mesh shader, acceleration structure, lists from 8 threads, a constant that sets a loop's length, a leftover camera in a row no shader reads | At zero separation both eyes are equal to the bit, 200 frames. At 0.1 m the right eye equals a run whose camera really stands there | each kind of copy is switched off, one at a time | That kind of resource needs another rule |
| 3 | The same program with this frame's mix of calls, 95 lists | Our work is at most 0.2 microseconds per repeated call, and 8 threads take at most a quarter of one thread's time | a global lock is put around the lookups | No game run in 3D: it would repeat Mirage's slowness |
| 4 | Both eyes in Resynced, zero separation, game's TAA, ray tracing off, on the ship with water in view | Halves identical in 50 of 50 pictures, ten fast turns, five each; the log names no resource both eyes write | the reserved copies are off, as in Mirage | **Go or no-go for Route B** |
| 5 | Real separation | The right half matches the one-eye move at the same distance (milestone 0's build, same save and view) within that build's own noise; the left half matches the game without 3D | the separation's sign is flipped | The difference names the pass, by the fault table |
| 6 | Water that only the right eye sees | It is drawn in the right half, for 60 frames | the sum of the queries is replaced by the left count | Accept and document, if it is rare |
| 7 | DLSS per eye | Two viewports evaluated per frame, both with result 0; at zero separation the halves are identical | the right eye gets viewport 0 | TAA only, or our own DLSS as in Bifrost |
| 8 | Speed, 1920x1080 per eye | 45 pairs a second, or the GPU at least 90 % busy, so that the limit is the drawing and not our code | not applicable: a measurement | Back to milestone 3 with real timers |
| 9 | Ray tracing on, "Standard", then "Extended" | Milestone 4's test again | the denoiser's history copy is off | Ray tracing stays off in 3D |
| 10 | Sharing, one thing at a time: shadow maps, probes, simulation; then the ray list if it is worth it | Milestone 4's test still passes, and a pair gets at least 2 % faster (judgement) | not applicable | That thing stays separate |

Milestone 4 needs a view that repeats. The picture must hold still or be paused; whether the virtual clock works in Resynced is not known (it does in Mirage, live).
If the game uses a different random pattern per call, zero separation can differ without a fault. Both eyes start from equal state and constants, so none is expected.

### Where it stands

**Milestones 1 to 3 pass offline** (measured 2026-12-27, laptop, RTX 5070, vkd3d-proton under Wine). **Nothing of it has run in a game**, and milestone 1's test in the game is open.
The build is `anvil12-eyes`; for now it switches itself on only inside its test program. Run the tests with `scripts/fetch-dxc`,
`cmake --build build --target anvil12-eyes anvil12-eyes-test`, then `tools/lab/eyes-test [picture|load]`.

**The picture** (milestones 1 and 2, 200 frames a run):

- 3D off, and the left eye in 3D: the same picture as without the base, to the bit. At zero separation both eyes are equal in 200 of 200 frames.
- At 0.1 m the right eye against a camera that really stands there: at most 7 of 230,400 pixels differ, by 1 of 255, in 10 sampled pictures. "Equal" allows 50 pixels and 3 of 255, for rounding.
- Every switched-off part is noticed: reserved, placed and committed copies, constants, predication, queries, indirect arguments, acceleration structures, a missing row, and a moved leftover row.
  The acceleration structure is the weakest case, with 221 pixels.

**The cost** (milestones 1 and 3): 13,479 calls (this frame's 11,597 and the state calls around them) on 95 lists, and 35,340 descriptors. "Ours" is without what the driver needs for one or two lists:

| | 1 thread | 8 threads | Limit |
|---|---|---|---|
| 3D off, ours per call | 3 ns | 19 ns | 33 ns, which is 2 % of 22.2 ms over all calls |
| 3D, ours per call | 11 ns | 45 ns | 200 ns |
| 3D, ours per descriptor | 17 ns | 37 ns | 200 ns |
| 3D, recording both eyes, elapsed | 5.07 ms | 0.92 ms, 5.5 times as fast | at least 4 times as fast |
| Submission, 3D off and on | 0.01 and 1.13 ms | 0.01 and 1.11 ms | none set; one thread, not in the numbers above |
| Must fail: 1 microsecond added, 3D | 1,111 ns | 1,119 ns | 200 ns |
| Must fail: one lock for everything, 3D | 35 ns | 4,556 ns | 200 ns |

- "Ours" is a difference between runs, so it is good to a few tens of nanoseconds: the run before gave 24 and 11 ns with 3D off, and 43 and 56 with it on.
- The limit for 3D off leaves descriptors out. With them it is 0.3 ms of thread time a frame with one thread, and 0.6 ms in the run before, which is above 2 %. The game spreads that over its threads;
  only its frame time can settle milestone 1.
- The first versions of this test failed its own limit for 8 threads. They started new threads in every frame, and a compiler was running beside them. The program without the base didn't
  get faster with 8 threads either. Now the threads stay, all variants take turns within a frame, and the quietest tenth of the frames of two runs counts. The limits are the ones set before.
- A counter for "log this once" was shared by all threads and cost about 250 ns a call with eight of them, and 20 to 35 with one. Found with `anvil12-cost-test`, fixed (37 ns).

### What could still sink it

- Culling on the CPU for the game's own view. The right eye then misses a strip at the picture's edge. Bearable at first; a wider field of view for culling would solve it, and we haven't looked for a way.
- Memory: the game used 6.4 GB in this frame, and the copies add up to 2.9 GB. An 8 GB card can't hold that.
- `CreateCommandList` and resource calls of newer interfaces that this one frame didn't show. The base counts unknown calls, by rule 4.

## GPU cost

| Case | Expected cost of both eyes | Basis |
|---|---|---|
| B, everything twice | about 2 to 2.2 times one eye | measured in family: Odyssey kept 0.45 of its frame rate on an RTX 5090 at 1280x720; Origins 50.6 of 97 fps at 2560x1600, not GPU-bound |
| B in Mirage, everything twice | 1.55 times one eye at 1280x720, half width; about 1.7 times at 1920x1080 per eye (89 against 150 fps) | measured by its agent in the game, RTX 5090. Resolution hardly matters, so much of it looks like fixed work done twice. Shadow maps are its guess, not measured |
| B, with shadows, probes, simulation and ray-tracing structures shared | 1 + the view-dependent share of the frame | the share is unmeasured |
| A | similar to B with sharing | expected |
| C | 1 | by design, not useful for play |

**The target sets the bar.** The glasses take 1920x1080 per eye at 90 Hz. With 2x frame generation that is 45 real
pairs a second, 22.2 ms a pair. At 2.2 times one eye, the game must run at about 100 fps at 1080p output in one eye
with the chosen settings. Without frame generation it would be about 200 fps.

Video memory: every GPU-written resource twice. In Resynced's captured frame the heaps that hold such resources add up to 1.5 GB,
plus 0.1 GB outside them. Twenty reserved buffers come on top: 1.3 GB of address space, of which we don't know how much has memory behind it. The resources themselves add up to 7.1 GB, because the game places
many in the same memory. So a second eye that repeats the game's placement needs about 1.6 GB more, or up to 2.9 GB with full copies of the reserved
buffers, and one that gives each copy its own memory about 7.2 GB before those. The game itself used 6.4 GB. **The shared base should repeat the placement.**

## Sharing ray-traced lighting between the eyes

For after a working Route B, not before. Main reference: Olegård's thesis [1]; the person picked it.

**Status: its mechanism needs reservoirs, and Resynced did not use any,** neither at "Standard" nor at "Extended" (captured, r5 and r11, one scene): no ReSTIR shader ran.
So steps 1 and 2 below have nothing to work on in Resynced, and what remains there is the ray list. Shadows is open.

**The ray list: a way in that doesn't need ReSTIR.** At "Standard" the game first looks for each ray's hit on the screen
(`RTGI_Screenspace`), and that pass writes a buffer that the next one, `RTGI_Worldspace`, reads before tracing through the acceleration structure.
The buffer holds 640 x 360 entries of 4 bytes plus 32 bytes, one per pixel of the ray image, and the tracing pass is started from GPU-written arguments
(captured). So it is very probably the list of rays that still need tracing (inferred from the size, the order and the bindings; its contents
were not read). Shadows has both passes, with the list at the same slots (static).

**Who writes the arguments (captured):** `tableflush.hlsl`, `CS_IndirectArgs`, one group, straight after the screen pass. It reads the list and
writes the arguments the tracing pass is started with. So the count comes from the list, and a shorter list should mean less tracing with
nothing else changed. That it uses the count in the list's first 32 bytes is inferred: the game resets just those 32 bytes before the screen pass.
Both passes also write a 48-byte buffer, from which `RTGIPrepareLightingArgs` starts three kinds of lighting: hit, miss and **skipped**.
A pixel taken from the left eye would probably have to be entered there as well.

If that holds, step 3 below becomes possible **without changing a game shader**: for the right eye, our own compute pass between the two takes out the rays
whose pixel the left eye already answers, and writes the left eye's result into the ray image instead. The list's buffer follows the render size: 921,632 bytes at 1280x720, 254,048 at 672x378 (captured, r11). Open: how full the list is; whether the lighting pass accepts results it didn't
classify; and what the tracing costs.

**Is it worth building?** The most it can save is the right eye's `RTGI_Worldspace` pass, times the share of pixels the left eye answers.
Ray tracing off against on gives only an upper limit, because it also takes away the lighting, the denoiser and the probes. The pass itself needs GPU
timestamps around it, which the probe doesn't write. Proposed bar (judgement): build it only if that pass takes at least 1.5 ms per eye at
1920x1080 output, about 7 % of the 22.2 ms for a pair. If off against on differs by less than that, the question is closed without timestamps.
Measured in Resynced (r10, unmodified, 1280x720 to 1920x1080): "Standard" costs 0.5 to 0.9 ms a frame against Off, all of ray tracing together. That is under the bar, but the GPU was only
84 to 85 % busy, so the number may be too small. The pass's own timestamps, at both settings, decide.

**The idea.** The second eye treats the first eye as its "previous frame". Lighting that already reuses light samples
over time (reservoirs) then reuses the first eye's samples too, and each eye still shades with its own view. The
second eye gets the first eye's *current* surface data, reservoirs and camera bound as the previous ones, plus one surface
buffer and one reservoir buffer of its own to write. A pixel is reused only if one of 8 random pixels within
8 pixels matches in depth and normal; otherwise a new sample is made. Newly visible pixels get 10 extra spatial samples
within 50 pixels. The previous view-projection matrix must be the first eye's current one: the thesis first counted
the camera's movement twice.

**Both games ship such a pass (static: shader names and bindings).** `restir.hlsl` has the same 20 variants in Shadows and
Resynced, among them `TemporalReservoirUpdate`, `SpatialReservoirUpdate` and a validation pass. The temporal update has
the same slots in both: 10 inputs, 3 outputs and two constant buffers. Both executables name
`SpatialReservoir...Previous` and `...Current` sets. Here they serve indirect light (`RTGI ReSTIR`); the
thesis tested direct light only.

**What we could do without changing the game's shaders,** where ReSTIR runs (steps 1 and 2) or the ray list is what it seems (step 3):

| Step | Needs | Gives |
|---|---|---|
| 1. Bind the left eye's current reservoirs, surfaces and camera as the right eye's previous ones | Descriptor and constant changes, and eye-to-eye motion vectors for that pass | Probably a cleaner right eye. **No time saved**: the game still traces every ray |
| 2. Also leave out the right eye's own trace | Not recording its trace and hit-lighting dispatches, and clearing their outputs | Saves the right eye's diffuse rays. Newly visible areas get no sample of their own, only what the game's spatial pass and denoiser spread there |
| 3. Trace only where the left eye has no match | Our own compute pass that writes a mask or ray list | What the thesis does. The game does seem to take its rays from a list: see above |

In the thesis the saving comes from step 3, there a shader change. Judgement: step 3 through the ray list is now the most promising, because it saves
time and doesn't depend on ReSTIR. Steps 1 and 2 are left for Shadows, if a capture there shows ReSTIR running.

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

**Answered in Resynced at "Standard" (captured):** diffuse rays at 640x360, a quarter of the 1280x720 render's pixels; lit at 960x540 from
GPU-written arguments; the MSD denoiser at 960x540, then an upscale to 1280x720. Reflections came from the screen only (`SSSLR`), with no ray-traced ones. The light probes are
traced and lit once, in the world.
**At "Extended" (captured, r11):** reflections are traced (`rtgispecular`) at 640x720, first on the screen, then in the world from GPU-written arguments, with their own set of MSD denoiser passes: 15 kinds of pass that
"Standard" doesn't have. So each eye would need a second set of histories (inferred).
**The preset "Performance" adds a scaling step (captured, r11):** DLSS writes 1344x756 and a later draw makes 1920x1080 of it. The second eye has to repeat that step, and must not take DLSS's output size for the picture's.

**Still open:**

- Shadows: does any `restir.hlsl` pass run, at which setting, and what does it read as "previous"?
- How full is the ray list?
- What the tracing passes cost at "Standard" and at "Extended" (GPU timestamps).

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
   ray-tracing questions above. **Resynced: done, accepted, one frame** (night; "Extended", "Performance" and 2x since; day is open). Shadows is next. If a game crashes, refuses to start or shows a
   protection message with it, the probe comes out and we report; it is not tried under another name.
3. **Route C** in Resynced: built, its first live run is slot 2.
4. **Route B, by the milestones in the design above.** Milestone 4, zero separation with ray tracing off, is the go or no-go for the whole plan.
5. Marker and cursor depth, as in our other ports.
6. Sharing last: shadows first, then probes and simulation, then the lighting ideas above.

Mirage is not part of this plan. It is close to Valhalla, so Bifrost's existing path applies there first.

## Open questions

- Whether the camera layout matches between the games. Resynced's camera code differs a lot (static, its survey).
- In Shadows: whether indirect arguments hold addresses, and which list interfaces are used. Resynced used `WriteBufferImmediate` (534 times) and
  mesh shaders, which Bifrost doesn't mirror, and mapped tiles before the captured frame.
- How Shadows' protection reacts to a proxy and hooks on Direct3D objects. Resynced's accepted them (live, its runs r4 and r5).
