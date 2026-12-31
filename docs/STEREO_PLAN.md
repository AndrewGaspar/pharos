# A rendered second eye for Shadows and Black Flag Resynced

Decided 2026-12-27: stereo in every port is a really rendered second view, as in Origins. A second eye guessed
from depth is not a goal. This plan covers Shadows and Resynced, which are one renderer family
([SHADOWS.md](SHADOWS.md)). Differences in Resynced are from its own survey and marked **R**.

**Resynced has a second eye since 2026-12-28 (live, lab, r16)**, with faults; see "Playable on the Odyssey 3D". Shadows has none yet. Mirage has one (live), through Bifrost; what it taught is in the design below.
Shadows has not shown a picture in the lab: it quit right after its licence token (live, r1 and r2, 27 December). Quiver has fixed that since; it hasn't been started in the lab again, so Resynced goes first. What carries over is in [SHADOWS.md](SHADOWS.md#the-second-eye-what-carries-over-from-resynced-static-2026-12-29). **Captured** means seen in the one frame the probe logged in Resynced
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
| One acceleration structure build in this frame, top level, 76 instances copied from the CPU's memory. **Not one a frame:** seven frames of r11 trace rays and build nothing | captured |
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
| Water, particles, hair, skinning, wind, snow | Own drawing | Simulation; skinning only with a condition ("Sharing work between the eyes") |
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

Written on 2026-12-27, before any of it was built, and corrected since. Milestones 1 to 3 pass in a test program, none of it ran in a game: see "Where it stands" below. It is Route B for Resynced and Shadows, with what Mirage's second eye showed. Counts are from Resynced's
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
- *Resynced (captured, all nine frames of r5 and r11 with work in them):* two small buffers no shader writes, a constant block (R301, 112 bytes, in about 290 tables) and
  R303 (1,164 bytes), are **read and then filled anew from GPU-written ones in the same list**, every frame. Shared, the right eye would read this frame's
  values where the left one read the last frame's, and the halves would differ without a separation. So a buffer of up to 16 MB that is filled from what the
  GPU writes, or from a visibility query, gets a copy too. Textures don't: see the terrain atlases under "Resynced's calls".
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
- Buffer addresses are looked up in a table by 64 KB page, so readers never wait and a new buffer costs only its own pages. (The first version replaced a sorted table as a whole each time.)
- List state is a plain structure per list. Only one thread records a list at a time.
- Per descriptor only a constant view's address and size are kept, in a flat array per heap, copied along with the descriptors.
- **Budget (judgement):** 0.2 microseconds of our own work per repeated call, 2.3 ms for this frame over all threads. The driver's own work for the second list comes on top.
- **Submission (judgement): at most 0.44 ms a frame, 2 % of 22.2 ms.** It has its own limit because one thread does it while everything after it waits.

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
| 3 | The same program with this frame's mix of calls, 95 lists | Our work is at most 0.2 microseconds per repeated call, 8 threads take at most a quarter of one thread's time, and submission at most 0.44 ms | a global lock is put around the lookups; the constants are left to one thread | No game run in 3D: it would repeat Mirage's slowness |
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

**Milestones 1 to 3 pass offline** (measured 2026-12-27, laptop, RTX 5070, vkd3d-proton under Wine). In Resynced it has run once (r16, below): milestone 4's strict test failed, milestone 5 was tried by eye, and milestone 1's test in the game is still open.

**Changed after those tests** (2026-12-28): the copy's own texture states are followed (a restart of the right eye began from the states the copies were made in, not those they had); a wait that runs out of time gives nothing back, and 3D goes off if the left eye's contents weren't copied in 5 s; our copies of the picture hold what they read, and are waited for before the swapchain changes its size; a list's scratch memory for the counts stays until its allocator starts again; nothing of ours is given back at the end of the process.
**On an AMD card the right eye was wrong until then**: buffers were looked up by 47 bits of their address, and AMD's driver on Linux gives addresses above that, so no buffer was found. The right eye traced the rays of the frame in which 3D came on, and shared every buffer that is bound by address. Now both eyes are right there too.
Run since (measured 2026-12-28, laptop, `tools/lab/eyes-test picture`): passes on the software driver with all runs that must fail, and once on the laptop's AMD GPU (Radeon 890M) without those. **Not run on an NVIDIA card since the changes.** The `load` half wasn't repeated either, so the costs below are from before.
The build is `anvil12-eyes`. It switches itself on only inside its test program, or in Black Flag Resynced if the lab's run folder is set. Run the tests with `scripts/fetch-dxc`,
`cmake --build build --target anvil12-eyes anvil12-eyes-test`, then `tools/lab/eyes-test [picture|load]`. It runs on lavapipe, a software driver, unless `GPU=amd` or `GPU=nvidia` is set, and a card is refused until the same programs have passed in software.
On a card it takes the lab's GPU lock, reads the kernel's log after every program and stops at the first fault (`tools/lab/gpu-guard`).

**The picture** (milestones 1 and 2, 200 frames a run):

- 3D off, and the left eye in 3D: the same picture as without the base, to the bit. At zero separation both eyes are equal in every frame with 3D on (194 of 194).
- At 0.1 m the right eye against a camera that really stands there: at most 7 of 230,400 pixels differ, by 1 of 255. "Equal" allows 50 pixels and 3 of 255, for rounding.
- Switched on while it runs: equal in 156 of 156 frames; at 0.1 m as above. Off and on a second time: no pixel differs. With too little memory it refuses, and the left picture doesn't change.
- Every switched-off part is noticed: reserved, placed and committed copies, constants, predication, queries, indirect arguments, buffers filled by a copy, the contents at
  the switch, a missing row, and a moved leftover row. The buffers filled by a copy show at zero separation only (4 of 194 frames equal); at 0.1 m 20 pixels differ, which passes as rounding by their
  number but not by their size (24 of 255). Since 29 December 2026 acceleration structures have no copy ("Ray tracing for both eyes").
- Other swapchain buffers while the pictures are being copied, and new buffers that start the right eye again in frames 101 and 131: the eyes stay equal. The versions before 2026-12-28 fail here in software:
  Khronos's validation layer reports a texture in the wrong layout at each of the three restarts (none now), and 0 of 2 pictures were held (2 now). vkd3d-proton's swapchain waits for the queue by itself, so the missing wait did no visible harm there.
- A list that is begun again with another allocator, never sent and released while its first run is still going: what it used stays with the first allocator (the version of milestone 4, `e4668ba8264f`, gives it up; vkd3d-proton then keeps it by itself, so no harm showed).
- The second queue held back by 60 ms after every frame (late in 186 of 200 frames on the AMD GPU, in 5 in software, where a frame takes longer): same pictures, and vkd3d-proton reports no allocator that is reset or released too early.
- What `show` puts on the screen was not looked at, only that it doesn't disturb the eyes.

**The cost** (milestones 1 and 3): 13,479 calls (this frame's 11,597 and the state calls around them) on 95 lists, and 35,340 descriptors. "Ours" is without what the driver needs for one or two lists:

| | 1 thread | 8 threads | Limit |
|---|---|---|---|
| 3D off, ours per call | 7 ns | 8 ns | 33 ns, which is 2 % of 22.2 ms over all calls |
| 3D off, calls and descriptors, elapsed | 0.42 ms (0.47 in the run before) | 0.03 ms | 0.44 ms on 8 threads |
| 3D, ours per call | 40 ns | 72 ns | 200 ns |
| 3D, ours per descriptor | 18 ns | 40 ns | 200 ns |
| 3D, recording both eyes, elapsed | 4.97 ms | 0.94 ms, 5.3 times as fast | at least 4 times as fast |
| Submission in 3D | 0.31 ms | 0.30 ms | 0.44 ms |
| Must fail: constants left to one thread, submission | 0.62 ms | 0.57 ms | 0.44 ms |
| Must fail: 1 microsecond added, 3D | 1,139 ns | 1,079 ns | 200 ns |
| Must fail: one lock for everything, 3D | 55 ns | 4,008 ns | 200 ns |

- "Ours" is a difference between runs, so it is good to a few tens of nanoseconds. With one thread, 3D off is at the limit. Only the game's frame time can settle milestone 1.
- **How submission got cheaper.** The test now writes new constants every frame; before, they never changed, and the base could skip most of the work. Measured that way it took 1.1 to 1.2 ms. Looking for
  the camera only where a listed row can start, not in the whole block, brought it to 0.5 ms. Three helper threads that share the blocks brought it to 0.3. With `check=1` the
  whole block is still searched and both results compared: no difference in the test.
- In the game each block may take longer to read: that depends on where the driver puts the game's buffer. The base logs the buffer's kind, and every 512 frames what finding, reading and moving
  took. If reading turns out to be the larger part, more helpers are the first thing to try.
- The first versions of this test failed its own limit for 8 threads. They started new threads in every frame, and a compiler was running beside them. The program without the base didn't
  get faster with 8 threads either. Now the threads stay, all variants take turns within a frame, and the quietest tenth of the frames of two runs counts.
- A counter for "log this once" was shared by all threads and cost about 250 ns a call with eight of them, and 20 to 35 with one. Found with `anvil12-cost-test`, fixed.

### Milestone 4: before the first launch

**The switch.** `anvil12-eyes.ini` beside the DLL, section `[eyes]`, read again every 16 frames when it has changed. `anvil12-rows.txt` belongs beside it.

| Key | Default | |
|---|---|---|
| `enabled` | 0 | the hooks; read once, at the start |
| `stereo` | 0 | 3D. Can be switched in the world |
| `distance` | 0 | metres |
| `groups` | `main` | which groups of `anvil12-rows.txt` move, as `main,cull`; `none` moves nothing. Live, like `distance` |
| `after` | 300 | frames before 3D may come on |
| `compare` | 0 | every so many frames both pictures are compared, and the log says how many pixels differ and where |
| `record` | 0 | a new number writes down one frame: see below |
| `save` | 0 | a new number saves both pictures as `eyes-<frame>-left.ppm` and `-right.ppm` in the run folder |
| `show` | left | `right`; `middles`: the middle half of each eye side by side; `sbs`: both eyes, half the width each, for a display that splits the picture; `diff` |
| `convergence` | 0 | metres to the screen. 0: the eyes look in parallel and the horizon lies on it. Needs `dlss=1` and DLSS |
| `swap`, `cursor` | 0, `depth` | with `show=sbs`: the eyes change sides; `system` leaves the mouse pointer to the system |
| `dlss` | 0 | 1 gives the right eye a DLSS of its own (read once) |
| `spare_video`, `spare_system` | 1, 6 | GiB that must stay free, else 3D is refused |
| `helpers` | 5 | threads that share the work at a submission (read once) |
| `readers` | all | how many of the helpers may read the game's constants at a time. Live, to compare in one start |
| `batch` | 16 | blocks a thread takes at a time when it reads them. Live: 1, 2, 16, 64 |
| `lamplight` | 0 | 1: the right eye's lamps and their shadow matrices are moved to its camera. Live, meant to be on together with the group `lamps` |
| `tails` | 0 | 1: the GPU copies the part of each constant block that no rule in use can move, and the CPU reads only the rest. Live |
| `cached` | 0 | the exact size in bytes of a game heap for constants that the CPU should be able to read quickly (read once); see "Submission" below |
| `report` | 512 | frames between two lines of figures in the log |
| `shaders` | 0 | 1 writes the shaders of G-buffer pipelines without a name to `shaders/` in the run folder (read once). Game assets: never commit or publish them |
| `check` | 0 | name rows that hold the camera and aren't listed (slow; read once) |
| `off`, `fault`, `from_start` | none | for tests that must fail, and for the test program (read once) |

**Groups and coordinates.** Both are the view build's (docs/ANVIL12_VIEW.md) and share its code in `anvil12_rows.cpp`; without the key only `main` moves. Distance and groups are read from
the file at once and published together, and a frame takes them once, before its first submission; the log names the frame and both ("from frame N on"). After a change every block is written again when it is
next used. A block may be bound again later in the frame by a shader with rules of its own, which can't be known before, and the GPU may be reading what was submitted. So then rows are only added:
no byte that an earlier submission's shaders move, or that the game left alone, is written again. If a moved value can't be a coordinate, before or after,
the right eye gets the whole block as the game wrote it, or, if it was submitted already, stays without the rows that came now, and the log names row, values and shader (the first 32). While `distance` isn't 0, the log says every 512 frames how many blocks each group moved
how many were left alone, and to how many rows were added after their first use. Tested offline with `tools/lab/eyes-test picture` (28 December, in software and on the AMD GPU): a group switched off and on while it runs, a block with a value that is
no coordinate, and `unsure` with and without being named. Each has a picture that must differ and, except the block left alone, one that must be equal. Also: the settings file replaced every 16 frames while a second thread submits (every change in the log must be a pair that was written, and at most one a frame),
and a frame whose last submission brings a rule that is refused for a block that the GPU hasn't read yet. Both have a deliberate fault that the test must notice, in software only. Not yet run in a game.

Switched on, the base works out what the copies need, logs free video and system memory, and refuses if too little would stay free. Then it makes the copies, records both eyes until a
whole frame has second lists only (the right ones aren't submitted yet), waits for the GPU, copies the left eye's contents over, and starts. Memory is logged before, with the copies, in 3D and after.
Each refusal says why in the log.

**Resynced's calls** (captured: the nine frames of r5 and r11 with work in them; r11's frame 5 has none). "Twice" means once per eye, each on its own copies:

| Call | A frame | What happens |
|---|---|---|
| Draws, dispatches, `ExecuteIndirect`, state, tables, clears, discards | most | twice |
| Barriers, 513 aliasing ones among them | 4,413 | twice, except on shared resources |
| Copies into something with a copy | about 150 | twice; from upload memory both read the same source |
| Copies into memory the CPU reads | 11 | once, the left eye's |
| Copies into four terrain atlases (8,448 x 8,448) from GPU-written textures | 0 to 40 | **once, the left eye's.** They don't depend on the view (inferred). When pages stream in, the right eye can see one a moment early. None while the camera stood still |
| Copies into other shared memory, from upload memory | about 9 | once |
| Buffers filled from GPU-written ones | 2, sometimes 4 | twice, since they have copies |
| Predication | 8 to 12 | twice, each on its own buffer |
| Visibility queries | 9 or 10 | twice; the CPU gets the sum, a GPU buffer its own eye's count |
| Timestamps, `WriteBufferImmediate` | 10; 466 to 534 | once |
| Building the top acceleration structure, with ray tracing | 0 or 1 | **once, the left eye's**, and both eyes trace it ("Ray tracing for both eyes") |
| `UpdateTileMappings` | seen while loading | once. The copies are ordinary buffers of the full size |
| The compute queue's 11 lists | 1 submission | twice; they are empty in all nine frames |
| Frame generation's two queues (priority 100) | at 2x | once, and **3D is refused** or goes off |
| DLSS, through vkd3d's own extension | 1 | once, and **3D is refused** if it drew in the last 30 frames. That this is noticed is untested: the test has no DLSS |
| Pipelines from a library, constants in custom heaps | all | followed. Both were gaps: without the second, the right eye's camera would never have moved, and zero separation would not have shown it |

Known, but never captured, so only named in the log: enhanced barriers, `CopyTiles`, `AtomicCopyBuffer`, meta commands, work graphs, reserved textures the GPU writes, and the newer calls that make resources and heaps.

**What could hang the GPU:**

| Risk | What stands against it |
|---|---|
| A row that isn't a camera is moved and sets a loop's length. Probably what hung r8 (inferred; the cause isn't known) | Zero separation first: nothing is moved. Then only listed rows, after Resynced's own agent has tried them |
| Loops driven by what earlier frames left (the water's tree, splashes): the right eye starts from the wrong contents | The left eye's contents are copied at the switch. Resources whose memory another one has now are left out and counted in the log. **Who has it is known by use:** the last one with a barrier of its own, a discard, a clear or a copy into it, because Resynced's aliasing barriers name nobody (captured). Until dev.4 the newest one counted, which in two captured frames was wrong for 101 of 174 and 133 of 143; now for 2 and 8, small buffers and compute results without any of these (calculated from r11's captures). Tested in software: two textures in one memory, the older one written last. Not seen in the game. **Open for Shadows:** a render pass that begins with a clear or a discard, and a resolve into a texture that begins there, don't count as a use yet. The log names each square depth map that is left out |
| Contents copied while another thread frees or streams resources | No hook of ours runs meanwhile and the GPU is idle. Switch while standing still, in photo mode |
| Ray tracing on: the right eye traces against a structure that was never built | Ray tracing off in milestone 4 |
| Two shader-visible heaps of a million descriptors in use at once, one per eye | Offline only with small ones. **Untested at this size** |
| Culling and argument buffers disagree between the eyes (`CullInstancesBinary*`, row 130, unresolved) | Zero separation can't show it. Stays open for milestone 5 |

**Order in the game**, only after a go, and after the careful move by Resynced's own agent:

1. The game without the DLL, then `enabled=1 stereo=0`, then without it again: frame time at the same spot under `quiver lab gpu`. At most 2 % longer closes milestone 1. The first and last run show how much two equal runs differ.
2. Ray tracing off, frame generation off, the game's own anti-aliasing instead of DLSS, photo mode, standing still. `stereo=1 distance=0 compare=20`. Read the memory lines first.
3. "Both eyes are equal" in 50 comparisons, at the places milestone 4 names. If not, the log says where they differ; `save` keeps both pictures.
4. `stereo=0`: the copies go, and memory is back where it was.
5. The run that must fail: `off=reserved`, from a new start.

**Host memory, in every step.** The base logs free system memory as the game sees it. So `MemAvailable` of the lab machine is read as well: before the launch, in the world with 3D off, with the
copies, in 3D, and after `stereo=0`. A guard beside the run reads it every 5 seconds and takes the instance down below 3 GiB, or below 6 GiB four times in a row. If the
host has less left than the game's figure says, the host's counts, and `spare_system` is raised by the difference before 3D goes on.

Stop at the first lost device, protection message or refusal, and report it.

### What could still sink it

- Culling on the CPU for the game's own view. The right eye then misses a strip at the picture's edge. Bearable at first; a wider field of view for culling would solve it, and we haven't looked for a way.
- Memory: the game used 6.4 GB in this frame, and the copies add up to 1.6 to 2.9 GB (estimate from the capture; the base logs its own figure). An 8 GB card can't hold that.
- Resource calls of newer interfaces that the captured frames didn't show. The base counts unknown calls, by rule 4.

### The build after r16

Built 2026-12-28, not yet run in a game. What each group should cure is in "Playable on the Odyssey 3D".

- **New groups for Resynced** in `tools/probe/view-rows/resynced.txt`, all off until named in `groups`: `mvpnow` and `mvpbefore` (the compute pass that makes two matrices for each object; its result has a copy for each eye),
  `before`, `lamps` and `particles`. *Live in the view build (r18, DLL 09b50d9f, one picture, not this build):* `mvpbefore` takes the smear off ropes and beams at 0.5 m; `mvpnow` and `before` change nothing visible.
  Use `groups=main,mvpnow,mvpbefore`; `mvpnow` goes along for consistency. At 0.5 m pieces of the cloth on the rail were missing in every setting, not seen at 0.1 m; culling with the unmoved view is a guess.
- **The clip-space rule.** `c0` in the rows column says that a matrix to clip space starts at row 0, whatever object it carries. The right eye gets `P00 * distance` off the last number of its first row. A matrix that isn't one, or with a number that isn't finite,
  is left alone and the log says so once a group. A row that the camera search has already moved isn't moved again. `unnamed@26,54` chooses pipelines without a name by the formats of their targets. The view build skips clip rules.
- **A new distance or new groups while 3D runs** now wait until the GPU has finished everything, between two frames. If it doesn't finish within 100 ms, the old ones stay and it is tried again 16 frames later. This replaces "rows are only added" for live changes;
  within a frame a block that was submitted still only gets rows added.
- **`record`** writes for one frame: the motion texture of both eyes after each time the G-buffer was drawn (raw, `eyes-<frame>-motion-left-<size>.rgba`), with count, place and size of the largest difference in the log; and `eyes-<frame>-blocks.txt`, the main camera's
  block and `b0/space4` of G-buffer draws and of `ClusteredDecalsCull*`, as each eye gets them. At most 96 blocks and 24 textures. The log names the distance and groups of that frame, and counts the pixels that are still in the left eye and move in the right one: the measure
  while the camera stands. Resynced never clears this texture (*captured*), so pixels that nothing was drawn on hold leftovers.
- **The log** names, once each and at most 48 times, what only the left eye's copy fills, with name, size and format. A compared pair with pixels that differ by more than 10 gives their number, box and worst pixel, and the first such pair at distance 0 is saved.
  A listed field that is only partly inside its block is named too.

**Submission.** The test now has more of the game in it: 1,614 blocks a frame with the captured sizes, 6,610 uses (about 7,750 in the game), and 1,051 blocks that change. *Measured 2026-12-28* on the laptop, idle but for the test, software driver, `ONLY=... tools/lab/eyes-test load`, the quickest of 16 stretches of 60 frames or more:

| Microseconds a frame | Find | Read | Move and write | Together |
|---|---|---|---|---|
| The build before (`2497dd13`), 3 helpers | 192 | 209 | 166 | 567 |
| This build, 5 helpers | 86 | 194 | 114 | 394 |
| The same with `cached` | 84 | 129 | 112 | 325 |

- Finding is now shared by the helpers too, without a lock: each address belongs to one of eight parts, and each part to one thread at a time. The helpers stay awake from the start of a submission to its end.
- **This doesn't show that the game gets under 0.44 ms.** Resynced keeps its constants in the graphics card's own memory (*live*, its log: heap type 4, page 2, pool 2, 45,088,768 bytes), where a read by the CPU crosses the bus. The test's memory is ordinary. In the game reading took 1.1 ms,
  and nearly half of the bytes are the main camera's own blocks, which have to be read. My estimate is that more threads alone won't be enough.
- **`cached=45088768`** makes the game's heap of exactly that size in ordinary memory that the CPU reads quickly. The GPU then reads the left eye's constants across the bus, as it does the right eye's today. It changes a heap of the game, and the game would be told the changed properties if it asked,
  so it is off, waits for the review, and has never run in a game. If the driver refuses, the game's own request is made.
- The test's limit of 200 ns a call on eight threads fails on the laptop, with this build and with the one before.

### DLSS and the monitor (P5, P6)

Built 2026-12-28 after that, off by default, not yet run in a game or with NVIDIA's DLSS.

- **DLSS, `dlss=1`** (`anvil12_eyes_dlss.cpp`): as in Fanous, below Streamline at `_nvngx.dll`'s exports. The right eye's feature is made on its own list in the first frame that is submitted for both eyes, from the values the game made its own from.
  It is evaluated with the right eye's textures and everything else as the game set it. Its history begins anew when it is made, after a frame without it, and after a change of distance or groups; when the game resets its own, both do.
  What NGX makes or records gets no copies. If the right eye's can't be made or evaluated, 3D goes off and the log says why. Without the key 3D is refused while DLSS draws, as before. Ray Reconstruction isn't followed.
- **Screen distance, `convergence`:** straight after both evaluations each picture is copied sideways by whole pixels, the left eye's to the left and the right eye's to the right, and the empty columns become black. *Captured (r5):* DLSS writes R453 at 1920x1080 and only full-size and interface
  draws come after it, so the HUD should stay at the screen (inferred). Without DLSS it does nothing yet.
- **Side by side, `show=sbs`** (`anvil12_eyes_output.cpp`): each eye is squeezed to half the width in the game's own back buffer, with Fanous's drawing. When the window shows a pair is decided by Origins' `show_gate.h`: the window gets the tag `stereo-hsbs`, and the pair appears once the compositor splits it.
  Where no compositor can say, the setting decides. For the Odyssey 3D the game has to draw 3840x2160.
- **`[stereo]`** in the same file takes the shared names: `mode` (`off`, `auto`, `sbs`), `separation` (millimetres from the middle, so 32.5 is 0.065 m), `convergence`, `swap`, `show`, `cursor`. A key in `[eyes]` goes before. `auto` means 3D if Quiver started the game for a 3D display.
  The left eye stays at the game's camera; in Origins both move.
- *Tested offline* with `eyes-test picture`, in software and once on the laptop's AMD card (18:50:33–18:55:37, no fault in the kernel's log): a stand-in for NGX that blends each picture with its last result. The right eye's result is that of a camera beside the left one; a shared history is noticed; switching off and on; both shifts by exactly 11 pixels; both halves of the shown picture; the swap;
  `mode=auto` with three kinds of start; new swapchain buffers; Khronos's validation layer finds no wrong texture state.
- *Not tested:* NVIDIA's DLSS, the window tag with a compositor, HDR, the pointer, full width for a stream (it gets half).

### Third build: the slow reads, hair, Quiver's notice

Built 2026-12-28 after r19. New parts are off by default, except the first two and Quiver's notice. `eyes-test picture` passes in software and once on the laptop's AMD card (19:33:43 to 19:40:12, no fault in the kernel's log). It has not run in the game, on an NVIDIA card or with NVIDIA's DLSS.

- **Reading a block whole, then comparing it.** r19's build compared after each 64 bytes that it read.
- **One memory fence for each thread's share** instead of one per block.
- **`tails=1`** (can be switched while the game runs): the CPU reads and writes only the start of a block, as far as a rule that is on can move something. The GPU copies the rest from the game's block to the right eye's, in a small list of ours at the head of the same submission.
  *Counted in three captured frames:* with `main,mvpnow,mvpbefore,particles,lamps,mphdepth,passdepth` that is 336 to 343 KB in 311 to 326 blocks, of 2.4 MB in about 1,820. The game's heaps stay as they are. The right eye's copy now lies in the same kind of memory as the game's, 43 MiB of the card's own instead of the system's.
  - The GPU may still be about to copy a block when a shader with a rule for more of it comes along. Then that rule waits, and from the next frame on such blocks are read further at once. The log counts it ("came too late"). Each queue makes its own copies, and lists of another thread on the same queue wait their turn.
  - *Tested in software:* the pictures are those without `tails`, to the bit; with a second queue that is held back; switched on and off while running; with groups switched; with a rule that joins late; Khronos's validation layer has nothing to say about the copies. With the copies left out the test fails. When the list can't be made the CPU copies: tested since the fourth build.
  - *Measured in software on the laptop,* where memory is ordinary, so only the overhead shows: finding, reading and moving together 0.35 ms a frame with it and 0.41 without. Listing the copies takes 0.16 ms of one thread, while the others read.
- **Why the reads were slow (corrected 2026-12-28):** r19's threads took 2 blocks at a time, r16's 16. The first version of this text blamed the comparison after each line; the figures from the RTX 5090 (P4 below) show that it matters little there. This build's threads took one at a time; the fourth takes 16.
  **The batch was not the main cause after all** (*live, r20, 29 December 2026, RTX 5090, 1920x1080, fourth build 3f2c07d9, one place, standing still, DLSS in both eyes*): reading 1,613 blocks takes 0.90 ms a frame at 1 and at 2 at a time, and 0.83 ms at 16, with 62.2 pairs a second in all three. r19 took 3.1 ms for 2,145 blocks: 1.45 us a block against 0.51 to 0.56 now. So most of the gain comes from the rest of the fourth build. Which part of it, nobody has separated; the place and the number of blocks differ too. With `tails=1`, measured elsewhere in the same run, reading takes 0.23 ms and listing the GPU's copies 0.15.
  *Measured on the laptop's write-combined memory, without any GPU work:* r19's loop takes 2.2 times as long as r16's on one thread and 1.2 times on six. The game showed 3 times.
  The offline test had missed it because its constants lay in the system's memory. It now takes the card's own where there is one; the laptop has none.
- **`readers=N`** (live): how many helpers read at a time. The log now has submissions a frame, the bytes and time of reads with helpers and by one thread, and the GPU's copies.
- **`hairlight`, `hairmask`:** a new kind of rule, `r22-85`: rows of matrices that take a place relative to the camera. Each row's w gets (x, y, z) . right * distance.
  *Checked (static):* all 48 lighting shaders and 36 of the 48 mask shaders in the bank read these rows as matrices of four; the other 12 don't read them. In the 24 of each kind whose sums I followed, a row's result is x*px + y*py + z*pz + w. In the lighting the place is the strand's minus row 0 of the main block, which we move to the right, so the sum has to grow by that amount; in the masks it comes from the depth picture, relative to the moved camera, with the same sign.
  *Captured:* the three blocks are bound with the expected sizes. The captures don't hold these rows' values, so the numbers weren't checked; `record=` now writes the lighting's block for both eyes. The offline test asks a map from both eyes and notices when the rule is off.
- **`mphdepth`, `passdepth`** come with the rule list and can be switched live. What culling writes, and the depth pyramids it asks, are written by the GPU and so have a copy for the right eye. r19's log names what only the left eye fills: copies into large texture atlases and one of about 1 MB into a buffer; none is known to be culling's.
- **The right eye's DLSS history** begins anew only if the left eye's was evaluated without it. Before, a game that records one frame ahead could have reset it again and again. The memory check now counts the right eye's DLSS.
- **Quiver is told the layout and why it is flat,** through the SDK as in Origins: `hsbs`, or `mono` with a code and a sentence. *Tested* with a stand-in for Quiver's end of the pipe, not with Quiver.

| 3D is flat because | Code | Sentence | Tried again |
|---|---|---|---|
| it is switched off, or not ready yet | `off`, `not-ready` | none | - |
| the game's frame generation draws (since the mod's build) | `frame-generation` | yes | 30 frames after it stops, at the earliest 60 after the refusal |
| its ray tracing is on (since the mod's build) | `ray-tracing` | yes | "The mod Sternlight" below |
| another upscaler draws, also one that begins in 3D (since dev.2) | `upscaler` | yes | after 600 frames; after three times when it is switched |
| the window is where no pair can be shown (since dev.2) | as the display says | as in Origins | when it could be shown |
| lists from before the switch keep coming | `not-ready` | none | after 600 frames, twice; then `failed` with a sentence, until it is switched |
| there isn't enough memory | `memory` | yes | when it is switched |
| the copies, the pair's picture or the right eye's DLSS fail | `failed` | yes | when it is switched |

Each sentence says how 3D comes back. A sentence is sent only after its reason has lasted 5 s. If nobody asked for 3D, nothing is said.

### Fourth build: reading in batches, lamps, two groups

Built 2026-12-28. Everything that changes the picture is off by default. It has not run in the game, on an NVIDIA card or with NVIDIA's DLSS.
`eyes-test picture` passes in software and once on the laptop's AMD card (20:04:33 to 20:11:24, no fault in the kernel's log; of the new parts only the lamps, moved and at distance 0, ran there; the fallback of `tails`, the refusals and the runs that must fail are software only), `probe-test` in software. DLL `3f2c07d9`.

- **`batch=16`** (live): blocks a thread takes at a time. The loads stay 16 bytes wide, nothing is compared while reading, and there is one fence for each thread's share. All of that is one function and one key. The blocks are read in the order of their addresses, which is a guess and not measured.
- **`tails` without its list (tested):** when the list for the GPU's copies can't be made the CPU copies the rest, and the log says so. *Tested in software:* always, and by turns every 16 frames; both give the pictures without `tails`, to the bit.
- **Overlapping views** would let the GPU's copy of one block go over the moved rows of the next. None were found in five captured frames; the log now notes one.
- **`lamplight=1`** (live, with the group `lamps`): the right eye's copies of the lamps' places and shadow matrices come from changed records, as in the table of [ANVIL12_VIEW.md](ANVIL12_VIEW.md), "Lamps light the right eye".
  - *Inferred, from sizes in the captures:* which copies these are. So all of this has to be true, else the records go over unchanged and the log says why: the targets have exactly 49,152 and 380,928 bytes and are filled from their start; both copies come from the same upload memory, for the same number of lamps, one right behind the other, at multiples of 256; every number to be changed is a plausible one. Each pair is looked at by itself.
    *Checked against 16 captured frames:* it finds one pair in four, two in nine, no such copies in three, and nothing that isn't part of a pair.
  - All nine frames with two pairs have ray tracing on. The second pair is the lights of what the rays hit, and it moves too (29 December 2026, "Ray tracing for both eyes"). Until then a frame with two pairs moved nothing.
  - *Tested in software:* five lamps in records of the game's layout, each row and plane with a part in the picture. The right eye is that of a camera beside the left one, also when it is switched on while running. With it off, or with one row, one plane or the places left out, the test fails. A record with a number that is none is left alone.
  - **The lamps get their own frame's camera** (*captured, static*). In all 13 captured frames with such copies they are in the submission that also holds all 200 to 216 blocks of the main view's size, and no earlier submission of the frame has one.
    The DLL reads all blocks of a submission before it moves anything, so a turn doesn't give lamps the last frame's direction, although their copies come first in the list. If a frame were ever split differently, they would get it; nothing in the log would say so.
- **Group `tiles`:** the rule for `DeferredLightingTilingClassifier*` alone, taken out of `light`. It is the candidate for the dark squares.
- **Group `debris`:** rows 9 and 13 of `b0/space4` for one solid draw without a name, chosen by its shader's digest. *Captured:* it draws into the G-buffer in a pass of its own, 2 to 8 times a frame, and its matrix carries an object, so neither `main` nor the search moves it. It isn't the only such draw, as this page said until dev.8: see "Cannonballs and gulls". Its matrices are those of transparent particle draws of the same frame.
  **That it is the dark flying debris is inferred, and one thing doesn't fit:** it has the motion target bound, but at the chips' pixels r19's motion texture holds what is around them. In two captures it doesn't occur. The rule takes this shader out of the group `materials`.
- **3D that can't start is given up after three attempts.** Each made all copies again (197 ms in r19), about every 10 s. Switching it off and on starts anew. *Tested in software.*

### Both eyes half the distance from the camera (design, not built)

Today the left eye stands at the game's camera and the right one the whole distance beside it. Origins puts each eye 32.5 mm from the middle.

**It is possible.** The left eye's lists are the game's own, and they read the game's own blocks, so there are two ways:

1. **The left eye gets moved copies too.** A second buffer beside the right eye's, a second descriptor heap with the same content except for the constants, and the game's own list has to bind that heap and its tables instead of the game's. All rules are applied twice, with minus and plus half the distance.
2. **The moved rows are written into the game's blocks.** No heap and no table changes. But a block that stays for several frames would have to be written while the GPU may read it, which is forbidden here, and the game's next partial write would mix with ours. Not recommended.

| Cost of way 1 | Estimate |
|---|---|
| Reading the constants | none: the same bytes serve both |
| Moving and writing | twice today's 0.11 ms a frame (measured, r19), on several threads |
| The GPU's copies with `tails` | twice |
| Memory | 43 MiB more for constants, and one more descriptor heap for each of the game's |
| Work for each recorded call | one more lookup and call for each table and heap on the left list; not measured |
| Safety | the left eye is no longer the game's own picture. "The left eye is equal to the bit" stops being a test at any distance but 0 |

**What it brings:** the CPU culls for the game's camera, so today the right eye lacks a strip as wide as the whole distance at its right edge; then each eye would lack half of it on its own outer side. The crosshair would point between the eyes instead of from the left one. **What it doesn't bring:** rows that no rule reaches are wrong by half as much, but in both eyes.

**Recommendation: not now.** At 65 mm the strip is one or two hundredths of the picture's width at 3 m, the depth is the same, and the unmoved left eye is what every check stands on. Decide it after the person has seen P6 on the monitor.

### Menus, map, loading, cutscenes (P7)

**Known.** All captures show the world of one scene on a ship; none has a menu, map, film or loading screen. Screenshots of r14 show what comes before the world: the logo, message boxes on black, the Animus menu with a figure in 3D, a loading screen with Edward standing in a 3D space, a long black "Connecting online", and an animation.
*Live:* in the world compass and quest marker sit at the screen's depth (r16). r19 loaded once with 3D off. No load has ever run with 3D on.

**Rule: the window's layout never depends on the content.** The pair stays while 3D is on. Where nothing in the picture moves with the camera both halves are the same, which looks flat, at the screen. That needs no detection and no flicker of the monitor's mode.

| | What must happen | How it does | Unknown |
|---|---|---|---|
| Menu over the world | the world behind it keeps its depth, text at the screen | the interface is drawn after the shift | whether the blurred background is made for each eye |
| Full-screen menu, shop, map | flat at the screen; a 3D figure may have depth | no main camera in its blocks: nothing moves. A figure drawn with one moves | whether DLSS draws there. If it does, and the page is in its picture, the page is shifted too: it then lies behind the screen, by the same amount everywhere |
| Loading screen | the pair stays; the figure may have depth | new buffers start the right eye again: until then both halves show the left eye's picture. Five such starts are allowed; the count begins anew after 600 quiet frames | how many a load needs. When they are used up, new buffers are shared from then on; lists without a second one turn 3D off, and it is tried again |
| Film | flat at the screen | no DLSS, so no shift; both eyes copy the same picture | whether its texture is filled for both eyes. If not, the right half is black or old |
| Cutscene in the world | as in the world; no ghost at a cut | the game's own reset of DLSS goes to both eyes | faces close to the camera can stand far out of the screen; `convergence` is fixed |
| Leaving to the menu and loading another save | memory comes back and is taken again | the copies follow the game's resources | the memory check runs only when 3D is switched on, not when a new area needs more |

**To build only if a run shows that it is needed:** (a) if an interface page is shifted, skip the shift in frames in which no block of the main camera moved; (b) if faces stand too far out, bring the screen nearer while a cutscene runs, which needs a signal for that; (c) if a film's right half is wrong, show the left eye's picture in both halves while neither DLSS nor the main camera is seen.

#### Two starts for it (planned 2026-12-28; start A run on 2026-12-29, start B not)

**Start A was r23 and ended clean:** "What r23 showed" below. The map stays open.

**Start A** switches 3D on in the world, which has worked, and then goes through every menu with it. **Start B** has 3D on from the launch, as a player will have it, and holds the cutscene. B only if A was clean. Both: the build that r20 and r21 leave clean (`3f2c07d9` or its successor) with the
groups they leave clean, 1920x1080, DLSS Quality, ray tracing and frame generation off, `show=left`, `convergence=0`, the limits of those runs: 18 minutes, no new step after minute 14.

**How it is judged.** A lab screenshot shows the left eye only. So every page needs a pair from one frame (`save=N`), and `compare=60` runs all the time: "both eyes are equal" proves a flat page. While the right eye starts again there is no pair; take it after the next "3D is on". Five of these new starts are allowed until 600 frames pass without one; after that the log says that buffers "keep coming" and are shared, or 3D goes off (static: `anvil12_eyes_switch.cpp`). So wait 600 frames between two loads.

**Stops both starts, at any step:** an Xid; the "DX12 Error" box or a lost device; no new line in the log for 20 s; somebody plays; less than 6 GiB of system memory left; "3D refused" for memory; "that was attempt 3"; a sign-in, store or account page. **Doesn't stop, but is written down:** a wrong picture in the right eye; one "3D goes off" that comes back by itself.
If 3D goes off a second time in the same kind of step, leave that step out and go to the last one.

**Buttons** (live, r14 to r19, unless marked). World: Start opens the pause menu (Resume, Load, Options, Quit to Memories, Quit to Desktop). Main menu: **Start opens the Store and System holds "Ubisoft Connect": press neither**; the list also has other games, so look before each A. The map's button is probably View (not tried).
The opening mission has a clock: in r3 it ran out about 2.5 minutes after the world appeared. So stay in photo mode or a menu, not in the running world. Photo mode probably stops the clock: r19 stayed about five minutes, mostly in it, and no failure page came. For the pause menu it isn't known.

**Start A: menus and loads, about 13 minutes** (estimate from r14's times: 2.5 to the main menu, about 1.5 for each way out and back in)

| | Step | Must be seen in both eyes | Stops or skips |
|---|---|---|---|
| 1 | Continue with 3D off; photo mode; `on` at distance 0, then 0.065 | as in r20 | as in r20 |
| 2 | Photo mode: show and hide the panel, leave, open again | the panel at the same place in both eyes, the world with depth; no old picture after leaving | |
| 3 | Pause menu | text at the same place; the dimmed, blurred ship behind it with the depth it had, or the same blur in both | a black or old right half: note it, go on |
| 4 | Options, Video, one page down; back. Change nothing | text and the preview pictures equal. If all pixels are shifted alike, case (a) above is needed | |
| 5 | Map: View once, then look | flat and equal | nothing opens: the save is before the point where the game teaches the map ([walkthrough](https://allthings.how/assassin-s-creed-black-flag-resynced-edward-kenway-walkthrough-prologue/)). Not tested then, no second try |
| 6 | Quit to Memories: about 30 s of black, "Connecting online", an animation, Animus screen | black and text equal; the figure of Edward whole in both, flat or with depth. Log: how often the right eye started again; video memory falls | the first unload with 3D on: 10 s of rest and a look at log and kernel log before step 7 |
| 7 | At the main menu 3D off, then on | "all copies given back", then on again within 20 s | doesn't go off within 30 s: stop, don't kill the game with work on the GPU |
| 8 | Distance 0, Continue: **the first load with 3D on**, about 11 s | loading screen with Edward whole in both eyes; in the world "3D is on" again within 20 s; the pair as in step 1 at distance 0 | error box: the loss of r13 came here. It counts as "with 3D", not as "by 3D" |
| 9 | 0.065 in the world; Quit and Continue again at 0.065 | the pair as in step 1; video memory within 0.5 GiB of the first time (my limit) | memory grows by the size of the copies: they aren't given back. No third load |
| 10 | If before minute 12: pause menu, Load, the same save | as in 9 | |
| 11 | 3D off, `finish` | memory as before 3D, but for what DLSS keeps | |

**Start B: the package itself, 3D from the launch, a cutscene, the benchmark, about 13 minutes** (estimate from r23's times; changed on 29 December 2026. **r24 ended in step 3:** the right eye stood still, see "What r24 showed". To be repeated with the fix)

It runs what the person would get: `sternlight-0.1.0-dev.5`, which is dev.4 with two repairs in the second eye (where the right eye's views are written when descriptor heaps' ranges overlap, and who has shared memory when the right eye starts). Its own DLL, ini and row list are copied into the lab's clone, with `mode=auto` and the display variables that Quiver sets for "Play on" a 3D display (`QUIVER_DISPLAY_MODE=3d`, `_STEREO=hsbs`, `_SIZE`, `_EYE`, `_HZ`). Nothing else in the ini differs. The DLL has never run on an RTX 5090, so a load run of its own comes first, without the game. `PROTON_NO_NTSYNC=1` keeps the clone on fsync, as r14 to r23 were (their game logs say so): since 29 December Quiver's new lab containers have `/dev/ntsync`.

| | Step | Must be seen in both eyes | Stops or skips |
|---|---|---|---|
| 1 | The game's frame generation at 2x in the clone's ini, before the launch. Not through its menu: switching it off there crashed the unmodified game | the log says "the game asks for DLSS frame generation: it stays off" | it isn't held off, or the game asks in a way we don't follow: the run ends there |
| 2 | Launch, logos and films, the two message boxes, the Animus screen | "loaded, 3D wanted"; films equal, not black or old in the right half; 3D on at the Animus screen at the latest | 3D isn't wanted: `auto` wasn't taken, and the package has no hooks. The run ends |
| 3 | Continue, 20 s in the running world, one pair; Quit to Memories | loading screen: Edward lit alike. Written down for each pair: the frames since the right eye last began; for each new start: the square depth maps that weren't copied, as dev.5's log names them | |
| 4 | New Game, the difficulty page, hold Start. It overwrites the lab's autosave, so the fixture `opening-ship` is put back afterwards | pages equal | a question about slots or accounts: look, no blind A. r3 had no older save, so this page may be new. Hold Start only when a picture shows the difficulty page: in the main menu it opens the Store |
| 5 | **The cutscene:** begins about 20 s after that and lasts about 35 s (live, r3). A pair every 3 s, until the player has control | at rest: faces with depth, whole hair, nothing missing beside a near head. After each cut: no ghost of the last shot in one eye only. The explosion's blur on both | nothing: it can't be repeated without another New Game |
| 6 | If before minute 10: Quit to Memories; System, one down to **Benchmark**; a pair every 5 s | as the world, in places nobody has seen in 3D | the page asks for anything but a start: B. The game loses its device: nobody has run this page without our DLL, so nothing is known about whose fault it is |
| 7 | Quit to Desktop with 3D on; the fixture, the ini and lab.toml back | the process ends by itself; the autosave's checksum is the fixture's | still there after 60 s: stop |

**The steps are written** as commands of the lab script (r23 is start A, r24 start B) and were rehearsed on 2026-12-28 against a stand-in for the game: menus, loads, a new game, restored saves. The stand-in knows only what earlier runs showed; its Load page, map and benchmark are guesses. Each step refuses until somebody has looked at the picture before it, and a small program compares the two eyes of each pair: equal, all shifted alike, depth, right half black, right eye old. **New Game in start B** is allowed in the lab's clone on three conditions, which the script checks: the network setting is `quiver-only` right before the launch; the clone holds the fixture `opening-ship` before and again afterwards; the person's own saves have the same checksums before and after. No launch while a screen of the person's machine is awake. **Not covered:** 3840x2160, `show=sbs`, HDR, ray tracing, films later in the story, cutscenes by day, shops. **Afterwards:** which of (a), (b), (c) above is needed.
The order (at first with at most five starts a day; since 29 December 2026 there is no daily number, but the setup stays the same and a first refusal ends all starts): r20, r21, r22 (3840x2160, the size the person will play at), start A, P10; on the next day start B and the start for new fixtures. Where to find other places than the ship: [LAB_SAVES.md](LAB_SAVES.md), "Resynced".

#### The starts of 30 December 2026 (planned, none run)

Each on its own word from the coordinator, in this order.

**1. Start B again (r25)**, with 0.1.0-dev.6, which repairs r24's still right eye, and the game's own frame generation at **4x** in the clone's ini, which is what the person uses. All steps as in the table above, and two more:

| | Step | Must be seen | Stops |
|---|---|---|---|
| 1b | The log, right after the launch and again in the world | "NVIDIA's generator is kept off, but the finished picture comes through its queue: that is repeated for the right eye" | the line is missing in the world: the repair isn't at work. "3D goes off: the right eye's picture stands still while the left one's changes": the package has found the fault itself. It tries 3D again up to three times; this run ends at the first |
| 2b | Right after the first screens: the pairs of the films, then eight pairs about 1 s apart at the Animus screen. The game's window has six buffers with frame generation set, so at least two of eight pairs come from the same one | the right eye changes wherever the left one does | two pairs whose left halves differ and whose right ones are equal byte for byte. The run ends there. Every later set of pairs is checked too |

The check finds r24's fault in r24's own pictures: in the four pairs of its loading screen, and in those of its films and message boxes taken together. It finds none in r23's two loading screens, where the right eye was in order (measured, offline). A screen that hardly moves proves nothing, and the check says so.

**2. P10**, with the time of each pass as its last step, frame generation off. It runs with `PROTON_NO_NTSYNC=1` as well, for the same reason as r24.

**3. The lab build with frame generation in 3D (r26)**, the game's own at 4x in the ini and held off. It is F0 and F4 of the plan for frame generation in 3D, and the splash pairs. The virtual display runs at 240 Hz, because the build holds the game to the display's rate divided by the multiplier.

| | Step | Must be seen | Stops or skips |
|---|---|---|---|
| 1 | The world, photo mode, our generation off, 3D on; 0, 0.01 and 0.065 m with nine groups | as in r23 | as in r23 |
| 2 | The splashes in the running world: simulated for each eye, and once for both. Our generation stays off, so only the splashes change | spray at the same depth, and nothing hanging | takes about 55 of the mission's 120 s |
| 3 | Quit to Memories and load again, which begins the 120 s anew | the pair as before | |
| 4 | Our generation at 2x, 3x, 4x, 12 s each | the log's rate is the multiplier times the drawn pictures, within 0.15 | a wrong rate, or it doesn't come on: no higher one, and 3D goes on without it |
| 5 | With 4x: eight pairs; the pause menu; quit to the main menu; a load | the right eye changes; pages equal | 3D goes off twice in the same kind of step |
| 6 | Quit to Desktop with both on | the process ends by itself | still there after 60 s |

Our swapchain then lies under Streamline's, which has not run anywhere yet. The saved pairs are the drawn pictures, and whether the generated ones look right on the monitor a lab screenshot can't settle: the log gives their pace, and the person's eye must give the rest.

r26 runs only after a clean r25. Clean means: no Xid, no freeze, a right eye that changes, and the saves put back. A small fault in the picture doesn't block it; the coordinator decides then.

**Later, after these: one start on ntsync.** All starts so far ran on fsync, held there with `PROTON_NO_NTSYNC=1` so that they can be compared. Quiver's new containers have `/dev/ntsync`, so the person's own game will probably use it (not checked). The same package and steps as r25, without that variable, up to the running world and Quit to Desktop; the game's log must say ntsync. It shows whether the second eye, the pace and quitting are the same there.

**When the line to the lab machine drops** (it did twice on 29 December): a guard on that machine itself watches the game. It switches 3D off and takes the game down if somebody plays there, if the laptop has said nothing for 180 s, at an Xid or when memory runs low; in the last two cases at once, without 3D off. The steps wait for the line and press nothing meanwhile. Rehearsed with the stand-in for all three starts; how fast the real game switches 3D off is not known before r25.

**Rehearsed** on 2026-12-29 against the stand-in for the game, which now has a window of six buffers with a still right eye as a fault. That shows that the steps fit together and that the check stops the run. It shows nothing about Streamline, the pace of generated pictures or the splashes: there the stand-in only repeats the log's words.

### The first start with `dlss=1`

Before it: the fourth build, `enabled=1`, `dlss=1`, `stereo=0`, `distance=0`, `convergence=0`, `tails=0`, `cached` absent, groups `main,mvpbefore,mvpnow`, the game's DLSS on Quality, its frame generation and ray tracing off, 1920x1080. Stop at the first Xid, lost device or refusal of the game. Each step needs the one before.

| | Step | Must show | If not |
|---|---|---|---|
| 1 | 3D off, into the world | "the game's DLSS calls are followed"; "the game's DLSS 1280x720 -> 1920x1080"; the picture as without the DLL | without the second line stop: Streamline got its functions earlier, and 3D would be refused |
| 2 | `stereo=1`, distance 0 | the memory line, about 2.7 GiB with DLSS; "DLSS #1: left ... Success, right ... Success", history begins anew **once** | 3D goes off by itself, the log says why |
| 3 | 10 s at rest, `save` | the eyes differ by a few levels in water, sky and rain as in r16, no more; "begins anew" doesn't come again | it comes again and again: the history is lost, stop |
| 4 | 3D off, on again | the copies' memory is back to within the DLSS feature: NGX may keep that one's | |
| 5 | `batch` 16, 64, 2, back to 16, then `readers` 99, 3, 1, then `tails=1`, 20 s each, at rest | reading at or below r16's 1.1 ms with `tails=0`; well below with `tails=1`; "came too late" 0 after the first line; the picture doesn't change | `tails=0` again, and the log's new lines |
| 6 | 0.01 m, then 0.065 m, at rest and turning, `save`, `record` | the right eye as sharp as the left; motion of fixed things 0 as in r19 | |
| 7 | one at a time: `particles`, `lamps` with `lamplight=1`, `tiles`, `hairlight`, `hairmask`, `debris`, `mphdepth`, `passdepth` | rain has depth; light on the deck near a lamp shifts with the deck, and the log counts moved lamps with 0 copies left as they are; no dark squares; hair as bright as the left eye's; the dark chips shift; nothing disappears; the log counts moved blocks for each | that group off again |
| 8 | `convergence=3` | both pictures 14 or 15 pixels to the side, the HUD unmoved | |
| 9 | the game's DLSS to Performance and back | a new "the game's DLSS" line, the right eye's made anew, 3D stays on or comes back | |
| 10 | pause menu, map, quit to the menu, load, with 3D on: two starts of their own, above | the table above; a pair of each | |
| 11 | `show=sbs`, then 3840x2160 | "hsbs" in Quiver and the log, both halves; memory as below | |

Steps 1 to 7 are the ones to get through; 8, 10 and 11 can each have a start of their own. Performance numbers are taken in steps 5, 6 and 11 only, under `quiver lab gpu`.

**Memory at 3840x2160 (calculated, not measured).** From the captured heaps at 1920x1080 with DLSS Quality, 1,346 MiB: 603 grow with the size that is drawn, 12 with the output, 731 stay. The same sum met the DLL's own figure at 1080p within 2 %. DLSS itself from NVIDIA's guide (310.9.16), for its largest preset.

| MiB | Quality, 2560x1440 | The game's "Performance", 1344x756 | True Performance, 1920x1080 |
|---|---|---|---|
| Heaps | 3,190 | 1,440 | 2,140 |
| Reserved buffers | 1,206 | 1,206 | 1,206 |
| Single textures, the shown pictures, constants | 360 | 330 | 360 |
| The right eye's DLSS | 456 | 225 | 456 |
| **More for the second eye** | **5,200** | **3,200** | **4,150** |
| The whole game with it, about | 12,600 | 8,600 | 10,500 |

- The game's own "Performance" isn't NVIDIA's: *captured at 1080p (r11)* it draws 672x378, lets DLSS make 1344x756, and enlarges that itself. The middle column assumes the same at 3840x2160.
- One heap of 115 MiB holds a 2560x1440 picture at every setting captured; if it follows the output, 350 MiB more.
- Fits a card with 32 GB, or 24. With 16 GB Quality leaves little room beside a desktop. The laptop's 8 GB are too few.

## Playable on the Odyssey 3D

The goal of the next builds: Black Flag Resynced in 3D on the person's Odyssey 3D (G90XF, 3840x2160, eye-tracked), started from Quiver, with DLSS. Written 2026-12-28 after r16.

### What r16 showed

*Live and measured, 2026-12-28*, RTX 5090, 1920x1080, build `e4668ba8264f`, only the group `main` moved, ray tracing and motion blur off, the game's TAA at Quality:

- Both eyes are drawn at 0.01, 0.03 and 0.065 m, in photo mode and for about 40 s in the running game. Solid things, people and water shift with their distance, the sky doesn't. No Xid, no lost device.
- About 56 pairs a second against about 120 pictures in 2D, both in photo mode: 2.1 times the frame time. What limits it wasn't measured. 2.6 GB more video memory.
- **The strict test failed:** at distance 0 no pair was equal to the bit. Up to 3 % of the pixels differ, nearly all by 1 or 2 of 255, in sky, mist, water and rain. Cause open.
- **Our work at submission takes about 1.5 ms a frame** (0.37 finding the blocks, 1.04 reading them, 0.10 moving). The limit is 0.44 ms, and the test program needs 0.3.
- In the right eye only: rain and flying debris don't shift; edges are jagged and rope textures blurred, also at rest; lantern light has square dark patches.

**Zero separation can't find everything.** With both eyes in one place, the left eye's data in the right eye's hands looks right. A wrong history or motion vector shows only at a distance, so each step below is also judged there.

### What r20 to r22 showed

*Live and measured, 29 December 2026, 00:33 to 01:05, RTX 5090, the lab's second-eye build 3f2c07d9, on the ship in the rain, ray tracing and the game's frame generation off.* Three starts, three clean ends, no Xid. Rates are of photo mode unless it says otherwise.

| | r20 | r21 | r22 |
|---|---|---|---|
| Question | does DLSS follow, what costs time | do the five new groups do harm | the size the person will play at |
| Picture | 1920x1080, DLSS Quality from 1280x720 | the same | 3840x2160 half side by side, DLSS Performance (1344x756 to 2688x1512, the game enlarges the rest) and Quality (2560x1440) |
| Groups | `main,mvpnow,mvpbefore,particles` | one at a time, then all nine | all nine and `lamplight=1` |
| 2D | 120.3 fps | 121.2 fps | 110.3 / 99.6 fps |
| 3D, 0.065 m | 58.9 pairs (62.2 at distance 0) | | 56.4 / 50.7 pairs |
| 3D, running game | 50.6 | 49.5 | 50.8 with Performance (one stretch of 256 frames); not measured with Quality |
| Video memory in 3D | 7.6 to 7.9 GB, 2,751 MiB more than 2D | | 8,488 / 10,090 MiB, 3,114 / 3,848 more |
| Wrong motion, right eye | 0.35 % of the picture (r19: 0.8 %) | | 0.39 % |

- **DLSS follows** (r20): both evaluations succeed, and the right eye is as sharp as the left.
- **`tails=1` doesn't pay** (r20): reading falls to 0.23 ms, but the rate to 56.5 pairs, from 58.9. The picture is clean.
- **The five groups do no harm** (r21). `debris` moves pieces by about 5 pixels that stood still before. `lamps`: seven moved, none left. `tiles`: clean, but no dark square was in view, so its use isn't shown. `hairlight`, `hairmask`: clean, but the hair was already equal in that light.
- **Half side by side works** (r22): two whole halves, the HUD whole in both, `convergence` 3 and 0. 3D came on again after DLSS had changed its level in the same start. The views at the two levels differ, so the two rates aren't an exact pair.
- **Once in each start the right eye began again by itself,** for 0.14 to 0.18 s. 3D never went off by itself.
- **White splashes in one eye only,** in the running game: the part below.
- **Not tested in these three:** menus, map, loads and cutscenes in 3D (menus and loads: r23 below); frame generation with 3D; the monitor itself; a long run; the package.

**dev.3's lab build** (1dd7c4ca) passed the load test on the RTX 5090 (01:12 to 01:14): no fault, no Xid. Submission costs 0.99 and 0.90 ms more, as with 3f2c07d9 (1.00 and 0.92); the plan's limit is 0.44.

### What r23 showed

*Live and measured, 29 December 2026, 01:19 to 01:32, RTX 5090, dev.3's lab build 1dd7c4ca, on the ship in the rain, 1920x1080, DLSS Quality, ray tracing and the game's frame generation off.* What the package gives since dev.4: nine groups, `lamplight=1`, `show=sbs`, `convergence=4`, 0.065 m; also `hold_generator=1`, `tracing=0`. One start, 12 minutes, a clean end, no Xid. This was start A of "Two starts for it".

| Step with 3D on | Seen |
|---|---|
| Pause menu | text the same in both eyes, the blurred ship behind it with depth |
| Options (Video, first page) and the list of saves | the options equal to the eye in a pair (0.00 % of the picture differs clearly); the list looked at in the split picture only |
| Quit to Memories, twice | black, "Connecting online" and the animation equal; Edward on the Animus screen whole in both, with depth |
| Main menu | text and pictures equal, Edward blurred behind it with depth |
| Three loads: Continue twice, once through the pause menu | the world with depth and HUD each time, 3D on again at the first look |
| 3D off and on in the main menu | off in 0.06 s, copies made again in 0.17 s |
| Quit to Desktop | the process was gone after about 2 s, exit code 0, no crash file found |

- **3D never went off by itself.** The right eye started again seven times: at Options, at each quit to Memories, and once, twice and once in the three loads. Each time it was gone for 0.09 to 0.16 s; the window stayed split. At most two of them fell within 600 frames, and five are allowed.
- **Memory doesn't grow with the loads:** 6,757, 7,962 and 7,884 MiB of video memory in 3D right after the three loads, 7,581 before the first one.
- **Fault: the loading screen's first moment.** While Edward appears there, half of him or more is dark in the right eye, with an edge like a shadow's, and lit in the left one. In both loads whose loading screen was compared (frames 64832 and 77200), a quarter to half a second after the right eye had started again. About two seconds later both eyes were the same. The one frame whose lamps went over unmoved isn't it: that was in one of the two loads only.
  **Probable cause (not proved):** the right eye starts again with the wrong content in a lamp's shadow map. The background is equally bright in both eyes, so it isn't the exposure, and lamps were moved in practically every frame, so it isn't their records (both read from r23's pictures and log).
  - *Static:* when the right eye starts again, `copy_contents` leaves out what "shares memory that another one has now". Who has it is told by the order of creation and by aliasing barriers that name a resource. *Captured:* the game's never name one (506 of 506 and 450 of 450 in two frames). So the newest always counts as the owner.
  - *Captured, eleven frames:* 341 to 457 resources a frame are written and share memory. 71 to 133 of them wrote there last and still count as overwritten, 1 to 6 square depth maps (512 to 3184) among them. Such a map isn't copied, or a newer resource's copy goes over it. Most are drawn again in the next frame, then it does no harm.
  - *Captured:* the game keeps lamps' shadows over frames: `VS_CopyStaticShadow` copies from a 1024x1024 map that isn't drawn in that frame. In the captures nothing newer lies over those. The loading screen was never captured.
  - Against certainty: the third load's screen began without a new start and shows no such peak in the pixel counts, but its first count may come up to 60 frames in, where the other two had nearly recovered.
  - Cure (not built): go by the last use (discard, clear, target, copy), and log each depth map that is left out.
- **Open: the right eye was darker for about 500 frames of a benchmark flight** (measured, r35, second load: by 22 to 52 %, frames 18820 to 19300; within about 1 % in the first load). The pair at 19312 shows a large shadow with hard edges on the pier in the right eye only. The cause isn't known.
  - **Sun shadows kept over frames** (captured, eight frames with a scene): the far shadows, two depth maps of 3196x3196 with two layers. One layer was drawn into in three of the frames, without a clear in any. The fine geometry is drawn into them, and a culling pass before that is named "TimeSlice". The mask's shader for far places reads two such arrays (static); that they are these two is inferred.
  - Also kept: two 1024x1024 maps in tiles of 256x256, a tile a frame, read by ray tracing passes in the captures. The near cascades are cleared and drawn each frame.
  - *Against the streaming tables as the cause:* the first load had up to 111 differing pieces without the fault, the second had it with 19. *Against the far maps:* the shadow lies close by.
  - *A lead, one flight each:* the right eye started again as the first flight began, but not for the second one. Test: 3D off and on in the middle of the fault. If both eyes are equal afterwards, something kept was wrong.
- **White splashes in the right eye only** are there again, in all three pairs of the running game: "White splashes in the right eye" below.
- **The map wasn't tested:** View opens the pause menu at this point of the story.
- **For the next script:** in the list of saves A must be held (a ring around the button means that), and then a question follows.
- **Not tested:** cutscenes; the panel of photo mode (the button showed none); a page of Options further down; frame generation with 3D; the monitor itself; the package; a run longer than 12 minutes.

### What r24 showed: with the game's frame generation set, the right eye stands still

*Live, 29 December 2026, 08:27 to 08:31, RTX 5090, the package `sternlight-0.1.0-dev.5` (DLL f0f02aa2), 1920x1080, DLSS Quality, ray tracing off, the game's frame generation at 2x in its settings file before the launch.* Start B, ended after 4 minutes: the cutscene and the benchmark were left out, because the right eye would have shown nothing. No Xid, no lost device. **Until fix 1 below is in, Sternlight can't be used with frame generation set in the game.** It has to be off before the start; switching it off in the running game crashed the unmodified one (r1, r7).

![The Animus screen in the left half, the first warning page still in the right half](img/sternlight-frozen-right-eye-r24.jpg)

**What worked:** `mode=auto` took Quiver's display variables ("Quiver started this for a display in 3d (hsbs), 1920x1080, 960x1080 for each eye, 60 Hz"). 3D was on from frame 305. The game asked for generation at frames 306 and 462, and the mode was held at "off". Quit to Desktop with 3D on: gone after 2 s. The start ran on fsync, with `PROTON_NO_NTSYNC=1` (`/dev/ntsync` was in the container).

**The fault.** The right eye kept the health warning, one of the first pages, through both message boxes, the Animus screen and the main menu. In the load and at the pause menu it started again three times, and each time got one new picture that then stood still.

**The cause:**
- *Captured (r11):* with generation at 2x the window has six buffers. The game draws into a buffer of Streamline's; then the generator's own direct queue (priority 100) copies the picture into the window's (`frame-8`, `frame-9`: `copy R23187 < R22297`). Without generation it has three, and the game's queue draws into them itself (frames 2 and 4).
- *NVIDIA's guide (ProgrammingGuideDLSS_G.md, 2.14.16, section 18):* as long as DLSS-G is **loaded**, the game renders off-screen, and when it is switched off there still is "the extra copy from the off-screen buffer to the back buffer". Holding the mode at "off" doesn't change the path.
- *Static:* the mod doesn't repeat what runs on that queue (`foreign`, `execute`). So the window's buffer gets its new picture for the left eye only. The right eye's version of it is written in `copy_contents` alone, when the right eye starts again.
- *Live (r24):* both queues of priority 100 were made by `sl.dlss_g`; r23 had none. The 14 right eyes saved in r24 are byte for byte the same whenever they belong to the same start of the right eye and their frame numbers leave the same remainder by six: 4240, 15040 and 17008; 7968 and 10896; 19072, 19168 and 19264; 19552, 19600 and 20848. The left eyes all differ. Six buffers, each with one old picture. At the pause menu the right half even held a small copy of the whole split picture: what had last been shown in that buffer.
- r23 had generation off. That the package is right with generation off and 3D from the launch hasn't been shown yet.

**Why no check of ours saw it:**
- Work on a generator's queue used to end 3D. While the generator is held off, NVIDIA's queue is exempt (since dev.2), because "what its queue does then is no frame". That was wrong.
- In the offline tests the held generator only remembers its options, and its queue gets empty lists. It has no swapchain between the game and the window.
- The package compares the eyes only when `compare` is set, and then writes figures that nothing judges.
- r11's captures showed the copy, but nobody had asked what it means for the right eye while the generator is held off.

**Two fixes (being built by the second eye's author, 29 December; not in dev.5):**
1. **Cause:** while the generator is held off, NVIDIA's queue counts as one of the game's, and its lists also run for the right eye, in the same submission and so behind the same fences. NVIDIA's own advice is another way: unload the feature (`slSetFeatureLoaded`) and make the swapchain anew. The game may not expect that, so it is only the fallback. The same exemption stood in the way of our own generation: its swapchain lies under Streamline's, and it refuses to run on a generator's queue, so with 2x to 4x set at the start it would never have run.
2. **Safety net:** a few rows of both eyes are read back every few frames and compared with the last sample of the same window buffer, before the split picture is written there. If the left eye keeps changing and the right one never does, the log says so, 3D goes off, Quiver shows a sentence, and 3D isn't tried again until it is switched off and on. A new start of the right eye begins the count anew and doesn't count as a change.

**The software case:** a stand-in for Streamline with a swapchain of its own. The test program draws into its buffer, its queue of priority 100 copies into the real one, with 2x asked for from the first frame and held off. Presents come from the game's thread, as the guide says for "off", and in a second run from another. It must fail with dev.5 and pass with fix 1; with fix 1 switched off the safety net must end 3D.

**Not answered by r24:**
- **Dark Edward on the loading screen:** the right eye was an old picture there, so it can't be judged.
- **Depth maps left out:** 1, 130, 173 and 268 square ones at the four starts of the right eye, none of those named "used last as 0". In all, 236, 748, 1,532 and 2,098 resources shared memory that another one had; r23 had 2,146 to 2,858 at its nine. Whether one of those maps was still needed isn't known.
- **Menus in 3D from the start, a cutscene, the benchmark.**

The load run before it (dev.5 on the RTX 5090, without the game) ended without a fault or an Xid; submission +0.98 and +0.93 ms.

### What r27 showed: generated frames for both eyes, with the package

*Live and measured, 29 December 2026, 17:26 to 17:40, RTX 5090, 0.1.0-dev.7 with exactly the settings of its preset "Odyssey 3D" plus our frame generation; 3840x2160 half side by side, DLSS Quality, ray tracing off, the game's own Frame Generation off.* One clean end, no Xid, no refusal. The game quit by itself in 1 s with 4x on.

![4x while the camera turns: the left eye's picture and the right eye's, each squeezed to half its width](img/sternlight-4x-both-eyes-r27.jpg)

| Ship in the rain, world running | Pictures a second | Drawn | Apart | Longest gap |
|---|---|---|---|---|
| 2x, camera still | 77.7 | 38.8 | 12.87 ms, sd 1.39 | 30.1 ms |
| 3x, camera turning | 108.4 | 36.1 | 9.23 ms, sd 1.27 | 26.6 ms |
| 4x, camera turning | 128.7 | 32.2 | 7.77 ms, sd 1.03 | 22.6 ms |

Each row is one stretch of 5 s. With 3x and 4x none came late or was left out; the card's load over a minute with 4x and 3x was 86 % on average, at 313 W. The first generated pair takes 1.8 ms on the card.

- **It comes on with the game's own menu at Off,** as the preset has it: 2x in the main menu, right after the launch.
- **Fewer frames are drawn the more are generated.** 32 a second at 4x is little for the controls: how it feels is not measured.
- **DLSS changed its mode twice** (Quality to Performance, and back with 2x running). The right eye's DLSS was made anew at each size, and generation went on at the second change (it was off at the first). Both eyes are equally sharp in the pause menu at either mode (one pair each). Performance is 1344x756 to 2688x1512 here, as in r22.
- **3D off and on six times** without a pause, generation off: the right eye's DLSS was made six times, no fault. 3D also came back by itself after the way out to the Animus.
- **Edges while turning:** the pictures are whole in both eyes. At 3x small smudges and doubled edges stand beside the rigging and the mast, in both eyes (seen in one picture, enlarged and brightened). Whether that picture was a drawn or a generated one, and whether 2D has the same, isn't known. *r28 (live, the same evening, dev.7):* the same turn of 6 s with 3x and then with drawn pictures only, four window pictures each. Neither series shows a smudge, in either eye. This turn didn't pass the thick post close to the camera that stood in r27's picture, so the cause stays open.
- **r28 ended by itself too,** in about 1 s from the pause menu with 2x on, 0 Xid. Generation went on when the mission was lost, and could be switched off and on during play. The save was reloaded with generation off; 3D stayed on. The laptop's Wi-Fi dropped several times, so the rest of its plan didn't run.
- **Not run:** another window taking the focus, the shipwreck's cutscene and the benchmark, a mode change to Performance while generating, the picture without the HUD, a real 3D display, ntsync.

### The jagged edges: wrong motion vectors for fixed things

**Solved: row 10 of `MPHPrecomputeInstanceMVP`,** the previous camera's place, group `mvpbefore`.

- *Live (r18, one eye, 0.5 m):* `main` alone smears the fixed ropes and masts, `main,mvpbefore` leaves them sharp. `mvpnow` (row 4) or `before` alone change nothing. We move both rows, because they belong together.
- *Measured (r19, both eyes, at rest, 0.065 m, TAA, motion blur off):* where the left eye's motion is 0, the right eye's was wrong in 42.6 % of that area with `main`, by 17.8 pixels in the median, and only on fixed parts of the ship.
  With `main,mvpbefore,mvpnow` it is 0.8 %: outlines against the sky, which nothing draws, and about 0.07 pixels on the water.

What follows is how it was found.

*Rewritten 2026-12-28 after r17.* The first version blamed row 13 of the 512-byte block. r17 moved it, and nothing changed.

- *Live (r17, one eye, DLSS, motion blur on by the passes that ran, build with rows 9 and 13 moved in 40 of 40 blocks):* at 0.1 m the fixed knots and ropes of the ship have jagged edges and blurred texture, as in r16's right eye. At 0.5 m they are streaked sideways. The sailor, the simulated ropes and the water are clean. With and without rows 9 and 13 the pictures differ no more than two pictures at rest do.
- **Ruled out as the needed cause,** because r17 has one eye, one history and no TAA: a history shared by the eyes, the copying for the right eye, TAA's own passes and its small depth matrix.
- *Ruled out for DLSS (static and captured):* `UpscalerPreprocessMotion` makes the motion texture. It uses the camera (rows 83 to 86 and 44 to 47, both moved) only where the depth is 0, the sky. Everywhere else it takes the vector that the G-buffer draws wrote. A camera cut noticed by the CPU would hurt the whole picture, not only fixed things.
  "The previous camera moves one frame late" is ruled out too: the pictures were taken more than 600 frames after the change.
- **So the wrong vector comes from the drawing of fixed things** (inferred). r16 had motion blur off and showed jagged edges, r17 had it on and showed streaks: one wrong vector fits both.
- *Captured:* 24 indirect G-buffer draws, with up to 71 objects each, have no 512-byte block. They see the camera only in the main block; the four matrices in `b0/space0` are the sun's shadow cascades. Probably these draw the fixed things (inferred).

Next candidates, in this order:

1. **`CS_MPHPrecomputeInstanceMVP`, `b0/space3`, rows 4 and 10** (found by the agent of the one-eye build, checked here). *Static:* it calculates two matrices for each object of the GPU-driven geometry: to this picture, with the camera's place in row 4, and to the previous one, with row 10. *Captured:* row 4 is this frame's camera place, row 10 the previous frame's, both found by our search.
   Neither is on the list, so the right eye calculates with the left eye's place. Nine of the 24 draws read the result. They draw by material from a visibility buffer whose shapes do move (inferred), so texture and motion vector no longer fit the shape.
2. **Row 8 of the main block, the previous camera's place and axes.** *Captured:* its place is the one at which row 44 has its centre, 0.8 mm from this frame's camera. It isn't on the list and the log says so (`place@128 not listed and left`), because none of the 3676 shaders in the bank that read the main block uses it (95 more couldn't be parsed). The material shaders aren't in the bank, and one of them may take the previous camera's place from it.
3. **The 256-byte block at `b0/space4` of those draws.** Our search found no camera in it, but it wouldn't recognise "ship to the previous picture".
4. **Previous places of objects in a buffer,** stored relative to the camera.

**The capture that decides:** the second-eye build, at rest in photo mode, 0.065 m, TAA on, motion blur off. Copy the G-buffer's motion texture (the second of its five targets) after the last G-buffer draw, for both eyes, and with it the main block and the block at `b0/space4` of the 24 draws. At rest every fixed thing must have the vector 0.

| Right eye's vector on a fixed thing | Then |
|---|---|
| Off by its parallax (28 pixels at 3 m) | The drawing is wrong. Switch on candidate 1 and copy again, then candidate 2. The one that brings the vector to 0 was the cause. If neither does, it is 3 or 4, and the shaders of those draws have to be read |
| 0, like the left eye's | The drawing is right, and the fault lies behind it: TAA's passes or its history |

Reading those shaders would settle it without a run: about 20 pipelines, whose shaders the DLL could write to disk when the game creates them (local only, never published).

### Rain and debris: the particle draws

**Rain is solved, the dark debris isn't** (*live, r19, 0.065 m*). With `particles` 82 blocks a frame move and near streaks shift by up to about 45 pixels. It also takes away most of the white splashes that only the right eye had: they had stayed at the left eye's place while the rail and Edward moved, so nothing hid them any more (inferred). Some are left, for another reason: "White splashes in the right eye" below.
The dark flying pieces shifted by 0 pixels in four of four places. **With the group `debris` they shift by about 5 pixels** (*live, r21*).

### Cannonballs and gulls: solid things with a camera of their own (group `solids`, dev.9)

**Seen by the person** (2026-12-29, playing dev.8): the depth of the gulls on a dock is wrong. *Measured* in a recording of both eyes at 3840x2160, 0.065 m, screen at 4 m:

| what | offset between the eyes |
|---|---|
| infinity: each eye's picture is moved by 24 pixels (black columns at its edge) | 48 |
| each group of gulls, near and far | 47 to 49 |
| planks and edges of the dock under and beside them | 26 to 35 |
| a crate farther away | 36 |

So the gulls get the shift for the screen's distance and nothing of the eye's own place. In the lab's r25 the gulls of the game's benchmark have it too: 11.99 to 12.01 pixels in a picture 960 wide, as the cloud.

- **The same fault on a draw we know** (*measured in r22's pair, no convergence*): cannonballs in flight, vertex shader `3703c3c6…`, have 0 pixels at 9.2 m (18 are due) and 0 at 31 m (5.5 are due). Nobody had noticed.
- **Why** (*recorded, 44 frames of r18 to r26*): 14 vertex shaders without a name draw into the G-buffer with a block of 512 bytes in `b0/space4`: rows 0 to 3 the thing's place, from row 9 camera x place, from row 13 the same for the last frame. In all 1,605 such blocks row 9 is the main camera times rows 0 to 3. Three shaders have a place in it: the debris, which moves since dev.4, the cannonballs, and `72158dd2…`, which nobody has identified. In 11 it is the camera alone.
- **Rule:** rows 9 and 13 for every unnamed draw with the G-buffer's formats, by kind, as for rain. A block without a matrix to clip space there stays as it is. dev.9 is dev.8's DLL with this rule and `solids` in `groups`.
- *Tested in software* (`solids*` in `tools/lab/eyes-test`, with the shipped lines of the row list): a thing with a place in its block and one without are where a camera beside the left one sees them (at most 8 pixels differ), also when the group is switched on while the program runs. Without the group 1,220 pixels differ, with row 9 alone 4,400. **In the game** (*live, r29*): gulls have their depth with the group on (near ones about 4 to 18 m) and stand exactly at the clouds' distance with it off. Cannonballs haven't been seen in the game yet.
- *Unknown:* which of these shaders draws the gulls. That it uses such a block follows from the rule's effect.
- *Limit:* a G-buffer of the same formats for another camera (a mirror, a portrait) would be moved too. *Captured:* in 15 frames every such draw goes into one set of targets with one projection. The inventory is in no capture. Pipelines with a second set of formats (28,61,29,61,61) exist, but no captured draw uses one, so the rule leaves them out.
- **Two gaps** (*captured, from the review*): one draw a frame into the main depth alone (`5029e63a…`, after the G-buffer) has such a block and no colour target, so no rule moves it; what it is isn't known. And two vertex shaders draw 20 to 56 times a frame into the G-buffer with 512 bytes in `b0/space3`, which the recordings leave out.

- *Measured in r16's pairs:* at 0.01, 0.03 and 0.065 m every rain streak has a shift of exactly 0 pixels. What does shift there is rope.
- *Static:* the game's own rain shaders (`DrawRainDrops…`, `DrawRainFlurry3D`) place a drop with row 32 of the main block, which moves. Drops drawn by them should have shifted. So the visible streaks probably come from the 44 unnamed particle draws (inferred). Which draw makes which streak isn't known.
- *Captured (r17):* those 44 draws have a matrix to the picture in **row 9** of a 512-byte block. In 20 it is the camera's own. **In 24 it carries an object too,** and our search skips those, because it only accepts matrices with the camera at their centre.
- **To build:** the clip-space rule (below, "Lantern light") for row 9 of these draws, chosen by their shaders. It fits both kinds.
- *Ruled out (live, r16's log):* a picture that both eyes share. Everything the GPU writes, so also the half-size target of the rain, had a copy for the right eye; the log would have named a failure.
- **r17 says nothing about this.** Its list held only the G-buffer's shaders, and none of the 24 blocks of the particle draws was among the moved ones. In one eye it can't be seen either, because the rain falls on between two pictures. It needs the second-eye build.

### White splashes in the right eye

**Very probable cause: the pass that makes new particles works out their places with the left eye's camera from the right eye's depth.** It is `SplashGPUSpawnBirth`; `SplashGPUUpdate` has the same fault for collisions. That fault is certain (static, captured). That it makes these splashes is inferred, and the saved pictures support it (measured, below). r26 tried the cure below, and with it the surplus went away. The draws are right. Seen on Edward's vest and gun, in the right eye only, in the running game (r20; r21 with all nine groups again). From saved pairs, looked at on 29 December 2026.

| Splashes that only one eye has, 0.065 m | right only | left only |
|---|---|---|
| photo mode (r20 `cure`; r21's pairs) | 0 to 3 | 0 to 4 |
| running game, r20 `world` | 43 of 73 | 6 of 29 |
| running game, r20 `slow`, two pairs | 23 of 56; 14 | 6 of 28; 12 |
| running game, r21 `world` | 23 | 20 |

- *Measured:* with the world stopped, splashes shift with the things they sit on. In r20's `world` only 3 of the 23 that both eyes have are near a shift of 0. The surplus ones are whole and sharp and have no partner in the left picture between -200 and +300 pixels.
- *Measured, so ruled out:* wrong motion vectors that make DLSS drop its history. At all 43 the vectors of both eyes agree (middle error 0.00 pixels). Rain streaks, as short-lived, are equally bright in both eyes.
- *Captured:* the game's named passes `SpawnRainSplashes`, `SimulateSplashes` and `RenderRainSplashes` ran in none of 15 captured frames. The rain simulation (`SimulateRainDrops`) writes a list of hits that nothing reads there.

**How a particle is born** (*static:* `splashspawn.hlsl`, `splashupdate.hlsl`; *captured:* bindings in 11 frames)

- All particles live in one 128 MB buffer, simulated by the GPU once a frame: `SplashGPUUpdate`, `SplashGPUStateUpdate`, `SplashGPUSpawn` (some frames), `SplashGPUSpawnBirth`. "Splash" is the engine's name for all its particles. About half to three quarters of the unnamed 640x360 draws read it. Those whose number comes from the GPU (`SplashGPUPrepareRender…` writes it; vertex shaders `2dc63791`, `f9f2a3d1`, `b02cc195`, `881901c3`, `09dd04da`) show what the GPU gave birth to, so the white splashes are very probably among them (inferred). Those with a number from the CPU (such as `3d394b6b`, 64 pieces a time) show particles that the CPU sends, the same for both eyes.
- One way of being born: take a random place **in the picture**, read depth and normal there, and work out the place in the world with a camera. The normals are this frame's (captured), so it isn't last frame's data. Which depth picture it is goes by an index that the captures don't show.
- That camera comes from a block of its own, `b0/space3`, 520 bytes: row 4 its rotation, **row 7 its position, row 6 the shift from world to view**. In a captured frame rows 6 and 7 are the main camera's, to six digits. **No rule of ours covers this block**, so in the right list it stays the left eye's, while depth and normals are the right eye's own.
- So in the right eye a new particle stands 65 mm to the left of the surface that it was born on. Inside a surface that looks right, because it then matches the left eye's particle. Near the left edge of Edward, a mast or a rail it hangs in the air beside it, with nothing in front to hide it.
- Both eyes simulate on buffers of their own, each once a frame. Nothing runs twice on shared data, and no eye gets the other's or an older list.
- **Photo mode is equal because the simulation doesn't run there:** in the one captured frame of photo mode these four passes are missing (r11, frame 7; also in frame 6, whose state isn't recorded). The right eye then shows the copy that it got from the left.

**Checked against the pictures** (*measured,* five pairs of the running game, r19 to r21, 0.065 m; parallax found by comparing the two pictures). "Hangs" means: exactly one parallax to the right there is a near surface, and the splash's own place is farther away or unclear.

| | places | hang |
|---|---|---|
| splashes only the right eye has | 117 | 55 (47 %) |
| splashes both eyes have | 268 | 31 (12 %) |
| random places at the same heights | 2,394 | 420 (18 %) |

*Not explained:* why r20's `world` has so many more on the right (43 against 6), while r21's is nearly even (23 against 20). This fault makes unmatched ones in both eyes; those of the left sit on a surface, where they may be harder to see (inferred). r19 has the fault too: `particles` cured the draws, not the births.

**Moving rows 6 and 7 is not the cure.** Each eye would then have its splashes on the right surface, but at the same place *in the picture*, so on different spots of the surface. They would seem to float at the screen's depth.

**Cure, built on 29 December 2026: one simulation for both eyes** (`[eyes] share=splashes`, live, off by default; `src/ports/anvil12_eyes_particles.cpp`).

1. The right list leaves the four passes out. Everything else in it stays, also the clear of the counters before them.
2. Right after the last pass the left list copies what the passes wrote into a buffer of ours, and the right list, which the card runs next, takes it from there into the right eye's own buffers. Four buffers: particles (128 MB), counters (320 KB), events (128 KB) and a fourth that only `SplashGPUUpdate` writes (`u4/space1`; found when building, static).
3. Everything after that stays per eye: `SplashGPUPrepareRender…`, sorting, lighting, drawing.

- **Which passes, and where they write,** the row list says (`watch particles`, made by `tools/lab/view-rows` from the shaders' names). `SplashGPUStateReset` and `SplashGPULargeSpawn` read nothing of an eye's (static) and stay with both.
- **Why through a buffer of ours:** the counters lie in memory that something else takes over later in the same list, and the right list clears its own counters first. So a copy straight into the right eye's buffers would come too early for one and too late for the other. It also means that the left list never names the right eye's buffers, which may be gone while it still waits.
- **"Right after"** means before the next work of any other kind: another pipeline, a draw, a copy, a clear, a barrier that changes one of these buffers or hands memory over, the end of the list. Only what prepares the next pass may come between.
- **Threads:** Resynced records its lists on many threads. The left list and its right one are always recorded by the same call, so what is left out and what is copied is decided and kept per list, and nothing depends on another thread. On the queue each right list runs directly after its left one.
- **When it doesn't share:** each pass is judged for itself. If one place it writes to isn't a buffer with a copy, or the list isn't a direct one, or a condition (predication) is on, or there is no memory, the pass runs for both eyes, from what the passes before it have left, and the log says so once. Just before the lists are sent the views are looked up again. If one was written anew since, or the passes come on a second queue, sharing ends for the run: at most that one frame has particles from the wrong buffer.
- **Cost:** two copies of 129 MB, 0.2 to 0.35 ms on the RTX 5090 (calculated), less what the four passes cost, which nobody has timed; and 144 MB of video memory. If it is too much, copy only the part in use.
- **Checked in software** (`tools/lab/eyes-test`, `drops-*`): particles born, and bouncing, by the depth that the simulating eye sees of a fence before a wall, with a camera that no rule moves. Two sets, recorded by two threads at once, one in tiles, both with counters whose memory is taken over in the same list.
  - Planted fault: without the switch the right eye has particles of its own; up to 36,706 of 230,400 pixels differ from the left eye's particles seen from beside. With it at most 8 pixels, by 1 of 255. The left eye doesn't change in either case.
  - Also: at distance 0 both eyes are equal in all frames; on and off while it runs; 3D off and on again; a pass that can't be shared, alone and behind one that is; a view written anew. The Vulkan validation layer says nothing that it doesn't say without the switch.
  - Three faults put into the code by hand were found: a copy that comes only when the list ends, one record for all lists instead of one each, a copy from the wrong place. **Not found by it:** a transition barrier that isn't waited for. The driver doesn't check the states of buffers, so that part rests on reading the code.
  - Once on the laptop's AMD card too (29 December 2026, all of `eyes-test picture`, no fault in the kernel's log); of the splash cases only the plain ones run there. Without the switch up to 49,085 pixels differ, with it none; at distance 0 both eyes are equal in 194 of 194 frames.
  - Not measured: what the added checks in the recording calls cost the game's threads.
- The rain simulation takes new drops from a table through one shared counter, so the order of the GPU's threads decides, and the two eyes' drops can drift apart (static). Not seen so far. The same cure would fit.

**It worked in r26** (*live and measured,* 29 December 2026, RTX 5090, the ship in the storm, 3840x2160 for each eye, 0.065 m, two pairs each). Seven passes ran once a frame, with 1 copy of 128.5 MB. Splashes that only one eye has, counted with `count.py`
in the pairs at half size; the whole numbers can't be compared with the table above, whose pairs were drawn at 1920x1080:

| | only left | only right |
|---|---|---|
| distance 0 | 0 / 0 | 0 / 0 |
| each eye its own | 7 / 14 | 40 / 43 |
| `share=splashes` | 36 / 8 | 40 / 5 |
| each eye its own again | 9 / 8 | 14 / 17 |

So the two simulations don't drift apart by themselves, the surplus on the right goes away with the cure and comes back without it. That is one place and about 20 s. *Not known:* what the copies cost on the card, and how it goes together with `plants` and `streaming`, which came later.

**What one run in the running game has to show.** `./live3 splash GROUPS` takes all of it at one place in about 40 to 55 s; it needs a build that knows the key and a row list made since. Photo mode doesn't help: the simulation stands still there.

| | Take | If this is the cause | If not |
|---|---|---|---|
| 1 | two pairs at distance 0, at least 10 s after 3D came on | no surplus in either eye: camera and depth are the same | a surplus stays: the two simulations drift apart by themselves. The same cure helps |
| 2 | two pairs at 0.065 m, same place | the surplus is back, beside left edges | |
| 3 | the 520-byte block of `SplashGPUSpawnBirth` in the same frame, written down by a `look` rule | row 7 is the left camera in both eyes | |
| 4 | the same with `share=splashes`, 7 s later | no surplus; the log says 3 or more passes run once and 1 copy a frame | the surplus stays though the log says so: the cause is another one |
| 5 | the same with `share=` again | the surplus is back | |

### Why the right eye's DLSS history began anew by itself

*Live, r20's log (frame 59466, no setting changed), with captures and shader listings.* **It shouldn't have.**

- The trigger was ours. Three buffers of 1,152,136 bytes were filled by copies from the 304 MB buffer that holds skinned geometry. The rule "a buffer filled from something the GPU writes needs a copy of its own" (`feeds()`) then started the right eye again as a whole: 735 resources, 2,374 MiB, and DLSS from nothing.
- Only `CS_Skinning` writes that buffer, in 17 variants (captured, three frames), and none of the 86 in the bank reads the camera's block (static). No captured pass reads the three small buffers.
- Buffers of like sizes set it off in other runs too (over all logs: 1,161,488 bytes 24 times, 1,152,136 bytes 18 times, 1,031,064 bytes 10 times). So it can come at any time in play.
- **Cure, to build:** (a) a buffer that is filled only from the skinning buffer stays shared, so nothing starts again: one condition, and first. If a shader that draws ever reads it, the right eye gets the left's data, which should be the same but for the case under "Skinning isn't simply the same" below. (b) For all others: give the new buffer its copy and its views alone, and keep DLSS's history.

### Records that outlived their objects (cured in dev.8)
Up to dev.7 our records of the game's objects were found by address, also after an object's end. If a new one came to lie there through a call we don't follow, as a swapchain's buffers do, it was taken for the old one and had no right eye.

- **Seen on the laptop's AMD card** (29 December 2026, test program): after a new swapchain two of six buffers had none. From the log and the order of the buffers, every third picture was flat from then on.
- **Reproduced in software:** `frames-reused*` puts buffers, lists and allocators where others were. dev.7 shows flat pictures in all four runs. With the cure there is none, and in the two runs with a twin without a new swapchain the drawn pictures are the same to the bit.
- **In the game:** no lab log has a line that would mark it (17 logs with 3D on).
- **It might also have hung a card:** the right eye's view of such a buffer wasn't written, so an old one, perhaps of freed memory, stayed in its place (from reading, not seen).

**The cure:** an object that ends takes its record out of the table, unless a newer one is there. The record itself is never freed. Lists point to records, not to the table, so a list that is being recorded or runs isn't touched. What a record holds is given back at the same moment as before.

| Looked up by address | Up to dev.7 |
|---|---|
| Resources; the records of our own right-eye copies | same fault |
| Command allocators, first seen when a list uses them | same fault: their lists had no right one |
| Command lists | the table was right, but each thread's shortcut to its last list wasn't; NVIDIA's own lists could be taken for a dead one |
| Memory heaps | same fault for a heap from `CreateHeap1`, which isn't followed; Resynced isn't known to use it |
| Query heaps | harmless: a dead record counted as none. Now cleared too |
| Descriptor heaps | safe for the game's: all are followed, and by handle only living ones are found. NVIDIA's could meet a dead record. Now cleared too |
| Root signatures, pipelines | safe: every call that makes one is followed and replaces the record |
| Command signatures | a dead one can only cause a needless note in the log |
| Queues, swapchains | safe: a queue's entry goes with it, a swapchain's is replaced when one is made |
| DLSS features | safe: the entry goes when the game releases the feature |
| Buffers by GPU address | safe: taken out at the end, the newest wins (tested before) |
| Which memory was looked at (`Watch::seen`), the particle draws' barriers (`touched`), the motion texture of a record | safe: pointers are only compared, never followed |

DLSS's parameters can still name a texture that the game has released. Such names are only looked up now, never touched (`twin_if_known`). In the ray tracing build the texture that an aliasing barrier names as the one before is treated the same way.

**Also in dev.8, for an older hole:** a resource that ended while 3D was being switched on was marked as gone only after the switch. Until then the switch could make a view of a texture whose image was already destroyed, which might crash the driver. It's now marked before the wait. This comes from reading our code and vkd3d-proton's. No run has shown it, and no test covers the moved line, because it depends on timing. A very short moment remains between the end of the image and our mark.

### Lantern light

*Live, r19:* the group `lamps` moves about five matrices a frame, all accepted, and does no harm at 0.065 m. **Whether it cures the dark patches is open:** no near lantern was in view.

*Corrected 2026-12-28.* The first version blamed the light clusters. **They don't run without ray tracing:** r17 has no `ClusteredLightsCull*` pass, and r16 had ray tracing off too.

- *Captured (r17):* lamps go through `TiledZBinLights…`: each light's volume is drawn into a 160x90 target. A frame at sea had a handful of such draws.
- *Static:* the vertex shader takes the volume to the picture with the matrix in rows 0 to 3 of `b0/space3`, one block per light, made by the CPU. Our search doesn't recognise it, because the light's own place is in it.
- *Inferred:* the right eye therefore gets the left eye's tiles. **That doesn't explain the dark patches (corrected 2026-12-28, static):** the lamps' places aren't moved either, so light and tiles fit each other.
- **`lamps` alone isn't complete.** Lamps' places and shadow matrices are in two buffers that the CPU fills, relative to the unmoved camera, so lamp light and its shadows have no depth in the right eye. The cure (changed records for the right eye's own copy, `lamplight=1`), and another
  suspect for the dark patches (row 1 of `DeferredLightingTilingClassifier*`, the group `tiles`), are in [ANVIL12_VIEW.md](ANVIL12_VIEW.md), "Lamps light the right eye". Both are built and ran without harm in r21 and r22; no dark patch was in view.
- **To build:** a rule for matrices to clip space that carry an object. A step of `d` to the right takes `P00 * d` off the last number of the first row (`P00`: the projection's first number) and changes nothing else. Checked with captured camera matrices: the other rows change by less than 0.000001 per metre. It is used only for named rows of named shaders: row 0 here, row 9 of the particle draws.
- With ray tracing on the clusters do run. Their lights in `b0/space5` stand relative to the camera (static); the group `clusters` moves them ("Ray tracing for both eyes"). Decals (`ClusteredDecalsCull*`) run in both cases; `b0/space4` rows 0 to 2 are probably world to view, which needs raw values.

### Ray tracing for both eyes

*Built and tested in software, 29 December 2026. The package refused 3D with ray tracing up to dev.14. *Since then:* seen in the game in r44 and r45, and allowed in dev.15 ([Ray tracing in 3D](#ray-tracing-in-3d-r44-and-r45-30-december-2026)). "Captured" means r5, r11 and r23's pair of frames at one place, "Standard" (`gi_mode` 1) against off.*

- **What the rays meet is shared.** Neither eye's camera is in it: the rays of the four tracing shaders start at places in the world (static), and the CPU lists the 76 things in it (captured). So its buffer has no copy, the right eye builds nothing, and its views name the left eye's.
  Before, the right eye built its own beside the left one's. The game doesn't build in every frame (captured), so after a switch to 3D the right eye would have traced a structure that was never built. *Tested in software:* with dev.7 the eyes differ in 11 of 163 frames after such a switch, up to the next build.
- **A barrier for everything stands before and behind each build** while 3D is on. The right eye's rays run after the whole of the left one's list, so if a list traced and then built, they could meet a structure that is half built, and that can hang a card. No captured frame does it (found in review, static); loads and cutscenes weren't captured. Such a list now ends 3D ("Ray tracing in 3D: three checks").
  *Tested in software:* a build behind the rays, in the same list and in the next one. Seen below our DLL, all 50 builds have both barriers; with ours left out on purpose, 13 have one before and 1 has one behind. The picture can't show a missing one on that driver, and Khronos's validation layer says the same with and without.
- **The lights of what the rays hit** are a second pair of buffers, `t59` and `t60/space1`, read only by `rtgihitlighting` and `rtgispecular` (static). The shader takes a light's place plus row 0 of the main block, minus the hit in the world, so the place is relative to the camera that moves. Captured: 4 or 5 lamps in the picture's pair, 7 in this one. `lamplight=1` moves both.
- **The clusters** that say which light reaches where are made from `b0/space5`, 16,384 bytes: one row per light, its place relative to the camera and in `w` its reach (static, captured). New kind of row for it, `p0-1023`: xyz moves by the distance if `w` isn't 0 and all three are ordinary numbers. The rule is for the three `ClusteredLightsCull*Omnidirectional` shaders and the group is `clusters`. The grid stands around the camera and needs nothing.
- **Need no rule** (static): the sun's shadow matrices for the hits, which take places in the world, and the denoiser's 752-byte block, which holds only how far the camera moved between frames.
- **Reservoirs, histories and probes** have a copy for each eye like everything the GPU writes. World probes could be shared, which would save time; they aren't.
- **Memory:** heaps with such data grow from 1,445 to 1,512 MB at 1280x720 (captured), so by 67 MB for the second eye. At 4K at most 0.3 GB is expected (calculated from the render size).
- **Tested in software** (`eyes-test`, `rays-*`): four things that rays from places in the world meet, built in every 16th frame only; the rows behind the lights in use hold nothing, what is no number, or lights that are gone. The right eye is that of a camera beside the left one (at most 8 pixels, by 1 of 255), at distance 0 both are equal, and both also hold when 3D comes on between two builds. Without the second pair (9,873 pixels) or without the clusters (116) the test fails. DLL `be708f76`, 29 December 2026.
- **Only the game can show:** equal eyes at distance 0 (something random or timed would show there), a clean switch, the time for each eye, the look at the real eye distance, and "Extended" (`gi_mode` 2), which adds `rtgispecular` and passes of a denoiser that no captured rule was made for.

### Ray tracing in 3D: three checks

*Built 30 December 2026 (`src/ports/anvil12_eyes_boxes.cpp`), tested in software and on the laptop's AMD card. They work with `tracing=1`, which the package has since dev.15; run in the game in r44 and r45 ([Ray tracing in 3D](#ray-tracing-in-3d-r44-and-r45-30-december-2026)).*

The right eye builds nothing and traces what the left one has built. That is right only while three things hold. A log wouldn't show that one doesn't: the picture would just be wrong. So each is checked at every submission, and if one doesn't hold, no list with ray tracing runs for the right eye from there on and 3D goes off, with a sentence of its own on Quiver's page.

| What has to hold | Why | When it is noticed |
|---|---|---|
| A list doesn't build after it has traced | The right eye's rays run after the whole of the left one's list, so they would meet the newer structure. A build in a *later* list does no harm: each right list runs directly behind its left one | before the first wrong picture |
| The things that rays meet lie at places in the world | Placed around the camera, they are right for the left eye alone | **late, see below** |
| The CPU has written their places, in memory that the mod can read | Otherwise nobody can check the second point. Resynced's CPU writes them, and the list that builds copies them to the card directly before (captured, r11); the mod follows that copy back | before the first wrong picture |

- **The limit of the second check:** a thing placed around the camera shows itself only when the camera moves. The mod compares each time the camera has moved at least 5 cm since the last comparison, and it wants the same answer twice in a row. Until then, and for as long as the camera stands still, the second eye can see wrong light, and nothing says so.
- **What speaks for "around the camera":** things that stand still move there by as much as the camera, the other way. A ship that sails with the camera doesn't move there at all, but at places in the world it moves *with* the camera. So both are counted. 3D goes off if at least two things and a tenth of all moved against the camera, and more than moved with it, twice in a row. Things are matched by structure and instance number, not by their place in the list, and only if that pair is there once in both lists. **Nobody has seen the game's instance numbers:** if most are alike, hardly anything is left to compare. The log says how many were left out.
  Two wrong answers are possible: a second ship that passes the other way at the camera's own speed, with more things than ride along, and a layout around a point that jumps after the camera in steps.
- **The log shows that the check has worked.** At the first build with a known camera: where the things lie and where the camera is. If the camera is far from the origin, that alone tells the two layouts apart. With the regular report: builds, comparisons, and what moved how in the last one, and how many couldn't be told apart. Beside "the mod can't check": the reason, such as no copy in the same list, a copy of only a part, or a pass in between.
- **It doesn't flicker.** What is met in the world while 3D is on keeps 3D off, also when the rays pause. It is tried again when the person switches 3D off and on, or when the game's settings file changes from ray tracing on to off (`gi_mode`). A file that said "off" while the game traced isn't believed.
- **What a load does wrong passes with it** (*built 30 December 2026, after 94ef3f1a; tested in software only*). 3D may come back by itself once 60 frames in a row have drawn the world, nothing was wrong in any of them, and what the rays meet was built anew and found right.
  - "The world" is at least one draw into the G-buffer if 3D was off when it was met, or if nothing was drawn at that time. Else it is four times as many draws as at that time, because a loading screen can show a figure. **Four is a guess:** nobody has seen the game's numbers, and the log says them beside each refusal and each return.
  - Things that lay around the left eye need more: among those frames at least two comparisons that show them at places in the world. So 3D stays off there until the camera has moved.
  - After three returns with less than 600 frames of 3D between them it stays off until it is switched.
  - Without a drawn world Quiver's page says "3D is off while the game loads. It comes back by itself in the game's world.", and not that a setting should be changed. With a figure on the loading screen it says the reason itself, because the mod can't tell yet.
- **Not looked at:** things that the card changes by other means than a pass (`Dispatch`, `DispatchMesh`, `DispatchRays`, indirect calls) or a copy between the CPU's copy and the build (a draw that writes to a buffer, a clear). A copy made in an earlier list isn't followed, so it counts as "can't be checked" and 3D goes off. That errs on the safe side.
- **All three look while 3D is off too,** at everything the game traces, loading screens included. For the second one the camera is then read from the main block of the game's compute passes, only while the game traces rays. That Resynced binds it there is static (`rtgihitlighting`, `rtgispecular`); not tried in the game. In 94ef3f1a and before, only the places that the CPU hasn't written were noticed: which shader a list used wasn't followed while 3D was off, so a build after the rays wasn't seen unless the list was begun with that shader (static).
  Whether Resynced does such a thing while it loads isn't known: only the world was captured.
- **Whether the right eye's rays ran** is in the log, every `report` frames: "in 512 frames the card has got N passes that trace, and M for the right eye". Counted when lists are submitted, and the right eye's only if its lists go too. In 3D both numbers have to be equal; without 3D the second is 0. An indirect call counts as one, also if the card makes nothing of it.
- *Tested in software* (`eyes-test loads`, `rays`): a load that does something wrong with 3D off, with 3D on, and with a figure on its screen: 3D comes 64 frames after the world, and the right eye is then that of a camera beside the left one, pixel for pixel. It stays off for what is met in the world, for things around the eye while the camera stands still, and after the third return. Eight deliberate faults, one at a time in a copy of the code, each made `loads` fail (30 December 2026). No card and no game yet.
- `fault=trusting` leaves the checks out, for the tests.
- **What the checks explain:** the `solids` cases of the earlier ray tracing build, 761d9426, failed in software. That was the test scene, not the mod. Its rays started at 0 and its things lay around the left eye, so at 10 cm the right eye saw them in the wrong place (up to 61 pixels, by up to 197 of 255); and it built an empty structure behind the rays in the same list (the rest, also at distance 0). Without the second build both eyes were equal at distance 0. The scene of today has places in the world, as Resynced has, and its `solids` cases pass (30 December 2026, software).
- *Whole test run,* 30 December 2026, lab build 94ef3f1a: passed in software and then on the AMD card, without a fault in the kernel's log. On the card the right eye with ray tracing is that of a camera beside the left one, pixel for pixel, also after switching 3D on in mid-run (`rays`, `rays-switched`); while walking at most 16 pixels differ, by 1 of 255. A first software run had stopped in `heaps-mixed`, a counter-check that found no two heaps with overlapping handles; the test tries more patterns now. This driver makes no such heaps, so that part is shown in software only. NVIDIA's cards: not tried.
- *Tested in software,* 30 December 2026 (`eyes-test`, `rays-walk` to `rays-emptied`, `mod-rays-around` to `mod-rays-untrue`). Boxes as Resynced has them, with a walking camera: 3D stays on, and the right eye is that of a camera beside the left one (at most 15 pixels, by 1 of 255). Boxes around the eye: noticed 11 frames after the camera begins to walk, at 2 cm a frame; without the check up to 27 pixels are wrong, by up to 149 of 255. An empty build behind the rays: without the check up to 35 pixels, by up to 177. Boxes written by the card, a pass or a copy between, a build in a later list from an earlier copy: 3D goes off, though the picture would be right, because nobody can know it, and the log says which of these it was. With half of the things riding along with the camera, as on a ship, in another order at each build and with two that can't be told apart: around the eye it is refused, at places in the world it isn't. Each of the three sentences reaches a stand-in for Quiver. 3D comes back once after switching, and once when the file changes from on to off; not with a file that always said off.

### Still wrong in the right eye after r19

- **Edward's hair is lit more brightly,** by lantern light in photo mode and by daylight in the running game (*measured:* 16, 13, 9 against 11, 11, 8 of 255). It grows with the distance and is there with `main` alone. The cause: the hair asks its shadow maps from the moved camera with matrices of the unmoved one (static; ANVIL12_VIEW.md, "Hair too bright"). The cure is built: `hairlight` ("Third build"). It ran without harm in r21, but the hair was already equal in that light, so the cure isn't shown. No rule of the group `hair` reaches it.
- **White splashes** in the running game, above. At 0.5 m missing pieces of the cloth on the rail (r18, not seen at 0.065 m).

### Missing plants in the right eye

**Seen by the person** (*live, dev.8, 30 December 2026, 0.065 m*): much of the ground's grass and some ferns are missing in the right eye. What is there has the right depth; trees, shrubs and flowers are whole. At that point the right eye had got fresh copies of everything 3.5 minutes before, with a cutscene and a newly loaded place since.

**Probable cause** (*static, from the shaders; not seen running*):

- `ProcessScatteringOutput` lays plants out in clusters. Each cluster takes a slot of a large table from a list of free ones on the card, in the order in which the threads come. It writes the slot's number, the count and the bounds to a buffer that the CPU seems to read back (inferred). `InstanceStorageDeallocate` puts slots back by numbers from the CPU.
- Both passes run once for each eye, but the CPU only sees the left eye's numbers. If the threads come in another order in the right eye, the game draws cluster A by its number and finds cluster B there: with A's count and bounds. Slots given back by the wrong number come on top.
- So it can already go wrong with the first clusters after a fresh copy; it needs no slow drift.

**The cure:** `[eyes] share=plants`. Both passes run once, on the left list, and the right eye's buffers get what the left ones hold after them, as with the splashes. The table has 209,780,736 bytes, and which part a pass writes is only known on the card, so all of it is copied. The log says in how many frames that happens and how long it takes on the card. Copying the whole table doesn't mix up the eyes: `MPHAddGPUIRInstances`, which also writes there in every eye, puts each instance back in its own place (static).
Tests: `eyes-test`, the cases `plants-*`, where the eye's place decides the order. Not run in the game yet.

**The same pattern elsewhere** (static, all compute shaders in the bank that take a number from a counter on the card): no other free list whose numbers go back through the CPU was found. Two suspects for another reason, a state of their own that lives on from frame to frame in each eye. Nobody has reported either:

| | What | What a pair of pictures would show |
|---|---|---|
| Rain | `SimulateRainDrops`, `SpawnRainSplashes`, `InitializeRainDrops`: new drops take random numbers from a counter on the card, so the order of the threads decides which drop gets which. The drops' pass runs in nearly every captured frame. In r19 near streaks were shifted as they should be, so they agree at least for a while | after some minutes of rain: single near streaks, or splashes on the deck, that one eye has and the other doesn't. Good: the same ones in both, near ones further apart |
| Foam on water | `WaterVolumetricFoam_Generate`, `…_Simulate`: particles that live on, with places taken by a counter | clumps of foam or spray at the bow and at breaking waves that only one eye has, or of another shape |

### Three more cures in the same build (30 December 2026)

*Built, not run in the game.* What the software runs have shown is said at each.

- **Finished figures in new buffers no longer make the right eye start again** (rule `watch same`, the skinning's shaders). *Live,* the person's evening with dev.8: the right eye started again 15 times in 39 minutes, each time
  about 0.3 s flat; 12 times because the finished skinning of a figure was copied into a buffer made for it. *Static:* in all captures only the skinning writes the buffer that it comes from, and it reads no camera, so both eyes'
  figures are the same. Such a buffer now stays shared, as long as it is filled in one frame only. Filled again in a later frame it gets its copy as before, and the right eye starts again once.
- **Another shift of the pictures alone no longer begins the generators' history anew.** The shift is the screen's distance in pixels, and it follows the lens. Motion now has the change added, for each eye with its sign, and the
  matrix to the frame before knows that frame's shift. The history still begins anew if a frame was left out, if DLSS begins anew, if the distance or the groups change, if the eyes change sides, and with the HUD's way.
  The log says which: `the history begins (...)`.
- **`[stereo] max_crossed`**, percent of the picture's width, 0 = off: the rule of "Close-ups and long lenses". The depth is looked at in every frame, 18 rows of 60 places of the left eye's; it is used only at a cut, after the card
  is idle, and only looks at the new shot whose lists were sent count. If the lens glides back into play without a cut, the distance comes back in one step after half a second. *Not tested:* a card that isn't idle in time.
  *Known limit:* a zoom into a close-up without a cut, slower than 1.25 times a frame, changes nothing until the next cut.
- *Tested in software,* each with dev.8's DLL too, where it fails: plants (at most 8 pixels differ, instead of 5,803), a figure in a new buffer (no new start), a screen that comes nearer (the history goes on, no generated picture is missing),
  a cut to a long lens with and without something near (13.1, 21.9 and 18.0 mm apart, as calculated), a cut that only the lens tells, the next frame's DLSS recorded early, a glide back into play. The picture of a camera that stands there anyway is the measure.

### While the lens changes, and on the map (30 December 2026)

*Measured in the evening's recording and log (dev.8):* while the game zooms, on leaving the spyglass for instance, and while the map is open, the right eye wasn't moved at all: the whole picture lay at infinity. On the ship that was up to
1,346 of 7,680 frames, map and menus among them.

*Cause:* the main camera's block was recognised by its lens, byte 448 against byte 640. Byte 640 belongs with what the block says of the frame before (*captured:* in shadow views' blocks 128, 384 and 640 are the main camera's, with this frame's
jitter), so its lens is probably that frame's. *No captured frame has a changing lens;* that the map keeps the world's lens there is concluded from the log.

*Cure:* the shape of the picture and the direction in which depth is written decide, not the lens; of two such views in one submission the one with an unchanged lens counts. What belongs to the frame before moves by that frame's lens. *Tested in software:* a lens that glides for 120 frames, a thing with matrices for both frames, and a
constant other lens at byte 640: at most 8 pixels differ from a camera beside the left one, with dev.8 and the first dev.10 up to 148,592. *Other views stay out:* `tools/probe/anvil12_camera_test.cpp` with made-up views, and with all
3,008 blocks of the captured frames, where the old rule and this one agree on each. *Not known:* reflections, menus and the map were never captured. The log says how often the lens differs, whether it was the last frame's, and if a frame has two.

### Torn nets in the right eye (30 December 2026)

*Seen, in the right eye alone (lab, live):* single things are drawn much coarser, with gaps, at the right place, while others of their kind beside them are whole.

| Start | What is torn |
|---|---|
| r25 (dev.6) | one object |
| r29 (dev.9), flight 1 | nothing in the places found in 39 pairs; in three the right eye lacks grass or plants, which is the fault of the plants |
| r29, flight 2, day | 17 of 22 pairs: nets in eight places or more, the crate, a barrel's hoops, a stall, a hut, a cart. With `solids` on and off, for the whole flight |
| r33 (dev.10), flight 1 | nothing |
| r33, flight 2 | a bale of cloth at 24 s; from 32 to 35 s dark splinters over the hill and behind the houses, which fade in within about 2 s, as a change to another level of detail does |

Counted with `tools/lab/eyes-compare` and looked at; the tool lists leaves right before the camera too, so its sheet has to be looked at. After 3D went off and on again in r33 (44 to 48 s) four pairs show nothing torn, but no thing is in view both before and after.
The splinters are probably the same fault with other pieces, not a new one of dev.10. r29 has none at the same three places, but its hut's roof is torn there. r29 had `solids` off there and r33 on, but r33's flight 1 had it on at the same place and is whole. That isn't proved.

*How the game loads its fine geometry (MPH; static, from the shaders; the copy captured in r11):* in pieces. A table on the card, 4,096,032 bytes with 20 for each piece, has its state in bits 29 to 31 of the first number and its priority at byte 8. One pass a frame,
`MPHStreamBuildLoadRequests`, turns 2 into 3 (load requested) and 5 into 6 (unload requested) as long as there is room in a list, in the order in which the threads come. The CPU reads the list and corrects single records later (`Database_TableFlush`).
`MPHCullClusters` takes a piece as present in the states 1 and 5 only.

*Probable cause, found twice independently, from the shaders and captures only:* each eye had a table and decided by its own camera, but the CPU only ever gets the left eye's list. A piece that only the right eye marks as to be unloaded stays loaded, nobody takes the
mark back, and the right eye lacks it until the left one's state changes too or 3D starts anew. Pieces are only unloaded when the memory for them is full, which fits that it came after a second load. *Not seen in the game:* the two tables apart.

*Cure:* `[eyes] share=streaming`, off by default: that pass runs once, and the right eye gets the whole table every frame, 4 MB. Pieces that only the right eye sees at its edge get the left eye's priority. *Tested* with dev.12 and dev.13 in software and on the laptop's AMD card
(30 December). *Not run on an NVIDIA card or in the game.*

*How the game has to show it:* `[eyes] streaming_check=N`, for the lab, logs every N frames how many pieces differ between the tables and how many are there for one eye only. With the cure off that has to rise above 0 in a flight, or the explanation is wrong. With it on it may still be
above 0 without refuting anything: it is measured between two frames, and a later pass can write the same bits for each eye. The line also gives how many of the left eye's pieces are in each state; 6, to be unloaded, only comes up once the game's memory for them is full.
Shadows has passes of the same names (static; SHADOWS.md).

### More than one hand-over in a command list (30 December 2026)

*Found by reading, dev.7 to dev.11:* what runs once goes to the right eye through one buffer on the card, and each time from its beginning. The right list only runs when the left one is through, so if a list handed over twice, the right eye found the second
contents both times: wrong bytes where the buffers differ. In all captured frames the listed splash passes stand together, and r26 logged one copy a frame; for plants there is no capture. *Cure:* each hand-over takes the place behind the last one, each
kind has a buffer of its own, and if it can't grow the pass runs for both eyes, with a line in the log. `share=` isn't to be used with dev.7 to dev.11. In the test program (software driver, 30 December) dev.10's DLLs fail all the new
cases, with up to 58,336 wrong pixels: two hand-overs of the same buffers in one list, two of different ones, a buffer that has to grow in between, no room, and lists that are submitted in another order than they were recorded in. With the cure at most 8 pixels differ, by 1 of 255.

### One exposure for both eyes (30 December 2026)

*Built and tested in software and on the laptop's AMD card (dev.13, 30 December 2026), not run on an NVIDIA card or in the game.*

*Measured (`tools/lab/eyes-compare`, 101 pairs of r29 and r33):* in 97 the right eye is as bright as the left within 2 %. In four it is 6 to 8 % brighter in the picture's levels, about 15 % in linear light, sky and ground alike: r33 (dev.10) at 33, 34 and 35 s of flight 2,
while the dark splinters of "Torn nets in the right eye" are in view, and r29 (dev.9) in frame 10480 of flight 1, where nothing is torn and a man passes right before the camera. There it is over within a second, and in r33 it is gone in the pairs after 3D went off and on.
So it isn't new in dev.10, and it needs a cure of its own even when nothing is torn any more.

*Cause (static, from the shaders and r11's frame; that it is this in those four pairs is concluded):* each eye measures its own picture and glides from a value of its own. `SceneLuminance` takes the mean of the logarithms of the lit picture, weighted towards the middle, and
`UpdateExposure` sets the exposure to 0.18 / that mean. The picture is taken before the fog, on a target cleared to 0, and what is black counts as 1e-10. A torn face without light in under 1 % of the picture would be enough for 15 %; so is something near and
dark that covers more of the middle for one eye.

*How the game does it (static, from the shaders, and captured: the same in the 9 captured frames of the world out of 10; frame 5 of r11 has none of these passes):* once a frame, on the direct queue,

- `UpdateLastExposure`, early: moves this frame's value and its reciprocal to the last frame's places (`u1`, 16 bytes) and writes the same times numbers from the main block's row 71 to a second buffer (`u2`, 16 bytes);
- the lit picture is made. Both buffers are in the state for reading then. 965 shaders of the bank, the lighting among them, read `t0/space1` in just this form, mostly element 1, and 493 `t1/space1`; that these are the two buffers is concluded
  from the form, the captures don't show it. So **the exposure is read before it is written**, with the last frame's value;
- `SceneLuminance` and `UpdateExposure`, late: measures the eye's picture, glides there from `u0` (32 bytes: value, speed, aim, mean, and at 20 the value as stops), writes `u0`, `u1` and a 1x1 texture (`u3`, R32_FLOAT). `u0` goes to the CPU a frame later, from the left eye only.

`ClearExposure` writes fixed numbers. In the three frames looked at (1, 3 and 9 of r11) nothing else writes these three buffers or the texture.

*Cure:* `[eyes] share=exposure`, from Sternlight dev.13, off by default (rule `watch exposure`). Only `UpdateExposure` runs once; the right eye's own `u0`, `u1` and `u3` get what the left one's hold, 52 bytes. The early readers of the next frame are right without more: the right eye's
`UpdateLastExposure` moves on the values that it was given. Switched on in play, the picture is right in that frame, and what reads the last frame's value is right one or, for `u2`, two frames later. New in the base is the hand-over of a texture:
of one texel, in a format of known size, which is all that the game needs. Anything else, and the pass runs for both eyes, with a line in the log.

`[eyes] exposure_check=N`, for the lab, logs every N frames both eyes' value, aim and mean, and by how many percent the right eye is brighter. Without the cure that has to rise in r33's flight 2 where the pictures differ, or the explanation is wrong. With it, `eyes-compare`
has to say no BRIGHTNESS in both flights.

*Tested (30 December, dev.13's DLL 4a3781b1, whole runs of `tools/lab/eyes-test`; figures of the software driver where nothing else is said):* the test program has an exposure of the same form and something black right before the right eye alone. The measure is a camera
beside the left one with the left one's exposure. From the fourth picture on at most 8 of 230,400 pixels differ from it, by 1 of 255; without the cure at least 1,280, by up to 40, and the check's lines say the right eye is 50 to 174 % brighter. The first three pictures,
which the other cases leave out, count here too (`tools/lab/eyes-exposure`): in the exposure's fields the usual limit, elsewhere only pixels that differ without the cure as well, by 1 level. How many those are depends on the driver: 1,422 in software, 1,807 on the AMD card,
where a fixed limit of 1,500 let six cases of the whole run fail, and no other failed. With the comparison as it is now the cases `ships-*` and `expose-*` were repeated and passed on both. On the AMD card no pixel differs from the fourth picture on in the `expose-*` cases with the cure,
and the pass with its hand-over takes 9 to 14 us a frame there. Also passed: a cut, twice in one list, frames without the pass, a new size of the window, switching on (the
picture of the eighth frame with the cure is right) and off, a room that has to grow, the texture between the buffers, a texture of more than one texel (runs for both eyes), and the shipped settings with all four cures. The validation layer says nothing that it doesn't say without the
cure. With dev.12's DLL, which doesn't have it, the cases of the cure fail and those that need none pass. *Limit of the test:* the
first three frames after switching on aren't looked at (`expose-soon` looks at the fourth). By the code only the value of the last frame can be wrong there, for at most two frames, and nothing of it is kept.

*Other passes that keep something of their own in each eye (static and captured; nobody has reported any of them; nothing is changed):*

| | What | What it could do |
|---|---|---|
| Under water | `UnderwaterSkyVisAdaptation`: one value, how much sky is seen, that glides from its last value by the same formula as the exposure. In no captured frame | the whole picture under water brighter in one eye. The most alike: look here first when diving |
| Sun and fog flare | `SunFlareBlur`, `FogFlareBlur`: how much of the sun is hidden, blended with the last frame's texture. Every captured frame | the glare over the picture stronger in one eye beside a mast or a sail; part of that is right, as each eye sees another part of the sun |
| Light that bounces (RTGI) | probes and their caches (`RTGIProbeAdaptIrradiance`, `...CacheVolume`) live on from frame to frame. In 7 of 9 frames | large areas slightly brighter or of another tint in one eye, slowly |
| Clouds | `CloudFLD_UpdateFluence`, in the world, not by the camera | nothing expected |
| Depth of field | `RoundDofParamsTemporalStabilization` smooths the blur of each place, by the frame before. In no captured frame. The distance in focus comes from the CPU, as far as the shader shows | edges of the blur, not the whole picture |

Without a memory, so that they can differ but not drift: bloom, the local tone mapping (its grid is made anew from each picture), the volumetric fog, `GILocalToneMappingUpdate`, the colour tables. Denoisers, ambient occlusion and DLSS keep a history for each place, as they should.

### Near things smeared in the right eye by the motion blur (30 December 2026)

*Seen (saved pairs of r29, a screenshot of r25's flight with dev.6):* trunks, palm leaves and an awning less than about 3 m away are smeared sideways in the right eye alone, while the game's motion blur runs. The length of the smear follows the real motion, so nothing is smeared at rest.

*Measured (76 pairs of r29, 22,397 places of 96 pixels):* the offset against infinity decides. Up to 60 pixels of a picture 3840 wide (3.1 m and farther) at most 1 % of the places are clearly softer in one eye. At 60 to 80 pixels 27 % are in the right eye and 2 % in the left.
Nearer than that only 22 places could be compared.

*Not the motion vectors (measured, both eyes' motion textures of 8 frames of r29):* the right eye's differ from the left's by 0.05 pixels in the median at 10 to 25 m, and by 1.5 at 2.9 m, as the flight forward makes them. With the left eye's previous matrix it would be the whole
offset, 43 pixels there.

*Probable cause (static, from the shader):* `CalculateBlurParams*` weakens the blur of what moves only as the camera does. It takes a place from the depth with the main block's rows 83 to 86, which move for the right eye, and asks a matrix in a block of its own (`b0/space5`,
92 bytes, rows 0, 1 and 3) where that was. If the motion differs from the texture's by more than a threshold (row 4), the blur gets its other strength. That matrix didn't move, so in the right eye the difference is the offset itself: 123 pixels at 1.5 m, 18 at 10 m.
A threshold between them fits the measured step.

*Whose matrix it is (live, r37, build `6da5a37c`):* the last frame's camera. The search by value found row 0 there every time it looked (168 of 168 since the start), never this frame's. The threshold's value is still not known.

*Cure:* the rule `blur` moves the matrix. In the test program a pass of the same kind differs from that of a camera beside the left one in up to 684 pixels without the group, and with it in
at most 8, by 1 of 255 (software driver, 30 December).

*In the game (r37, RTX 5090, 3840x2160, the benchmark's flight with and without the group, six pairs each):* the group cures it, as far as these pairs reach. Counted were places of 96 pixels every 48, at 55 pixels and more against infinity, without the benchmark's panel:

| | Near places compared | Clearly softer in the right eye | in the left eye | Near places that match badly (0.5 to 0.85) |
|---|---|---|---|---|
| with `blur` | 129 | 0 | 0 | 33 |
| without | 76 | 19 (25 %) | 0 | 94 |

- A place next to a head or a post matches badly in any case, so the last column doesn't go to 0. Without the group most of them lie on a post, a bucket and a man's back that are sharp or less smeared in the left eye.
- Without the group the man's back at 100 pixels is the left eye's picture smeared by about 32 to 44 pixels more, along the real motion. With it a woman's shoulder at 160 pixels is smeared alike in both.
- Far places are equally sharp in both flights (median 1.00 to 1.01), so the group did no harm there.
- *Limits:* the places overlap by half, so there are about a quarter as many independent ones. They come from few scenes: beyond 62 pixels one thing with the group and three without. The people differ between the flights, and the panel
  covers the side where near things pass. A second look belongs to the next flight or walk with near things.

**On by default since dev.15** (`groups=` in `dist/sternlight.ini`, 30 December 2026; the packages up to dev.14 and the lab folder of `40e70ba2` have it off). With those the game's motion blur can be switched off. Shadows' shader of that name declares and reads the same rows of this block (static).

### The interface, written down for some frames (30 December 2026)

*Built and tested in software, not run in the game.* For the rule that puts markers at their target's depth: `[eyes] interface_keep=1` at the start, then `interface=N` with a new number N at any time while 3D is on. For `interface_frames` frames (120)
each call of the interface's shader (`watch interface`) is written to `interface-N/frames.jsonl` beside the log: its block, vertices, indices, list of elements and masks, textures by number and size, the target, and the main camera of that frame.
Each distinct content is a file in `buffers/`; a gigabyte is the most. `tools/lab/eyes-interface` reads it. It reads only what the CPU has written, so what the card itself writes into such a buffer is called unknown.
In r36's recordings list and textures are empty in all 1,350 calls (*measured*): the game gives the element's number in a second buffer, once for each instance, and the recorder only looked into the vertices. Now that buffer is read and written down too, and `elements` names each draw's. `textures()` in the reader gives each draw's textures; a resource's number is
good for one start only. *Tested in software,* with a second buffer whose numbers aren't the instances' own; dev.13's DLL fails that case. Not run in the game yet.
Off by default, and it changes nothing in the picture. *The folder holds pieces of the game: it stays out of the repository.*

### Steps to get there

| | What | Known | Needs a run or capture | Passes if | Risk |
|---|---|---|---|---|---|
| P1 | **Motion vectors of fixed things, and rain.** Three new groups, switched one at a time at 0.065 m: `mvp`, rows 4 and 10 of `MPHPrecomputeInstanceMVP`; `before`, row 8 of the main block; `particles`, the clip-space rule for row 9 of the particle draws' 512-byte block. The motion texture of both eyes is compared | above | the capture above | `mvp` or `before`: vectors of fixed things are 0 in both eyes, edges as smooth as the left eye's. `particles`: near streaks shift | Both may be wrong; the capture then says where to look. Nobody knows what else the material shaders do with row 8 |
| P2 | **Log lines:** name, size and format of a resource that only the left eye fills; place and number of pixels that differ by more than 10, and that pair saved once | static: both places in the code | no | the test program with a planted case of each | none for the game |
| P3 | **Lantern light:** the clip-space rule for `TiledZBinLightsRenderVolume*`, `b0/space3`, row 0, **together with** changed lamp and shadow records for the right eye. For the dark squares, on its own: the group `tiles` | above | the run itself, with a lantern within 3 m; raw values of the decals' `b0/space4` | edges of lamp light on the deck shift like the deck; no dark squares at the mast's lantern at 0.065 m | wrong tiles: missing or needless light. A group of its own |
| P4 | **Submission under 0.44 ms.** The fourth build has the answers to test: 16 blocks at a time, and `tails=1`. *Measured in the game (r19, DLL 39b378ea):* 3.4 ms a frame, and 1.5 in r16. Finding the blocks fell from 0.37 to 0.15 ms, but **reading them rose from 1.05 to 3.1 ms** with a quarter more blocks (2,145). On the RTX 5090 the offline test says 0.46 ms, so it doesn't show this: its constants lie in system memory. **Probable cause then:** r19's threads took 2 blocks at a time, r16's 16; r20 shows that this is a small part of it (0.90 against 0.83 ms, "Why the reads were slow"). *Measured outside the game (28 December, RTX 5090, CPU reads of the card's memory, idle card, so only ratios count):* 2.94 MB on six threads took 6.6 ms with r16's loop, 13.0 with r19's, 7.2 with r19's at 16 at a time, 15.2 with 64-byte loads; the 330 KB that `tails=1` leaves took 0.2 ms, and all of it from cached memory 0.1 | the figures of r16 and r19 | timers in the game | the log's three figures add up to less | none for the picture |
| P5 | **DLSS for each eye** (below) | **done** (live, r20 to r22): both succeed, equally sharp, also after a change of level | while turning | two evaluations a frame, each with result 0; the right eye as sharp as the left at rest and while turning | wrong states or a second feature the library refuses. 3D then goes off, as today |
| P6 | **Output for the monitor and screen depth** (below) | live in the lab (r22): two whole halves, HUD whole in both, `convergence` 3 and 0 | the person's screen | each eye 1920x2160 in a 3840x2160 window; the log names display and layout | a split window with a flat picture, or the reverse |
| P7 | **HUD, menus, loading, map, cutscenes** | live: compass and quest marker sit at the screen's depth in both eyes; menus, three loads and Quit to Desktop with 3D on (r23, one fault: Edward half dark in the right eye as the loading screen appears) | map, cutscenes (start B) | nothing black or doubled in one eye; 3D stays on through a load | loading makes new buffers, and each batch starts the right eye again |
| P8 | **Frame rate** | 62.2 pairs at 1080p (r20); at 3840x2160 half side by side 56.4 with DLSS Performance and 50.7 with Quality (r22) | `[times]`; the card's load at 3840x2160 (1080p: 84 %, r23) | 60 pairs a second, or 45 with frame generation at 2x (judgement) | 60 is missed at 3840x2160: "Sharing work between the eyes" |
| P9 | **Mod Sternlight:** options page, `mode=auto`, an hour of play including the ship and a town | packaged and tested offline ("The mod Sternlight" below); installed nowhere | a start of the package, then long runs | no lost device, video memory level | the noise at distance 0 and the unmoved groups `cull` and `mph` |
| P10 | **Pieces missing beside a nearer thing** (right eye only): group `mphdepth`, the place from which micropolygon culling asks the depth pyramid. Then, on its own, `passdepth` (instances, terrain). Not the group `hair` | offline: ANVIL12_VIEW.md, "Pieces missing" | the test below | the cloth on the rail is whole at 0.5 m | changes only what is drawn (static). r8 moved these rows among many others and hung |

**The test that decides P10.** One start with one eye (`anvil12-view`, r13's DLL, which has run cleanly in r18; only the rule list is new), photo mode, the same place on the ship, ray tracing off, marks off. Stop at the first Xid.
Prepared and rehearsed against a fake game; not run.

| | Groups, distance | Passes if |
|---|---|---|
| 1 | `main`, 0.065 m | the hair is brighter than at rest, the back beside it isn't. It shows the fault, not a cure |
| 2 | `main,mvpbefore,mvpnow`, 0.5 m | the holes are there (r18: 4.5 to 6.7 % of the cloth's patches gone, none at 0.1 m). If not, steps 3 and 4 say nothing |
| 3 | with `mphdepth`, 0.01 m | exactly rows 7 and 6 move, in every block of both shaders |
| 4 | with `mphdepth`, 0.5 m | the cloth is whole, shifted by about 200 px. If holes stay, the cause is another one: capture that frame |
| 5 | with `mphdepth`, 0.065 m | nothing is lost; the hair is as in step 1 |
| 6 | without `mphdepth`, 0.2 and 0.3 m | the hair's straight cut stays at the same x while the head moves: the rectangle is fixed |
| 7 | with `mphdepth,passdepth`, 0.01 and 0.5 m | nothing is lost that was there in step 4 |

After that the same groups in the second-eye build at 0.065 m, right eye against left, at something within 1 m of the camera. r13's DLL doesn't record scissor rectangles, so the second man's own rectangle stays open until a newer DLL captures a frame.

P1 to P4 can share one start. After P5 and P6 the person can try it. Ray tracing stays off until then.
**One wrong picture after a live change is acceptable** (coordinator, 2026-12-28): changes of distance or groups needn't be seamless. Writing over a block that the GPU may still be reading stays forbidden, because that can hang it.

### DLSS for each eye

Players will use DLSS, so TAA is only the first check.

- **Captured:** Resynced calls Streamline once a frame, for viewport 0, with colour in, colour out, depth and motion vectors in the call. The HUD comes later.
- **First way, taken from Mirage** (`bifrost_game_ngx.cpp`, live there): below Streamline, at the exports of `_nvngx.dll` (create, evaluate, release). Each DLSS feature of the game gets a second one with its own handle and history, evaluated on the right list with that eye's textures. The game's model and quality stay in use.
  Streamline should end up there too (inferred, not seen in Resynced).
- **Second way:** a second Streamline call for viewport 1, with constants and options of its own. Only if the first doesn't work; whether this Streamline takes a second viewport is unknown.
- The jitter is the same in both eyes. History is reset for both at a cut, and for the right eye when it starts again.
- The base refuses 3D today while DLSS draws. That refusal goes only when both evaluations are confirmed in the log.
- **It depends on P1:** r17 showed the same fault with DLSS.
- The game's own frame generation stays off in a start with 3D: the mod sees to that ("Frame generation in 3D" below). Ours is built, and off until it has run in the game.

### Output, screen depth and the display

- **The monitor doesn't need a wider picture.** Origins sends it half side by side: the game's window is 3840x2160, each eye is squeezed to 1920x2160, and a window tag tells HypXRland to split it. For Resynced this means that our last step writes both eyes into the game's own back buffer. `show=middles` already does nearly that, but cuts instead of squeezing.
- **Full width** (3840x1080 for a stream or glasses) needs a swapchain twice as wide or a one-eye window. It comes after P6.
- **Screen depth.** Today everything lies behind the screen or on it, because the eyes look in parallel. First version: shift each eye's picture sideways by half the parallax of the chosen distance, after DLSS and before the HUD (`ComposeUICompute`), so that the HUD stays at the screen.
  At 0.065 m and a screen at 3 m that is about 14 of 1920 pixels for each eye, and a strip as wide is lost at one side (calculated with r5's projection). Later: an off-centre projection, which loses nothing but needs rules for every matrix that contains one.

### The mod Sternlight

Packaged 2026-12-28 for product 66088 (`scripts/package-port blackflag GAME_INSTALL`): 0.1.0-dev.1, and after its reviews 0.1.0-dev.2 and 0.1.0-dev.3. 0.1.0-dev.4 (29 December 2026) is dev.3's own DLL with other defaults, so **its log says "Sternlight 0.1.0-dev.3"**. 0.1.0-dev.5 (29 December 2026) is dev.4 with two fixes: who owns shared memory when the right eye starts again, and descriptor heaps whose CPU handles overlap. It ran in the game once (r24, *live*), with the game's frame generation at 2x from the start, and the right eye stood still. 0.1.0-dev.6 is dev.5 with the cure and a watch for that ("Kept off" under "Frame generation in 3D"). **None of the others has run in the game, and none is installed anywhere.** It is the lab's second-eye build compiled a second time: same sources, other file names (`sternlight.ini`, `sternlight.log`, `sternlight-rows.txt`), other defaults, and no lab-only guard. The lab's own build keeps the guard.

- **Without 3D it does nothing.** 3D is off by default. If `[stereo] mode` is `off`, or `auto` and Quiver hasn't started the game for a 3D display, no call is hooked and no thread is started: the DLL reads its two files, writes a short log and passes every call on.
  *Tested offline* for `off`, `off` changed while running, `auto` without Quiver's variables, and `auto` for a 2D display: the picture is the same to the bit and Quiver is told nothing.
  The price: switching from Off to On needs a new start. On to Off works at once, and back on again too.
- **`auto`** follows only Quiver's display variables. A start without them counts as 2D, also on a 3D display.
- **Shipped since dev.4:** groups `main,mvpnow,mvpbefore,particles,lamps,tiles,hairlight,hairmask,debris` and `lamplight=1` (all together in the game in r21 and r22; up to dev.3 only the first four), 65 mm between the eyes, screen at 4 m as in the other games, half side by side, the right eye's DLSS on. The GPU's copies (`tails`) stay off. DLSS for the right eye and half side by side have run in the game as the lab build (r20 to r22), not yet as this package.

**What stands in the way of 3D, and who handles it**

| Setting of the game | Without touching its settings file | Otherwise |
|---|---|---|
| Frame Generation | **handled:** kept off for the whole start, whatever the menu says (next part) | - |
| DLSS, every quality level | **handled:** the right eye gets a new DLSS when the game makes one. The mod changes no render size | - |
| Ray tracing | **told, not handled:** no 3D while it is on, and Quiver says "3D doesn't work with ray tracing yet. Set it to Off on Quiver's page and start the game again." | "Ray tracing at startup" |
| Output size other than the display's | **told:** if the window doesn't fill the display or has another shape, the picture stays flat and Quiver says why. The same shape but smaller works; the line "3D on this display" then names the sharper size | "Picture width / height at startup" |
| Windowed, borderless, fullscreen | nothing to do as long as the window fills the display; else told as above | - |
| Motion blur | works on each eye's own picture and motion (inferred). **Not looked at in 3D with both eyes.** It is in the binary save, not in the ini, so we don't change it. **Told** when it is on (since dev.2): Quiver's line "3D on this display" then ends with "Motion blur is on: try it off if edges look smeared" | - |

The options in the last column are Quiver's: it writes the game's `ACBlackFlag.ini` before a start and can take the change back. None has a value unless the person chooses one, or the preset **"Odyssey 3D"**: `sbs`, 3840x2160, ray tracing and Frame Generation off. Until dev.6 the preset set `auto`, which would have stayed flat without a word: Quiver gives the game's Steam copy no `QUIVER_DISPLAY_*` (reported by the coordinator, 2026-12-29). With `sbs` every start is in 3D, also on an ordinary monitor. The mod keeps the picture flat there only if Hyprland answers it; in the person's start, from Steam, it can't reach Hyprland (the coordinator's finding, 2026-12-29), and then an ordinary monitor shows both halves. The page says so. *Tested offline:* `mod-preset` (Hyprland answers), `mod-unreached`, `mod-silent` and `mod-valve` (it doesn't: flat for at most 2 seconds, then the pair for good). The keys are those that the lab has written for each run, and the game obeyed (live). Through Quiver they haven't been written yet.
The person's copy says 5120x1440, ray tracing Standard and Frame Generation 4x, so without the preset or two changes in the menu 3D will stay flat and say so.

- **Ray tracing is recognised** by three signs, and `[eyes] tracing=1` lifts the refusal. The shipped ini sets it since dev.15. From dev.7 to dev.14 it didn't name the key, because Quiver's page shows every key it finds there; without the key the refusal holds (the DLL's default):
  - the game's `ACBlackFlag.ini` has `gi_mode` above 0. It is only read, again whenever it changes, so 3D doesn't come on in the main menu before the first load would end it. *Unknown:* when the game writes the file after a change in its menu. If only at its end, 3D stays off until the next start, which is what the sentence says;
  - a list builds or copies a structure to trace against: at most one a frame with "Standard" (captured), none with it off (live, r16 and r19);
  - a list uses a shader that asks for rays, by the compiler's flag in the shader (Resynced traces only from compute shaders, static), or a ray tracing pipeline. *Checked:* 37 of the game's 6,050 captured shaders have the flag, exactly those that ask for rays. In the eleven captured frames with ray tracing on and draws, such a shader ran in nine, but a build in only four, so builds alone, dev.1's only sign, can be missing. In two (r11, frames 6 and 7) both are missing: a pause does happen. In the four frames with ray tracing off there is neither.
- **No list with ray tracing runs for the right eye** (dev.2; in dev.1 the first frame did). A list is recorded before it is sent, so when the first one is sent it is known; from there on the frame is the left eye's alone, and 3D goes off at its end, also while 3D is just starting. It comes back after 30 quiet frames at first, then after 600 and 1200, and after the third time only when 3D is switched off and on.
  *Limits (static, from the review):* while 3D is off, a shader that asks for rays is noticed only as a list's first, so "quiet" is then judged mostly by builds; it can cost one of the three tries, never a list for the right eye. A bundle that traces doesn't mark the list that runs it; whether Resynced has any isn't known.
  *Tested in software:* ray tracing that begins in 3D, while 3D starts, that pauses and returns, that comes again and again, and that only the ini announces. With the stop left out on purpose, the log's own check notices it.
- **A window that can't show a pair where it is** (a 2D display, wrong shape, not split) costs one eye only: after three seconds 3D goes off and all copies are given back, and it comes on when the window could show a pair. In dev.1 both eyes went on being drawn. *Tested in software* with a stand-in for HypXRland's socket that changes the display to 2D and back, not with a real one.
- **Motion blur is recognised by its pass** (`watch motionblur` in the row list). *Captured:* it ran once a frame in all 12 frames of the world with the option on, and not in the one frame with it off. It is also missing in two frames of a scene with another field of view, so its absence says nothing, and Quiver is never told "off". "On" needs the pass in each of 120 frames. *Unknown:* whether something else in the game uses the same pass with the option off.
- **DLSS levels:** *tested offline with a stand-in for NGX,* 3D staying on: three changes, each with a new feature and a new texture for the result, once at 70 % of the picture's size, as the game's own "Performance" does. The right eye is that of a camera beside the left one after each, and its history begins anew each time. If the new feature can't be made, 3D goes off and the left eye is as without the mod.
  The game probably makes its heaps anew too when the level changes; then the right eye starts again, which is tested on its own. Not tested: NVIDIA's DLSS. Whether there is room for the second eye is checked when 3D comes on, not again at a change to a higher level: beside 5.2 GiB more at 3840x2160 with Quality (calculated above) that matters only below 24 GB.
- *Tested offline* (`eyes-test picture`, in software, 28 December 2026; dev.3 also on the laptop's AMD card, see the end of this list): the package's DLL with its shipped file, started for a 3D display: both halves, the layout and the readouts told to a stand-in for Quiver; off and on again; and since dev.2 all that is said above.
- *On a card* (dev.3, the laptop's AMD card, 29 December 2026, nothing about a card in the kernel's log): in two parts, 00:22 to 00:35 and 00:42 to 00:45, each run of the picture half that a card gets has passed, but for the two in which 3D is refused for lack of memory. The first part ended when the run with a display that turns 2D and back met the test's own time limit; the second has it whole, with readable upload memory (`cached`), the GPU's own copies of constants (`tails`) and the `show` settings.
  With dev.2 that same run stopped after two seconds with "the GPU did not finish", while 3D was starting, without a kernel message. The test had hidden gamescope's socket from its Vulkan layer. Since the socket is there it hasn't happened again (two runs). That this was the cause is inferred, not proven.

### Ray tracing in 3D (r44 and r45, 30 December 2026)

*Live and measured*, RTX 5090, 3840x2160 for each eye, DLSS Quality, DLL 40e70ba2 with `[eyes] tracing=1` and the group `clusters`, ManualSave02 at Gibara's harbour. Ray tracing was set to "Standard" in the game's menu while 3D was off. r39 ended before that, because of the lab script.

- **Equal at distance 0:** with ray tracing as without it, before and after the camera moved (10 or 11 comparisons each): at most 0.0051 % of the pixels were more than 10 of 255 apart.
- **Ray passes:** in steady 3D the right eye got as many as the left in every report read (19 in r44, 2 in r45).
- **Eyes apart, looked at:** standing and walking, before and after 3D off and on. No fault seen; average brightness of the two eyes within 1 % (r45, four pairs, one of them without ray tracing).
- **Refusals:** one in each start, in the menu while the setting changed and 3D was off ("it isn't known that the CPU has placed what rays meet", more than 65,536 of them). Each passed by itself after about 16 s. None with 3D on.
- **Frame rate** (r44, one measurement each of 20 s in 3D and about 26 s flat, no generated frames, nothing shared between the eyes):

| | 3D, frames for each eye a second | Flat |
| --- | --- | --- |
| Ray tracing "Standard" | 38.6 | 73.4 |
| Off | 42.1 | 85.0 |

**Not tried in the game:** loading a save with ray tracing on; changing the setting while 3D is on; ray tracing with generated frames; other places and times of day. Both starts ended before the first two because the lab script didn't recognise a page (a sunlit wall behind the compass in r44, a list with a single save in r45).

### Frame generation in 3D

**Now: kept off.** The game's generator makes frames from one picture, the left eye's, and from a back buffer in which our pair already stands. In a start with 3D the mod therefore answers for the game's switch (`anvil12_eyes_framegen.cpp`):

- Streamline's `slGetFeatureFunction` hands out `slDLSSGSetOptions`; the mod's stands in front. It passes the game's options on with one change: the mode is "off", what the game itself sends for Off. Everything else about Streamline stays. If generation is off when the game starts, there is no DLSS-G queue, no presenting thread of its own, no picture between ours.
- **If the game starts with it on, Streamline's detour stays, also while it is held off.** The game draws into a buffer of Streamline's, and DLSS-G's own queue (priority 100) copies that into the window's, one of six (*captured,* r11). Up to dev.5 nothing on that queue was repeated, so the right eye's version of the window's buffers only changed when the right eye started again: in r24 it stood still for minutes (*live,* 29 December 2026; "What r24 showed").
  Since dev.6 the lists on NVIDIA's queue are repeated like the game's, as long as its generator is held off. *Tested in software* with a stand-in that takes the same way, presenting from the game's thread and from another: the window's right eye is the one drawn in that very frame. dev.5's DLL fails the same runs.
- **A watch for a right eye that stands still,** whatever the cause (dev.6). Every fourth frame 16 rows of both eyes are compared with what the same buffer of the window held before, while the window shows a pair. When the left eye has changed in at least four rows 30 times and for 2 s, and the right one never, 3D goes off, the log says so ("time 1 of 3"), and it is tried again after 600 frames. After the third time it stays off until 3D is switched off and on, and Quiver tells the player. A new start of the right eye begins the count anew.
  *Tested in software:* with the cure left out it ends 3D three times and stays off; if the right eye stood still only once, 3D comes back and stays; in no other run of the test does it speak up.
- It holds **from the start of the game to its end,** also while 3D is switched off in between or refused, because turning DLSS-G off while it runs crashed the unmodified game (r1, r7). The menu goes on saying "DLSS 4x"; Quiver's line "Frame Generation in 3D" says that the mod keeps it off.
- **Second layer:** a queue made by `sl.dlss_g.dll`, FSR's or XeSS's generator, recognised by the caller, or by its high priority as before. When such a queue gets work, 3D goes off or doesn't come on, with a sentence for the player. FSR's and XeSS's generators aren't held off, only recognised.
  Since dev.2 the generator must ask for the queue itself: only our own code, Direct3D and Streamline's `sl.interposer.dll` and `sl.common.dll` may stand between. One further down the stack no longer counts, so a queue that the game makes under it stays the game's. And work on NVIDIA's queue is no reason against 3D while the mod keeps its generator off. That holds only once the game has got its switch from the mod (dev.3; in dev.2 it was enough that the mod was ready to give it). If the game gets it another way, work on that queue ends 3D. *Tested in software,* each with a stand-in.
  A queue that is known by its priority alone is still a generator's: the game's own had priority 0 in every log so far.
- *Tested offline* with stand-ins for Streamline and for FSR's library: options of versions 1, 3, 5 and an unknown one arrive with only the mode changed; the game's own copy is untouched; 3D goes off when a generator's queue works and comes back after it. **Not seen in the game:** that it asks through this function (NVIDIA's header does), that it accepts being off, and the names on the stack. The log says "the game's switch for DLSS frame generation is followed" if the first is so.

**For both eyes: has run in the game's lab, off by default** (29 December 2026; `anvil12_eyes_generate.cpp`, `anvil12_eyes_present.cpp`). `[fg] enabled=1` in the settings file at the start of the game brings it in; for the lab build `[eyes] generate=1`. Without that nothing of it runs, and the swapchain stays as it was. On Quiver's page: Frame Generation (from the next start) and its multiplier (live).

- **In the game** (*live,* r26, build 479e23c0, RTX 5090, 3840x2160 with DLSS Quality): NVIDIA's generator works for both eyes at 2x and 4x. 41.5 pairs a second without it; then 65 to 77 pictures a second at 2x and 125 to 151 at 4x (*measured,* the mod's log). At 4x, once steady, they came 6.6 ms apart with a standard deviation of 0.4. Nothing about the card in the kernel's log.
  *Seen in its pictures:* while turning at 2x hair, ropes and rain have a fringe of single dark and bright pixels, and the compass shows its marks twice in both eyes; at 4x, standing, one thin rope had a kink. That the generator causes this is likely, not proven. 3x and a start with the game's own generation off in its menu ran in r27 ("What r27 showed"). Not run: `hudless=1`.
- **Dynamic resolution** (*static*): each change of the size that DLSS draws at makes the generators anew, after waiting for the card. One change of the quality level is fine; many in a row would interrupt generation again and again. Leave it off.

- **What happens.** Our own Direct3D queue owns the swapchain, and the game draws into buffers of ours. Both eyes are packed into them as before. Then each half goes to its eye's DLSS-G feature, with a history for each, and a thread of ours shows the generated pairs and the drawn one at even steps. A pair is shown whole or not at all.
- **Multiplier.** 2x to 6x, and no more than NVIDIA's library reports for the card (an RTX 5090: 6x). `multiplier=` in `[fg]` sets it, live: a number, or `auto`; Quiver's page writes that. With `0` the game's own menu decides, where "Automatic" counts as the number that the game sends with it.
  - *Changes cost nothing on the way down.* The two generators are made for the largest number that was asked for, with `auto` for its upper limit, and take any smaller one from frame to frame with their history (*measured in Origins* with the same library, 310.9.16; in Resynced not yet seen). Going above what they were made for makes them anew, once: one drawn picture then stands alone. If a library refuses a smaller number, they are made anew for each, and the log says so.
  - *Memory* (calculated): 33 MB for each generated picture between two at 3840x2160 and each of two sets, so 332 MB at 6x and with `auto`, 66 MB at 2x. What NVIDIA's own part takes at 5x and 6x isn't known.
  - *Time on the card* (calculated from 1.8 ms for a pair, below): about 7 ms for each drawn frame at 5x and 9 ms at 6x. So the game draws fewer frames the more are generated.
- **`multiplier=auto`** (`anvil12_eyes_auto.h`; *never run in the game*). It picks the smallest number with which the pictures reach the display's rate, or `target_hz`, between `count_min` and `count_max` (2 and 6). With 165 Hz that is 5x for 30 to 37 drawn frames a second, 4x for 37 to 49, 3x at 60.
  - *The rule is Origins'* (FRAME_GENERATION.md, `count=auto`): up when the game is more than 10 % short of target / multiplier for two seconds; down when it could do 15 % more than a lower number needs, for three; a way down that is taken back within 6 s stays closed for 10 s, then 20, 40, 60.
  - *Three things differ,* because Resynced draws 30 to 40 frames a second in 3D. Both ways go straight to the number that fits: from 2x to 5x one by one would take 8 s, and a menu after a slow load would stay at 27 frames a second for as long. A slow start of a cutscene, up to a second, changes nothing; of two slow seconds the better one counts (*tested* with made-up games, `tools/lab/auto-test`). Origins ignores seconds below 60 % of the cap as hitches; here that would hold the game at 2x for good, so a second counts by its usual frames instead, and only below 12 a second it counts as loading. And the limit is 6x, not 4x.
  - *What the game could do* can't be seen from its frame rate while it is held back. Its own time is the time between two presents without the waits, ours and Reflex's (the mod stands in front of `slReflexSleep`). But Reflex also waits when the card is the slower one. So the card's time counts too, from the first list after a present to the last generated picture, by its clock; the longer of the two decides. That needs a game that presents from the thread that fills the queue, as Resynced does with its own generator off. Otherwise only the first is known: then it comes down by one at a time, and what was in vain becomes rare.
  - If the game doesn't wait for Reflex through the mod, Reflex isn't given the longer time either, and our own wait does it: else nobody would know how long was waited. The log says which: "the game waits for Reflex through us".
  - *Pacing over a change.* The present thread spreads a frame's pictures over the time that the game will take from now on, not over the mean of the last ones, so the distance between pictures stays that of the display.
- **Rate.** The game is held so that all pictures fit the display's rate (`target_hz` sets another). The waiting belongs before the game reads the player's input, so the time goes as `frameLimitUs` into the game's own call of `slReflexSetOptions`, and only ever makes it longer. Our wait at the end of a frame stands behind it. *Not known:* whether the game makes that call in each frame. If it calls only when a setting changes, our own wait does the work, and with it comes more delay. The log says how often it calls and what it asks for.
- **HUD, as it comes: the generator gets the finished picture, HUD and pointer included.** The HUD has no motion of its own in what DLSS gets. Over a moving scene its edges can therefore wobble or leave a shadow in generated pictures; standing still it can't.
- **HUD apart: `[fg] hudless=1`, off by default, never run in the game** (`anvil12_eyes_hud.cpp`; the shared option `fg.hudless` elsewhere). The generator gets the picture without the HUD, and we put the HUD over what it makes.
  - *Where the picture comes from.* Resynced draws its HUD into a picture of its own, and one compute pass (`ComposeUICompute`) puts it over the finished scene (*captured,* r5 and r11). Right after that pass it is recorded once more on both eyes' lists, with an empty HUD and another place to write to. So brightness, vignette and sharper scaling are in the result as the game does them. The pass is known by its shader (`watch compose` in the list of rows). If anything about it isn't as expected, that frame goes as it comes, and the log says why once.
  - *How the HUD gets back.* Where it covers all, a generated picture shows the drawn one to the bit; where there is none, the generator's to the bit; between the two, the drawn picture plus the change of the scene behind it. That part is near, not exact: the game's gamma curve comes after the blend (*static*). What the game draws into the window after that pass (four small quads whose meaning isn't known) and our pointer are found by comparing the finished picture with what the pass left. There the drawn picture is shown.
  - *A frame without the pass* (a cutscene or the map, perhaps) begins the generator's history anew and shows its drawn picture alone; so does the return, after ten frames that have it.
  - *Tested in software* (`tools/lab/eyes-test hud`) with a stand-in for the pass, the four quads and the generator. Every picture that is presented is looked at, each eye by itself, and the scene behind the HUD moves and differs between the eyes.
    - An opaque part of the HUD and what is drawn after the pass are in every generated picture as they were drawn: as many pixels, in exactly that colour, at that frame's place, and no second one beside them.
    - Where there is no HUD, each picture shows to the bit what the generator made in a run without one. A half covering and an adding part are the drawn picture plus the change of the scene behind them, to 2 of 255. An opacity that is 2 % off is noticed, 1 % isn't, and neither is an error of 20 % in how much of the scene's small change shows through.
    - At 4x and 2x, with the eyes on the other sides, with `hud=nearer`; with the pass missing for 30 frames, running twice, and its views written anew after recording; `hudless` off and on, 3D off and on. What the game draws stays the same to the bit.
    - A HUD that goes through the generator is noticed, and so are quads through which the scene shows.
    - *On a card:* the first run on the laptop's AMD card (29 December 2026, 15:23 to 15:50, a build before the last changes) **failed in three of these runs,** at 4x, with `hud=nearer` and with the eyes on the other sides. No fault in the kernel's log, and every other case passed. In all three the adding part was 3 of 255 too dark at single pixels, where the test allowed 2. There the scene is so bright that the drawn picture is itself cut off at white, 2 below the plain sum, and the generated one lost 1 more. The test compared with the plain sum. Now it compares with the drawn picture, and the saved pictures of that run pass; that check needs no exception for white any more.
    - *Not covered:* the game's own pass, its quads, and real generated pictures.
  - *Limits.* The HUD moves only with drawn frames. Marks that stick to a place in the world are therefore off by up to 26 of 1920 pixels at 4x, in a turn of 90° a second at 60 drawn frames a second (calculated). For the lab `[fg] hud=nearer` gives each generated picture the HUD of the drawn one nearer in time: 17 pixels. The blur that the game puts behind some panels is part of the scene and stays with the generator. With HDR, and in the variants of the pass that write a second picture (`SkipPresentFinalComposite`) or run as a pixel shader (never seen), the HUD goes through the generator as before.
  - *Cost:* about 0.25, 0.33 and 0.41 ms for each drawn pair at 2x, 3x and 4x on an RTX 5090, and about 330 MB more at 3840x2160, up to 265 MB more than that if the card is eight frames behind (calculated from bandwidth and sizes, not measured).
  - *For NVIDIA's generator itself.* It also takes such a picture as "HUDLess", beside the finished one, and mixes the HUD in by its own rules. The picture is kept in the form for that, so this can be tried later. We don't yet, because then nobody could promise what happens to the HUD's pixels.
- **When something fails,** a feature that can't be made or an evaluation, 3D goes on without generated pictures. Quiver's line "Frame Generation in 3D" says why. Off and on again tries anew. The history begins anew after a change of distance, groups, size or multiplier and whenever the right eye starts again, and then the first picture is a drawn one.
- *Tested in software* with stand-ins for NVIDIA's generator and Streamline (`tools/lab/eyes-test frames`). Every picture that is really presented is looked at. Each carries its frame's number, and the stand-in mixes the last two by its place between them.
  - 2x to 6x come in order, in both halves, none left out, 4x and 6x also as fast as the machine goes. No two threads present at once.
  - Gaps at 12 to 24 ms have a standard deviation of 3 to 6 % of their length on the laptop's processor, and none was longer than 28 ms (2x to 4x, steady run).
  - What the generator is told of each eye's camera, now and a frame before, agrees with the test program's to 0.0005. Motion and depth lie where the shifted picture does, with the eyes swapped too.
  - The menu's 2x, 4x and off; the cap at 30 a second, by Reflex and without; a lens that changes evenly; another size; 3D off and on; generation off and on; another distance; the right eye starting again; frames without DLSS; a generator that can't be made or fails on the way; the swapchain given back, or the program ended, while pictures are waiting.
  - A shared history and unshifted guides are noticed. Validation finds no wrong texture state and nothing destroyed while in use.
  - Together with `share=splashes` both eyes are the same to the bit as without generated pictures.
- **5x, 6x and `auto`: tested in software only. None of it has run in the game, with NVIDIA's generator or on a card** (30 December 2026, dev.11, commit f08b52f, DLL b6d7e97a; stand-ins as above, on the laptop's processor).
  - *Passed* between 03:42 and 03:53, on the quiet laptop (load below 6, most of it the test): `eyes-test number`, all 11 cases, and `eyes-test frames`, all 47. `hud`, `mod` and `picture` were not run with dev.11. dev.12 has the same code for frame generation, and its whole run (`eyes-test picture`) includes all of these cases; it is still to come.
  - *Fixed numbers:* at 5x a pair every 16.1 ms and at 6x every 13.4 ms, each with a standard deviation of 0.7 ms, the longest gap 24 ms.
  - *Changed on the way,* 4x, 6x, 3x, 5x, 2x, 4x: the generators are made anew once, for 6x, and only there the history begins again. If the library makes at most four pictures between two, 6x becomes 5x. One that takes no smaller number is made anew for each.
  - *`auto` with a target of 100 a second:* with much to do it went from 2x to 6x at frame 75, with little to do down to 2x, then up again to 6x, with one history throughout. Reflex waiting or our own wait makes no difference to that. The limits, a fixed number in between, 3D off and on, and another size for DLSS or the window work while it chooses.
  - *Two cases failed in an earlier run,* `number-auto-2` and `number-auto-1`, at 02:00 the same night: the number didn't come down while the game had little to do. That was no fault of the mod. Others were compiling (load about 25), and even at 6x only 60 to 90 pictures a second came, not 100, so there was nothing to come down from. That run had an earlier build, but the rule is the same in both, and on the quiet laptop both cases passed. These cases depend on time: run them only when nothing else works on the machine.
  - *Open:* what the card needs at 5x and 6x, how such pictures look, and which number `auto` settles on in Resynced. The shipped number stays 2x until `auto` has run there.
- **Under Streamline's own swapchain.** If the game starts with its generator on, Streamline's stays between the game and the window ("Kept off" above) and ours lies under it. *Tested in software* with the same stand-in as there: 4x comes in order and at even times, presented from the game's thread or from another, also after another swapchain. 
- **Which motion, depth and camera belong to a picture** is known by the thread. With its generator off Resynced presents from the thread that sent the frame's last work, right after it (*captured,* r5 and r11, seven frames), so the newest are the picture's. If another thread presents, the game can have sent the next frame already; then the older of two are taken. Each waiting frame has motion and depth textures of its own (three to four sets, six at most), because the game writes them on another queue than the one that generates.
  *Not covered:* a game that presents from another thread and is a frame ahead from the first frame on. Its pictures would get the next one's motion, and nothing would notice.
- **If NVIDIA's generator runs all the same,** because the game's options are of a form the mod doesn't know, 3D ends. The game's queue then waits for work that another thread has yet to send (*captured,* r11), and while we change over we hold that thread back. The end of 3D could so stand still for 3 s at a time. It now waits 50 ms at most and lets the thread go between the attempts. *Tested in software:* the longest present took 3,014 ms before and 66 ms now.
- **When a frame's textures are free again.** Each frame's motion, depth and views wait for two fences: one on the queue that DLSS ran on, one on ours after its picture was made. Before, they waited for ours alone (*found by reading,* 29 December 2026): with DLSS on another queue, several frames ahead, a change of size could have written over a set that the card was still reading; and after another swapchain some stayed taken for good. *Tested in software:* fourteen swapchains in one run. The other case has no test. A mark of the same kind was wrong for the right eye's DLSS: if the game recorded a new one just as the right eye started again, its list ran for the left eye alone, and the right eye's DLSS was used though the card had never made it. *Tested in software,* with and without generated frames: it is made again.
- **Not covered** by the tests in software: NVIDIA's generator (r26 above); Streamline's own hooks around the swapchain; HDR (ten-bit pictures are told as SDR, floating-point ones aren't generated); PC Latency's marks, so Reflex counts the drawn frames only and NVIDIA's overlay may show a wrong delay.

**The design.** The base is Fanous's: one DLSS-G feature with its own history for each eye, a pair shown only when both are ready, and a present thread that spaces the pairs evenly (FANOUS.md, "Frame generation"; live in Mirage, r31).

| | In Mirage | In Resynced |
|---|---|---|
| Motion, depth, jitter | copied from each eye's DLSS call | the same place, `anvil12_eyes_dlss.cpp`, which already has both eyes' textures. The game tags another motion texture for its own generator (captured, r11); whether it does so with the generator held off is unknown, so we don't count on it |
| Camera | the upscaler's constants, moved per eye | the main block that the base reads each frame, moved by the eye's distance |
| Picture without the HUD | drawn a second time from the interface pass | `ComposeUICompute` recorded once more without the HUD, on both eyes' lists: `[fg] hudless=1`, built, off by default |
| Screen distance | an off-centre projection | the picture is shifted after DLSS, so motion and depth have to be shifted by the same share of their width in the copy, or generated edges are off by as much: 21 of 3840 pixels for a screen at 4 m (calculated) |
| Finished picture | full width | **squeezed first, then generated:** each eye 1920x2160. Half the pixels to generate, hold and copy. The render size stays full |
| Swapchain | Fanous's, under the game | ours sits under Streamline's, at the factory of DXVK. That works only while the game's DLSS-G is held off, or two present threads would meet |
| Holding the game back | target rate / multiplier | the same, before the game's present; its own limiter stays free |

- **Cost:** *measured in Mirage (r31):* 1.7 to 2.1 ms for both eyes at 1920x1080 each, 2x. 1920x2160 has twice the pixels, so about 3.5 to 4 ms at 2x (calculated, if it grows with the pixels); unsqueezed twice that.
  *Measured on the test scene (29 December 2026, RTX 5090, no game):* 1.7 ms for both eyes for each generated picture in the fastest cases, 1.8 ms at 4x, so about 5.3 ms for its three. **Not settled:** nearly equal cases took up to 8.7 ms, probably because the card clocks down between such short bursts (its clock wasn't recorded). The game has to show it.
- **DLSS-G takes a picture squeezed to half its width,** with motion and depth in the drawn shape (*measured, 29 December 2026, RTX 5090, library 310.9.16, a test scene, no game; 0 Xid*). NVIDIA's guide neither allows nor forbids it.

  | Two eyes, a feature for each | Edges beside their place: middle, nine of ten | Difference from the truth, of 255 |
  |---|---|---|
  | full width, 3840x2160 | 0.07, 0.21 pixels | 0.25 |
  | **squeezed, 1920x2160,** motion and depth 2560x1440 | 0.04, 0.13 | 0.34 |
  | squeezed, motion and depth from 1280x720 to 3840x2160, or 1280x1440 | 0.04, 0.12 to 0.14 | 0.32 to 0.35 |
  | squeezed, 4x | 0.03 to 0.04, 0.12 to 0.13 | 0.33 |
  | squeezed, shifted for the screen's distance, motion and depth shifted too | 0.04, 0.12 to 0.13 | 0.34 |
  | the same, motion and depth not shifted | 0.04, 0.13 to 0.15 | 0.42 and 0.48 |
  | wrong scale of the motion (meant to fail) | 0.12 to 0.13, 0.39 | 0.66 |
  | no motion at all (meant to fail) | 0.07, 0.30 | 0.59 |

  Its own look at the picture makes up for much, so the last two are worse but not broken; the test's word RIGHT says little there. 3x wasn't run; the card allows up to 5 pictures between two. One texture for both eyes works as well. A scene of plain boxes says nothing about hair, rain or the HUD.
  The test (`tools/lab/dlssg-shape-test`; no game, no window): a small traced scene for two eyes, each with a feature of its own, and for every generated picture the same scene as it really is at that moment. Told are the difference, how far edges lie beside their place, and the time on the card. Thirteen cases: full width; squeezed with motion and depth at five sizes; the camera's shape told as the picture's; 4x; both eyes in one texture; the shift for the screen's distance with and without motion and depth; and two that have to go wrong. *Checked in software* at a quarter of the size with a stand-in that moves the picture along the motion: each case comes out as it has to. That proves the test, and says nothing about DLSS-G. The library is the SDK's 310.9.16; the game ships 310.6.0.
- **The person's controls:** the multiplier follows the game's menu, as in 2D. The shared option `fg.enabled` joins the port's options once this has run in the game; `fg.multiplier` stays a setting for the lab.
- **Shared code:** `bifrost_pacer.cpp` and the session in `bifrost_present.cpp` lean on the frame tracking of Valhalla and Mirage. A cut behind a small interface (pictures, guides, camera, "is this a pair") would touch both, and nothing of it may be merged before both have run. So first a session of Sternlight's own with the same NGX calls, and the pacer's timing taken over; the common part follows when Shadows needs it too.

| Step | What | Passes if |
|---|---|---|
| F0 | in r22 or later, frame generation on in the menu, 3D wanted | the log says "followed" and "it stays off"; no queue of priority 100; no crash in the options; Quiver's line is right |
| F1 | the copies per eye (motion, depth; the picture without the HUD) in the test program (**done in software**) | they are the eye's own, shifted alike; validation is silent |
| F2 | two DLSS-G features on the test scene, an NVIDIA card, squeezed and not (**done,** 29 December 2026, above) | a generated edge lies halfway in each eye; distance between the eyes as rendered |
| F3 | present thread under the game's swapchain (**done in software,** with DXVK's; none of Streamline's around it) | even spacing, resize, off and on, exit |
| F4 | the game, 2x, then 3x and 4x | as in Mirage's r31, plus the pause menu, map, loading and quitting |

F0 and most of F4 are done (*live,* r26 and r27). Left of F4: the map, and the cutscenes and benchmark with generation on.

### What comes over from our other ports

| Part | From | For Resynced |
|---|---|---|
| Second DLSS feature per eye | Mirage, `bifrost_game_ngx.cpp` | take over; the lookup of the right eye's textures and list is ours |
| Packing both eyes, swap, pointer at its depth | Mirage, `EyePack` in `bifrost_pack.*` | take over nearly as it is (Direct3D 12) |
| Quiver's display variables | `core/launch_display.h` | take over; Origins and Odyssey obey it, Mirage only logs it |
| Window tag, "3D on this display" | Origins, `stereo/show_gate.h`, `core/hyprland.*` | the rules yes; the calls around the swapchain are Direct3D 11 there and have to be written |
| Option names: mode, separation, screen depth, swap | `dist/options/catalogue.toml` | the same names |
| Full width, one-eye window | Mirage, `bifrost_present.cpp`, `fanous_window.cpp` | later. Mirage hasn't sent full width to a display yet either |
| Frame generation in 3D, paced | Mirage, `bifrost_guides.cpp`, `bifrost_pacer.cpp` | built after them, with files of its own; not run in the game |
| Scene without the HUD | Mirage draws it from its own interface pass | not reusable: Resynced composes its HUD in a compute pass, and has a way of its own (`anvil12_eyes_hud.cpp`) |
| Moving the camera's constants | none | Mirage has one camera block; ours are many, by rule |

## GPU cost

| Case | Expected cost of both eyes | Basis |
|---|---|---|
| B, everything twice | about 2 to 2.2 times one eye | measured in family: Odyssey kept 0.45 of its frame rate on an RTX 5090 at 1280x720; Origins 50.6 of 97 fps at 2560x1600, not GPU-bound |
| B in Mirage, everything twice | 1.55 times one eye at 1280x720, half width; about 1.7 times at 1920x1080 per eye (89 against 150 fps) | measured by its agent in the game, RTX 5090. Resolution hardly matters, so much of it looks like fixed work done twice. Shadow maps are its guess, not measured |
| B in Resynced, everything twice | 1.93 times one eye at 1080p; at 3840x2160 1.96 times with DLSS Quality and Performance | measured, r20 and r22, RTX 5090, photo mode |
| B, with shadows, probes, simulation and ray-tracing structures shared | about 1.8 to 1.9 times one eye | estimate, "Sharing work between the eyes" |
| A | similar to B with sharing | expected |
| C | 1 | by design, not useful for play |

**The target sets the bar.** The glasses take 1920x1080 per eye at 90 Hz. With 2x frame generation that is 45 real
pairs a second, 22.2 ms a pair. At 2.2 times one eye, the game must run at about 100 fps at 1080p output in one eye
with the chosen settings. Without frame generation it would be about 200 fps.

Video memory: every GPU-written resource twice. In Resynced's captured frame the heaps that hold such resources add up to 1.5 GB,
plus 0.1 GB outside them. Twenty reserved buffers come on top: 1.3 GB of address space, of which we don't know how much has memory behind it. The resources themselves add up to 7.1 GB, because the game places
many in the same memory. So a second eye that repeats the game's placement needs about 1.6 GB more, or up to 2.9 GB with full copies of the reserved
buffers, and one that gives each copy its own memory about 7.2 GB before those. The game itself used 6.4 GB. **The shared base should repeat the placement.**

## Sharing work between the eyes

*The next steps, as a playbook: [BLACK_FLAG_PERFORMANCE_PLAN.md](BLACK_FLAG_PERFORMANCE_PLAN.md).*

*Design, 29 December 2026. Nothing of it is built. Evidence: r20, r22 and r23 (live), captured frames without ray tracing, shader listings.*

**The resolution hardly matters, so most of the cost is work that doesn't depend on it, done twice** (measured, RTX 5090, photo mode, the ship):

| Rendered, shown | 2D | 3D | the second eye adds |
|---|---|---|---|
| 1280x720, 1920x1080 (r20) | 120.3 fps, 8.3 ms | 62.2 pairs, 16.1 ms | 7.8 ms |
| 1344x756, 3840x2160 (r22, Performance) | 110.3 fps, 9.1 ms | 56.4 pairs, 17.7 ms | 8.7 ms |
| 2560x1440, 3840x2160 (r22, Quality) | 99.6 fps, 10.0 ms | 50.7 pairs, 19.7 ms | 9.7 ms |

- Quality draws 3.6 times Performance's pixels and costs 1.0 ms more in 2D. Carried on to zero pixels, about 8.7 of Quality's 10.0 ms don't depend on the rendering resolution (calculated; it assumes a straight line).

**Which side is the limit: mostly the card, but not alone** (*measured, r23, 29 December 2026, RTX 5090, 1920x1080 with DLSS Quality, photo mode, one place, nvidia-smi once a second for 15 s each*):

| | frames | card's load | busy a frame | idle a frame | clock, power |
|---|---|---|---|---|---|
| 2D | 120.7 fps, 8.3 ms | 83 % | 6.9 ms | 1.4 ms | 2872 MHz, 239 W |
| 3D, 0.065 m, nine groups, `lamplight=1` | 62.4 pairs, 16.0 ms | 84 % | 13.5 ms | 2.6 ms | 2872 MHz, 243 W |

- "Load" is the share of time in which the card ran anything. The two columns after it are calculated from it.
- So the card works 6.6 ms longer for the second eye, and waits 1.2 ms longer. Filling all of its waiting would give 74 pairs at most; only less work on the card gives more than that.
- Our own work at submission is 1.0 ms a pair (0.13 finding, 0.78 reading, 0.11 moving and writing). It is about as long as the additional waiting, so it may be its cause (inferred). A change of 0.07 ms there didn't show in r20.
- The clock stays at its top and the power is low for this card. That fits work that isn't pixel shading: culling, geometry, many small passes that wait for each other (inferred).
- Not known: which thread of the game the card waits for, and the same figures at 3840x2160. `[times]` in the one-eye build would give the time of each pass, and nobody has run it in Resynced. **It is agreed as the last step of P10's start, before step 2 below is built.**

**The CPU's part.** The game records about 10,900 to 13,100 calls a frame, and we record each a second time on the game's own threads (counted in three captures). 15 to 17 % of them belong to drawing into the light views. What a call costs hasn't been measured. At 0.1 to 0.3 microseconds (assumed) the second recording is 1 to 4 ms of thread time, spread over several threads, and leaving out the light views saves 0.2 to 0.6 ms of that. How much of it shortens a frame is unknown.

**What is the same for both eyes.** A pass counts as independent if neither it nor anything it reads, directly or through other passes, depends on the moved camera (captured bindings and static shader reads, one frame; whole buffers, so it errs towards "dependent").

| Work | In one frame | Evidence | Saves in the second eye (estimate) |
|---|---|---|---|
| **Shadow maps:** sun cascades 3072x3072x4, the fog's sun map 3184x3184, others from 512 to 3196 | 191 to 230 of 518 to 690 draws, about a third (five captures) | their blocks hold the lights' own cameras, which we don't move (captured) | 0.8 to 1.0 ms. Mirage: 0.47 of 4.5 ms, 10 % (measured) |
| Culling for those views | 50 to 64 dispatches with the same blocks, some of them drawing | the same, but it shares scratch buffers with the main view's culling | unknown; Mirage's 1.25 ms are for main view and shadows together |
| **Particles** (`SplashGPUUpdate`, `…StateUpdate`, `…Spawn`, `…SpawnBirth`) | 3 to 7 dispatches in one list | they *do* read the eye's camera and depth, but **should** be the same for both: "White splashes in the right eye" | unknown, less one copy of 128 MB (0.1 to 0.3 ms). Done for the picture, not for the time |
| **Cube maps** (blend, convolve, normalise) | 18 dispatches | independent | 0.1 to 0.3 ms (Mirage 0.12) |
| **Sky tables, ocean waves, wind on grass, marks in the terrain** | some 60 dispatches | independent, except those that read row 0 or 57: `AerialPerspectiveSkyViewLUT`, `AerialPerspectiveCloudsIrradianceLUT`, `WaterComputeHeightsDetailedWaves`, `FoamGenerationShoreWavesAttenuation` | 0.1 to 0.4 ms (Mirage: sky and noise 0.19, simulation 0.08) |
| **Skinning** | 17 dispatches | *nearly* the same, see below | small |
| Light probes (`GIUpdateCascades*`) | 6 dispatches | depend on the eye through lists that the GPU makes | leave |
| Hair's light maps, rain drops, water around the camera | | read the eye's rows or depth | leave |

Together perhaps 1 to 1.7 ms of 19.7 (scaled from Mirage's table by the frame time; Resynced's own passes have never been timed). That is 53 to 55 pairs instead of 50.7. **So sharing helps, but by itself it doesn't reach 60 at Quality.** The large remainder is probably culling and geometry of the main view, which each eye needs.

**Skinning isn't simply the same** (static). Each variant looks up which level of detail its object uses, in the same 16-byte record of the instance table that `CS_UpdateAndCullLODInstances` writes, and skips the object if that isn't its own. That choice is fed by `CS_CullInstancesBinary`, which reads row 65 of the main block, and we move that row. There it only sets the centre around which distant ground bends down; the distance itself comes from another block that stays. So the levels are practically equal in both eyes, but an object right at a limit could differ, and shared skin would then be missing in one eye. Cure: don't move row 65 for this one shader. That both eyes then choose the same is expected, not proved.

### How: leave out the drawing, copy the result

The right list leaves out the clears, discards and draws into such a map. Before that right list runs, a short list of ours copies the left eye's finished map into the right eye's own.

- **Why not one shared map:** the cascades are read by the pyramid pass and handed back for drawing within one list, so at the left list's end the map isn't in the state in which the right list reads it (captured). And maps from 512 to 1024 share their memory with screen-sized textures, so the left eye's content can be gone before the right one reads it. With a copy each eye's map keeps its own place and state, and no view changes.
- **Why the copy is possible:** in three captured frames no other texture in a map's memory is used in the list that draws it, and all are drawn on the direct queue.
- **Cost of the copies:** 75 MB for the cascades and about as much for all others, so 0.1 to 0.3 ms (calculated from the card's memory speed, not measured). It comes off the saving above. A map that isn't redrawn isn't copied.
- **It switches live,** because the right eye's own map is always there: with the switch off, the next frame draws it again. No new start of the right eye, no lost DLSS history.

### The first steps

**Order (29 December 2026): particles first, then the sun's shadow maps, then cube maps.** Particles are the safest: buffers only, all in one list, no memory shared with other textures, and it removes a fault that shows. Shadow maps bring the most time. Cube maps are as safe, but their 0.1 to 0.3 ms are below the 2 % (0.3 to 0.4 ms) that a step has to show, so they can't prove themselves alone.

| | What | Switch, empty at first | Taken only if | Goes back to drawing when |
|---|---|---|---|---|
| 1 | Particles: one simulation for both eyes, see "White splashes in the right eye" | `[eyes] share=splashes` | built, ran in the game for 20 s (r26): every place that a pass writes to is a buffer with a copy | a pass isn't as expected; for the whole run if a view changes after recording |
| 2 | Shadow maps: the sun's cascades first, then the fog's sun map, then the others | `[eyes] share=shadows` | depth only, square, at least 512; every draw into it has a block with a camera that isn't the main one; drawn on the direct queue | a draw into it has the main camera, or no block that we know; another texture in the same memory is used in the same list |
| 3 | Cube maps, then the independent sky and ocean passes | `[eyes] share=shadows,cubes` | every pass that writes the texture is on a list of names, made from the shader bank and the captures | any other pass writes it |

- **Kill switch:** `share=` empty, live, for each step alone. Any doubt while running turns that map back to drawing for the rest of the run, with one line in the log.
- **Proof before it counts:** `share_check=1` draws the right eye's map as today, compares it with the left's on the card and logs how many texels differ. A map with a difference is never shared. That also shows whether the culling before it really gives the same for both eyes. The first run in the game uses only this, so the picture can't change.
- **Test program, in software first:** a light's view in a list that draws, reads and hands back; a map drawn over several lists; a map whose memory is used again. As cases that must fail: a map drawn with the main camera, a copy left out, a copy in the wrong order.
- **Passes if** both eyes look as before (the pair's difference within its usual noise), no Xid, and a pair is at least 2 % faster, as milestone 10 asks. Particles pass if no splash of the running game is in one eye only beyond what photo mode shows, and a pair isn't slower.
- Particles have no `share_check`: their two simulations are known to differ, so there is nothing to compare. The pair at distance 0 says whether they drift apart by themselves.
- **After that:** row 65 and skinning, and the culling of the lights' views, once `[times]` says what they cost.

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
4. **Route B, by the milestones in the design above.** Milestones 1 to 3 pass offline. Milestone 4, zero separation with ray tracing off, is the go or no-go for the whole plan.
5. Marker and cursor depth, as in our other ports.
6. Sharing last: shadows first, then probes and simulation, then the lighting ideas above.

Mirage is not part of this plan. It is close to Valhalla, so Bifrost's existing path applies there first.

## Open questions

- Whether the camera layout matches between the games. Resynced's camera code differs a lot (static, its survey).
- In Shadows: whether indirect arguments hold addresses, and which list interfaces are used. Resynced used `WriteBufferImmediate` (534 times) and
  mesh shaders, which Bifrost doesn't mirror, and mapped tiles before the captured frame.
- How Shadows' protection reacts to a proxy and hooks on Direct3D objects. Resynced's accepted them (live, its runs r4 and r5).

## Close-ups and long lenses: less 3D, by itself (Resynced, plan)

*Not built.* In cutscenes the lens is up to four times longer than in play, and the distance between the eyes and the screen's distance stay as they are. *Measured,* dev.8, pixels of 1920 per eye:

| | Lens (width of view) | Infinity | Subject |
|---|---|---|---|
| Play, on foot | 62 to 73 degrees | 21 to 26 (log) | |
| Play, on the ship | up to 96 | 14 to 24 (log) | a stern lantern 9 m away: 11.5 |
| Spyglass (camera 23 to 27 m up) | 66 | 24 (log) | |
| Ship shot | 32 | 54.6 | lanterns 48.8, 38 m away; the rail in front -13.8, 3.2 m |
| Close-up of a face | 23 | 77 (log) | eyes and nose **-208, 10.8 % of the width**, 1.1 m |
| Longest lens of that evening | 19 | 94 (log) | |

It is plain geometry, not a drawing fault. With `P` the projection's first number, `b` the distance between the eyes, `C` the screen's distance and `Z` a thing's: shift = `P b / 2 * (1/C - 1/Z)`, as a part of the width. The lens widths and distances are calculated from it.

### The rule: only `b` changes, and only at a cut

Option `stereo.max_crossed`, percent of the picture's width, 0 = off (then nothing below acts), default 3, live; the same name and meaning as in CONTROL (threshold, `src/features/stereo/comfort.h`).

1. **Lens:** `b = b_set * min(1, 1.667 / P)`. In play nothing changes, and with it infinity never lies farther behind the screen than 26 pixels. On other shapes of screen the vertical number counts instead (2.96), or 32:9 would count as a short lens.
2. **Near:** if the lens is longer than in play (`P` above 1.75), also `b <= 2 * limit / (P * (1/Zn - 1/C))`, with `Zn` the nearest large thing, if it is nearer than `C`.

| Calculated, at 3 % | b | Infinity | Near |
|---|---|---|---|
| Close-up today | 65 mm | 77 | -208 |
| only rule 1 | 22 mm | 26 | -70 |
| **both rules** | 18 mm | 21 | **-58** |
| Ship shot today | 65 mm | 55 | -14 |
| **both rules** | 31 mm | 26 | rail -7 |

- **`Zn`** as in CONTROL: 18 rows of 60 depths of the left eye, the value that 5 % of them are nearer than.
- **A cut:** the game's own DLSS reset, or a lens that is 1.25 times longer or shorter than in the frame before. The camera's place alone isn't one: a slow frame looks the same.
- **At a cut `follow()` does what it does today** for a changed distance: wait for the card, change `b`, begin the histories once. The game's reset has begun them already. After the wait the depth of the new shot's first frame is there, so `Zn` is known: **no guess and no memory of earlier shots is needed**, which CONTROL has because its depth comes two frames late.
  If the card isn't idle in time, try again in the next two frames, then leave it until the next cut. If `b` differs by less than 5 %, do nothing.
- **Within a shot `b` stays.** Each change costs that wait, because blocks are rewritten where they lie. So somebody who walks up to the camera can exceed the limit until the next cut.
- **Back to play without a cut:** if the lens has been in play's range for half a second and `b` is still reduced, that counts as a cut too. Otherwise a cutscene that glides into play would leave play almost flat until the next cut.
- **Play:** rule 2 doesn't act there. CONTROL allows 7.5 % in play; here that would need something nearer than about 0.6 m.
- **Spyglass and aiming:** the spyglass has the lens of play (log and recording, nine uses; whether any of them was zoomed in isn't known), so it needs nothing of its own. A jump of the lens counts as a cut.
- **The lens never jumps in play, it glides**, over about 8 of the game's frames (measured in the recording of 30 December, on leaving the spyglass and the aim: 0.27 s, scale 1.37). What looked like a jump in the log was a fault of ours, see "Flat while the lens changes".

**Left out, on purpose:** moving the screen toward the subject. With 2 % both ways it would have put the close-up at -38 and 38 instead of -58 and 21, the same depth in all, and it changes the shift, which restarts the generator. Left out as well: easing, and the eight remembered shots. If the person finds the limit too weak or notices steps, easing is the next thing, and it needs a `b` that can change without the wait.

### The limit at work (r37, 30 December 2026)

*Live,* build `6da5a37c`, RTX 5090, 3840x2160: the opening scene twice, with `max_crossed=3` and with 0. From the log, with 3:

| Frame | Lens `P` | Nearest | Eyes apart | Which rule (calculated) |
|---|---|---|---|---|
| 26519 | 4.27 | 0.77 m | 13.3 mm | near |
| 26520 | 4.27 | 1.31 m | 25.4 mm | lens: 65 * 1.667 / 4.27 |
| 27481 | 5.35 | 2.08 m | 20.2 mm | lens: 65 * 1.667 / 5.35 |

At 26936 and 27696, with the lens at 1.55, the 65 mm came back. The two values of the first cut fell in a black picture with a caption, so nobody sees that step.

*Measured* in saved pairs of the same shots, pixels of 3840, right minus left (minus = in front of the screen). The moments aren't exactly the same, because the scene ran twice:

| Shot | Thing | Limit 0 | Limit 3 |
|---|---|---|---|
| Man at the gun (frames 37536, 26640) | head | -31 | -12 |
| | shirt | -35 (0.9 % of the width) | -14 |
| | rigging behind | +97 | +38 |
| Man at the railing (38384, 27488) | arm | -19 | -7 |
| | mast | +88 | +27 |

- **The depth of the whole shot shrinks as calculated,** to about 0.39 and 0.31 of what it was. In the pairs looked at, the picture is whole in both eyes.
- **These two shots didn't need the limit of 3 %.** Without it the measured things came out by at most 0.9 to 1.0 % (the gun's edge: -37 pixels). The long lens alone made them flatter: it holds the background back, not the near things.
  Whether the flatter picture is the more pleasant one is for the person to say; nobody has looked at it on the display yet.
- **The shot between them did need it, and didn't get it.** A man on hands and knees right before the camera, lens 1.55: rule 2 acts only above 1.75, so the eyes stay 65 mm apart. *Measured,* windows of 200 to 420 pixels:

| | Limit 0 (frame 38112) | Limit 3 (frame 27216) |
|---|---|---|
| Forearm | -220 to -222, **5.7 to 5.8 %** out | -202 to -204, **5.3 %** (likeness only 0.60 to 0.79) |
| Hand | -179 to -181, 4.7 % (likeness 0.71 to 0.84) | -181 to -187, 4.7 to 4.9 % (0.77 to 0.79) |
| Deck's grating | -225 to -237, 5.9 to 6.2 % | not in the picture |

  So with `max_crossed=3` a cutscene can still come out by nearly 6 %, if its lens is about as long as play's. *Open:* near things would have to count at a cut to a shorter lens too, without taking depth from play.
- The near rule set one frame of this scene, in the black picture. A long-lens close-up in which it really acts hasn't been seen yet. In play it still doesn't act.
- The offsets come from matching small places by likeness (0.89 to 1.00 for those in the first table), not from the game's depth.

### The limit in play: the eyes glide (design, 30 December 2026)

*Not built.* The rule above acts only at a cut. In play, with the camera turned so that Edward stands right in front of it, his arm is 6.3 % of the width out of the screen (r36, *measured* in the pairs: 5.5 to 6.3 % in three of five taken near people, 1.35 % while aiming). By the
formula that is 0.67 m. 3 % would need 31 instead of 65 mm and halve the whole scene's depth, 5 % needs 51 mm. So play gets a limit of its own.

**First: can the distance change in every frame, without waiting for the card? By the code, perhaps, with one case to count.** Today a new distance makes every kept block be written anew where it lies, also while the card may read it; that is why `follow()` waits. A glide needs three cases instead
(changed after a review against the code, *static*):

| A block with moved rows | In a glide |
|---|---|
| at least one of its **moved rows** is new | takes the new distance: before a game writes a row, it waits until the card is done with it |
| its moved rows are as they were, and each submission that read it is through | is written anew, safely |
| its moved rows are as they were, and one that read it may still run | **stays as it is, never written.** It lags behind by the steps since |

- *Only the moved rows count, not the whole block:* a view can reach into its neighbour, which the game writes anew while the card still reads these. Today that is harmless, as the same rows get the same values.
- *Through* is asked of each queue, after each submission that read the block. A fence at the frame's end misses the compute queues.
- A block that lags keeps its own distance for everything, also for a rule that joins it later. A block without moved rows isn't touched by a step at all.
- In the third case the next step waits, so the lag is at most one step. That shows already: two distances 1 mm apart put a thing 0.67 m away in two places 4 of 3840 pixels apart. And a block that is always being read stops the glide for good.

**So the count comes first** (below), and nothing else is built until a game run has shown it.

**What belongs to the frame before** has to use that frame's distance, in the rows and in the right eye's last camera that the generator is told (`tell()`). `camera::find` tells the two apart by value, which fails while the camera stands still. So each row of the list gets a mark, now or before, as `c9,c13` has today. The count shows from the game which mark is right;
a row without one holds the glide back. *Not covered by either:* rows that hold a difference of the two cameras, such as a matrix from this frame's picture to the last one's. Nothing finds them; in a glide they would be off by one step.

**A glide isn't a jump:** DLSS and the generator begin anew whenever `moves_changed()` counts, and `move_by()` writes a line and clears its counts each time. A glide needs a counter of its own that only jumps and other groups raise. **And both must mean the same frame:** blocks take the distance when they are submitted, the shift, the interface and the generator's
`aside` while the list is recorded. If the game records a frame before it presents the last one, they differ in every frame of a glide. That is counted too.

**When it moves** (after CONTROL's `comfort.h`, the part for play). Each frame the newest look that the card has finished gives `Zn`, and with that look's lens the distance `most` at which it reaches the limit.

1. *Closer together:* only if the limit was exceeded without a break for 0.5 s. The aim is the largest `most` of that time, so whoever walks past quickly changes nothing.
2. *Back:* only after 3 s with 15 % of room to spare, over about 3 s. Between the two nothing moves, so nothing pumps.
3. *The glide* takes about 1 s, starts and ends softly, and never takes more than 1 mm in a frame. At its end the distance is exactly the aim, and with nothing near exactly the set one.
4. *Longer lens than in play:* without a cut, as in aiming, the distance is held. After a cut the rule above decides alone. The step back to play after half a second becomes a glide.
5. *A cut into play* begins with the set distance, as today.

**Lab keys in `[eyes]`, read live:** `play_crossed=0` (percent; 0 = off, first value to try 5), `play_wait=0.5`, `play_glide=1`, `play_back_wait=3`, `play_back=3` (seconds), `play_part=5` (percent of the 18 x 60 places that have to be nearer). With `play_crossed=0` or `max_crossed=0` everything takes today's path.

**What stays right:** crosshair and HUD lie at the screen's distance and don't depend on `b`; while aiming `b` is held, so the target doesn't move behind the crosshair. Nothing new runs on the card.

**Not sure yet**
- *Does the measure see the arm?* By eye it covers about an eighth of the left picture, so 5 % should. In the pairs only 12 of 695 and 18 of 745 blocks are over 3 %, because smooth cloth doesn't match. The count shows it.
- *The shift is whole pixels.* From 65 to 51 mm it changes by about 10 of 3840, one at a time. If that is seen as a tremble, the shift needs parts of a pixel.
- *The feel.* The person decides about limit and speeds in the game.

**Tests.** The decision alone, without a card: somebody walks past, stays, sways around the limit, a cut, a long frame, the keys at 0. In the test program: a distance that follows a list, each frame against a camera beside the left one at that frame's distance, with DLSS's stand-in and generated frames; at rest and with the keys at 0
the picture of today to the bit; the validation layer. Runs that must fail: the frame before with this frame's distance; a planted block of the third case that is moved on regardless; a glide at rest without the memory of the rows. **Order:** the count and `Zn` in the log; a game run; then the glide.

### The count for the glide (30 December 2026)

*Built, and its cases pass in software (`tools/lab/eyes-test count`, 30 December); not on a card or in the game yet.* `[eyes] glide_count=N` at the start: every N frames of 3D the log gets a few lines that begin with `eyes: glide count`. Off by default, and nothing in the picture changes: each submission gets a signal on its own queue, and nothing waits for it. With it the depth is looked at also with `max_crossed=0`. `src/ports/anvil12_eyes_glide.cpp`.

| Line | Says |
|---|---|
| `frames A to B: … as they were and still read` | the third case above: blocks a frame, the most in one, frames without any, and the longest run of frames for one block with its shader and size |
| `a glide could have made S steps in N frames` | the same played through: a step a frame, each waiting until no block lags |
| `still read: <shaders>/<bytes>` | the eight kinds that come most often |
| `DLSS recorded in another frame than submitted` | how often shift and blocks would mean different distances |
| `nearer than this at 2, 5 and 10 % of the picture` | metres, at the nearest and in the middle of these frames, how far that is in front of the screen in percent of the width, lens and distance |
| `rows moved after a block's first use` | blocks that a rule joined later, in the same frame or a later one: the first line judges a block at its first use and doesn't know of these. And the time that the count itself takes |
| `blocks moved before the main camera of their frame was known` | submissions that come before the main view's block still meet the last frame's camera, so their rows aren't judged; a rule met only there is named. And how often that camera changed twice within a frame: only if that is 0 can the marks be trusted |
| `rows of <group>/<bytes> <shader>` | since the start, in about every fourth frame, at no fixed step, in which the two cameras stand 5 mm or more apart: how often a row held this frame's (`now`) and the last one's (`before`). `BOTH` with many of each: no mark is right for it; with a few of one: a chance hit. `never found`: listed, and the camera wasn't there. `not found by value`: `c` and `r` rows, which need a mark from the shader |

*Reading it:* the percent in front of the screen goes by the longest lens of these frames, so it is an upper bound where the lens changes. While the game's map is open the main camera stands still (r36: all 120 frames), so only lines from play count. Where the main block stays the same to the byte, no camera of the frame is noted: all blocks then count as moved before it, and no row is judged. A block still read is named after the last shader with a rule that read it, which can be the frame before's.

A recorded frame (`record=`) has room for 96 blocks of the G-buffer; those that a `look` rule names no longer take part in that and have 96 of their own. r35 and r36 lost the motion blur's block to the limit.

### Flat while the lens changes (found 30 December, dev.8 to dev.10's first build)

**Measured** in the recording and the log of the evening of 30 December. While the game changes its lens, the right eye isn't moved: coast and near mast both have the offset of infinity (-20.5 pixels of 1920), and the shift stays the old lens's.
A few frames after the glide the near mast has -11 again. In ordinary play the scene's matrix was moved in 512 of 512 frames; on the ship in as few as 310 of 512. With the map open for 43 s it was moved in none.

**Cause (from captures and code; no captured frame has a changing lens).** A block of `b0/space1` counts as the main view's if its own projection (byte 448) has the lens of the one at byte 640. The camera at 128 and the projection at 640 are
the main camera's *of the frame before*: in frames with a moving camera the shadow views' blocks hold the main view's last position at 128, not the present one. So with another lens every main block is taken for another view's. The first frame after a cut is
hit too (r29: 26 pixels for one frame, then 21). With the map open the world stands still, and 640 probably keeps the world's lens as long.

**Cure:** compare the shape of the picture, own(0,0) / own(1,1), not the lens, and without a limit on how far the lenses differ. Captured shadow views are square, so they stay out. The lens in use is the block's own; the one at 640 belongs to what is moved for the frame before.
**Tests:** the test's scene wrote the present lens at 640, so nothing could show it. It needs the last frame's there, a glide, and a lens at 640 that stays different.

### Gulls with `solids` (r29, live, 30 December)

Two runs of the benchmark at the same places, with the group on and off. Offsets are pixels of a 3840-wide eye; infinity is -46. **Off:** four gulls near the camera all at -46. **On:** five gulls at -25 to -33, which is 9 to 14 m, and
three of a nearer flock at -8 to +5, which is 4 to 5 m. For the first five, spans of 0.7 to 1.1 m follow from that distance, in different poses of the wings. Eight pairs of both runs compared block by block have at most 0.002 % of the sure places beyond infinity.
Some near gulls are softer in the right eye than in the left: two of eight with the group on, one of four with it off. The group isn't the cause; the game's motion blur, which was on, is the likely one (inferred).
Cannonballs weren't in the picture.

### The frame at the cut

*Live,* the person's evening with dev.8: 56 times the history began with the old shift, and began again one or two frames later with the new one, at the same place. So **the first one or two pictures of each shot have the shift of the shot before**: 37 pixels instead of 94 in the worst case. `screen_shift()` uses the lens of the last submission when the list is recorded.
With the rule most shots have 21 to 26 pixels, so this shrinks by itself. Showing the left eye's picture in both halves for these frames would hide the rest; that is a second step, if anybody sees it.

### The generator begins anew too often

`t.by != shift` in `anvil12_eyes_generate.cpp` starts the history again at every change of the shift, and that frame has no generated pictures (*static*). *Live,* same evening: 249 beginnings, about 11 a minute over 22 minutes; 95 of them had a new shift, came without another one just before, and so were probably caused by the shift alone, mostly on the ship. The changes there are steps of up to 15 pixels, not one pixel at a time. Whether the lens really jumps so, or `across`
is sometimes read from another view, is to be checked. The cure covers both: add the change of the shift to the motion copies, each eye with its sign, and give `tell()` the shift of the frame before for `lens_before`.
The log should say which of the six reasons began it.

### Other games

*Static:* Origins, Odyssey, Valhalla, Syndicate, Unity and Mirage use the set distances always; none looks at the lens or at what is near. Only the bow's sight moves the eyes. So they probably have the same fault in their cutscenes; that is unmeasured. Resynced first. Where `b` can change in every frame, `comfort.h` fits as it is.

**With dev.8's DLL** nothing of this works by itself. By hand, live: `separation` 16 instead of 32.5 halves everything (calculated: face -102, ship 27, play 12), so it also flattens play.

### Test

Test program: a cut from lens 1.6 to 4.9 with a thing at 1.1 m: from the second frame on -58 and 21 pixels; the same cut to the ship's lens with nothing near: 26; a rope across the picture changes nothing; the card kept busy: no change later within the shot; option 0: the old picture to the bit. In the game: a cutscene with cuts, both of the person's shots if a save has them.

## Lanterns "with light at the wrong depth" (Resynced): open

The person says so of a ship's stern lanterns (dev.8, 4x). The recording has two such scenes: the own ship's lanterns from the camera behind, in rain and mist, and the other ship's in the cutscene. **No fault is measured in either.** The recording holds the monitor's woven picture; both eyes were taken apart from it (single pictures).

- *Cutscene, still* (infinity 54.6): cap, glass and foot 48.8, the lit wood below 48.5, a man lit by it 48.7, the halo over the sea 48.6.
- *Own ship, 14 pictures half a second apart* (infinity 21): glass 11.7 to 11.9 at the left lantern and 11.1 to 11.3 at the right one, caps within 0.4 of that. At 4x three of four pictures are generated, so generated ones are among these: **the generator doesn't make lanterns jump** there.
- *The halo there* is centred on its lantern, seen as the mean of both eyes: 0.6 pixels off (median of four readings, which lie between -1.8 and 1.8). If the right eye's halo had the left eye's place in the fog, it would be 4.8 off. So **fog isn't the cause of the halo one sees**. Not excluded: a faint wide glow, or a fault that is equal and opposite in both eyes; the video keeps too little of soft dim things to compare the eyes there.
- **The gap in the fog stays** (static and captured): `VolumetricFog_*` places its cells with the left eye's camera for both eyes. The rules are in the group `light`, which isn't shipped and has never run in the second-eye build. A group `fog` with only these two lines gets a start of its own, last in line, after the test program in software and on an AMD card.
- **Likeliest now (inference):** in the cutscene the lanterns are bright, on a dark sea, and stand 49 pixels apart for the two eyes, twice what play ever has. A monitor without glasses lets a little of the other eye's picture through, and then a second, fainter lantern stands beside each one. "Close-ups and long lenses" brings the 49 down to 23.
- **To do:** let the person look at a lantern again when the limit is there, and say which one it is: glass, glow, or light on wood and water.

## Markers at their target's depth (Resynced): what draws them, and the plan

*Not built.* The person sees it in play (dev.8): the quest markers float at the screen's distance. *Measured* in a picture of both eyes, 1920 pixels
per eye: both markers of one target have 0.00 and 0.02 pixels between the eyes, the compass 0.00, the rock behind them 15.1, a fort 14.9, the sail in front 12.2.
So the markers stand in front of ropes and sails that are nearer than their target.

### How the interface is drawn

- **One picture, one kind of draw** (*captured,* 15 frames of r5, r11, l1 and three pairs). After DLSS the interface goes into a picture of its own at the display's size, with
  its own depth, and `ComposeUICompute` lays that over the scene. All of it is two to four `ExecuteIndirect` calls with one pipeline (`PhoenixVS`, `PhoenixPSSoftMasks`): 17 and
  8 indexed draws in seven frames, 1 and 1 in six, and 2, 2, 11 and 106 in r11's frames 6 and 7 (7 is photo mode). A picture taken beside a frame with 17 and 8 shows no HUD at all (third pair), so the number of draws says nothing about what is seen.
- **No camera, no distance** (*static,* the shader's code). A vertex has a flat place (x, y), a colour, a place in the texture and the number of its element, which comes with the instance (below). The place is multiplied
  by rows 0, 1 and 3 of a small block (`b0/space3`, 148 bytes) that all draws of one call share. The main camera's block is bound, but the shader doesn't read it. So the game has worked out on the CPU
  where a marker lies on the screen, and **neither the true distance nor a plane near the camera reaches the GPU.** Mirage (2.5 m) and Origins (2.3 m) have such a plane.
- **What an element is** (*static*): the pixel shader takes five rows of a list (`t0/space3`, from the block's row 8.y + 5 × the element's number): texture, mask, effects. No distance either, as far as
  the shader reads it.
- **Where the vertices come from** (*captured*): a buffer on the card, 68 bytes a vertex (inferred from the sizes; in r36's recordings only the first 24 bytes hold a vertex, and the rest is probably leftover memory), 11 to 13 KB for each of the two calls in the world. When something in it changes, the game makes a new one and
  fills it from memory that the CPU can read (seen in r11's frame 6 and once in the first pair).
- **One draw is one element** (*captured,* r36): the element's number comes with the instance (slot 1, step 1), not with each vertex. The world map's land has 38 of 3840 pixels between the eyes at every zoom (*measured,* r36).
- **Not known:** which of the two calls holds the markers, whether their two matrices differ, and how one element differs from another in the list. No capture has a marker in view together with these buffers' contents.
  Names, health bars, prompts and the pistol's reticle very probably go the same way (inferred: between DLSS and `ComposeUICompute` the third pair's frame has nothing else but passes over the scene: two with 4 vertices and four with 24,576).
  The four small quads after it stay unidentified.

### Design

1. **Own vertices for each eye instead of a moved viewport.** Mirage has a draw for each icon; here one call holds many elements. But every draw is one element (r36), and the buffer is small. So the mod keeps
   what the game copies into it, and gives each eye's list a buffer of its own, with the marker's vertices moved sideways. The calls themselves stay as they are. It needs no shader, and fading works too, through the vertices' colour. Which vertices belong to which element only the indirect arguments say (inferred from r36), so the mod has to keep those too. Both eyes need it: the scene is moved in each by half the shift for the screen's distance, the interface isn't.
   - A soft mask is asked at the flat place too, so a masked element would be cut a few pixels off. Whether markers have one, the recording must show.
   - Only if the block's matrix is flat (no x or y in row w). Else that call stays as it is.
2. **Which elements.** The game doesn't say, so by how they move: an element belongs to the world if it stays on a fixed place in the world while the camera turns, and not on the screen. The decision is kept for that kind of element
   (texture and size) until something speaks against it. Two traps:
   - *The compass:* its marks also move when the camera turns sideways, by another measure, and never up and down.
   - *What moves by itself:* ships, people and their health bars don't stay in place. They need a wide limit, or their icon's texture.
   
   Before the first turn an unknown element stays flat, as today.
3. **One depth for what belongs together.** Two markers of one target stand one above the other, with a distance or a name beside them. Elements of the world on one upright line and close together share the depth of the lowest. The
   whole text goes with its icon, never a letter alone (docs/STEREO.md, "Predator Bow and tracked markers").
4. **The depth** comes from the scene, as in Mirage: strips of DLSS's depth picture for each eye, read a few frames later, kept as a place in the world. Mirage's arithmetic for it (`fanous-markers`) should fit; the ray goes through the marker's place on the screen
   instead of through its plane. Nearer counts at once, farther glides, and both eyes share one history. The sky counts as far away: a marker over it belongs to infinity, not to the screen.
5. **At the edge of the screen** a marker stays flat, and the shift fades out towards it.
6. **The reticle** lies in the middle and never moves, so the rule in 2 can't find it. It takes the depth at the centre while aiming; how aiming is recognised is open (the narrower field of view is a candidate).

**When something hides the target: `stereo.markers`,** the shared option, live:

| Value | The marker |
|---|---|
| `off` | at the screen's distance, as the game draws it |
| `front` | at the target, but in front of what hides it (the rule of our other ports) |
| `through` | stays at the target's own depth and fades while something hides it (the person's idea for CONTROL) |

`through` needs the true distance, and the picture has only what is in front. For a target that stands still it can be found from two places of the camera, or remembered from when it was in view. Until then the marker behaves as with `front`. Ropes and masts are the
common case here: they pass in front of a far target for moments. With `front` they would pull the marker to and fro, so for something this thin the farthest depth within a few pixels around the marker should count; that also is a test for both values.

The game's own icon controllers would give the true place, as in Origins, but they are found in the executable. That comes last, and only outside protected code.

**The option exists already** in `dist/options/catalogue.toml` as on/off (`1`, `0`). With three values, `1` has to go on meaning `front` and `0` `off`.

### Icons over people's heads

*Measured* in a second picture (dev.8; infinity at 24 pixels of 1920): both icons 0.0. What is behind an icon isn't its person:

| | Person | Behind the icon | Icon's centre above the head |
|---|---|---|---|
| Man at a door | 7.2 px, 5.7 m | 11.2 px, 7.5 m | 0.26 m |
| Vendor in a stall | 15.3 px, about 11 m | 16.6 px, about 13 m | 0.26 m |

With the depth at the icon's own place it would land on the wall, and in the open on the hills. **The height above the head is nearly the same for both** (calculated from the picture), and that is the test: a depth found below the icon is the person's only if, at that
depth, the head begins about 0.26 m under the icon's centre. These are two cases only; the range 0.1 to 0.45 m is a guess.

1. Read an upright strip from the icon down, about 16 texels wide and a quarter of the picture high. **The left eye alone is enough**: it stands where the game's camera stands, so the icon's flat place is the right place in its depth picture before the shift.
2. From the top down, look for the first *step* to something nearer than what lies behind the icon: at least 0.15 m high, 0.12 to 0.7 m wide, with the gap above it in the range. Ground that only comes nearer row by row has no step.
3. Keep the distance as a place in the world, and the gap in metres with it. Later readings count if the gap still fits, so the person can walk.

| Case | What happens |
|---|---|
| Head covered, or somebody walks in front | what covers it has another gap at its own depth, so it normally doesn't count: the held place stays, for 2 s at most, then `front` or `through` decides |
| People behind one another | of several steps, the one whose gap is nearest to the held one, or to 0.26 m |
| Something hangs between icon and head (a basket in the stall) | can be taken for the head. There it would be wrong by about one pixel |
| Chest, thing on the ground | a step with a larger gap, up to 1.5 m, if there is no head |
| Door, wall, no step at all | the depth at the icon's own place, as for other markers |

Until the first reading arrives (two to four frames) the icon has the depth behind it. Whether the characters' places lie anywhere that the CPU can read hasn't been looked for; the strip needs none.

### The map

*Measured* (dev.8, a picture of the world map): land and water 24 pixels everywhere, which is infinity; icons, names, the ring and all menu elements 0. "Menus, map, loading, cutscenes" above expected it to be flat; it isn't, because its picture gets the same shift as the world's.
Whether the right eye's camera really stands beside the left one there can't be told from this picture.

**Decided by the person: the icons sit on the land; the region names may float above it.**

- **With the land:** icons, the ship's and the player's marker, placed markers, the cursor's ring with its coordinates, **and the info box**. The box belongs to the ring and is pushed along with it; at the screen it would float in front of what it explains. If the text reads badly there, only the box goes back.
- **At the screen:** tabs, Quest Log, compass rose, region and difficulty, zoom, button hints.
- **Region names (plate, skull, name): on the land too in the first version.** They are free to float, and this is the simplest: names and icons then needn't be told apart. That matters because nothing shows yet that they can be: a skull is drawn like an icon. If somebody wants them higher later, the recording has to show a sure mark first (the plate's texture,
  say), and the plate, skull and name get one depth together.
- **One shift for everything that belongs to the land.** The land has the same shift everywhere and at every zoom (measured, r36), so no icon needs a reading of its own and nothing can jitter or tear. Nothing here covers anything, so `front` and `through` are the same.
- **Relief: left out.** *Live* (log): the map's camera stands 5,800 to 10,200 m up. *Calculated* for 5,800 m: 65 mm gives a 100 m mountain far less than a thousandth of a pixel, and 5 pixels would need eyes 1.4 km apart: a toy landscape. A possible extra later. Origins and Odyssey have none added either: their maps use the same eye distance as the world (docs/STEREO.md).
  The map's camera has a lens for 19 pixels, and the picture showed 24: the land was not moved at all, and the shift was still the world's ("Flat while the lens changes").

#### Design: the land's icons go through a moved viewport

*Built 30 December 2026, tested with a stand-in on the software driver, not run in the game.* It replaces, for the map, the plan above to give each eye vertices of its own: r36 shows that one draw is one element, so the elements can be parted by the draws (17,520 draws in 120 frames on the map, 2,643 and 2,200 in play: one instance each, numbered like the draw, and no two share a vertex).

**Drawing.** `src/ports/anvil12_eyes_worldmap.cpp`. While the map is open, each indirect call of the interface is recorded as six: the first, third and fifth for the menu, the others for the land. Each has room for all draws of the call, in memory of ours, and what belongs to another one is empty there (no indices, no instances). The game's viewport is set again after them. So the order of drawing stays the game's. The land's calls go through a viewport that is moved to the side by whole pixels, to the left in the left eye and to the right in the right one.

- *Which draw goes where* is decided when the list is submitted, because the game may write its vertices, matrices and draws until then. The viewport's shift has to be known while recording. If the eyes' lists turn out not to go together (3D is just ending), all goes into the first call, which isn't moved. The memory is empty until then, so a call that nobody fills draws nothing. A list that is submitted twice keeps the first time's draws, and the log says so.
- *The soft masks move along* (static, the code of all 24 `PhoenixPSSoftMasks*`): they take the element's own place from the vertex shader and never ask for the pixel's. Only the variants with both `GameEffects` and `BlurEffect` do ask, so `watch land` in the rules file leaves them out, and calls with them stay at the screen. Moved vertices would have been cut a few pixels off.
- *At the picture's edge* the moved viewport leaves a strip as wide as the shift without icons. The scene's picture lacks the same strip.
- *Left as the game has it:* a call whose signature isn't exactly one indexed draw of 20 bytes, with a count buffer, with more than 512 draws, with arguments the CPU can't read, with another viewport than the whole picture, or whose menu and land take turns more than five times.

**How far.** The land's shift in each eye's picture: the one that the last pictures really got after DLSS (screen's distance, eye distance and lens are in it), scaled to the interface's size, and for the right eye less `2 × shift × screen's distance / land's distance`, because it stands beside the left one. For land 5,800 m away and a screen at 4 m that is a thirtieth of a pixel, so nothing. The fixed 38 of 3840 stands nowhere.

**When: two signs, and both are needed in every frame.**

1. *The depth* of the left eye's picture, 1,080 places of it, as `max_crossed` reads it: at least a tenth shows something nearer than 100 km, and at most one place in a hundred is nearer than 1,000 m. The land's distance is the middle one of those. An empty depth, as on a loading screen, isn't a map, and empty places count for nothing. It is read four frames late, so that the card is done.
2. *The interface* of the very frame that is drawn, read on the CPU as its list is submitted. The first call begins with an element that covers the whole picture. A later call of at most four elements begins with a square around the middle of the picture, 5 to 25 % of its height, all of it close to the middle, and has a text right below the square: the ring and its coordinates.

The whole interface has to come in one submission; nobody has recorded whether it does. If it doesn't, the first call may be on its way before the ring's is known: the log says so, one frame may be half sorted (if the game does that, the shift should begin a frame later, so that nobody sees it), and until the map is opened again all of it stays at the screen. The line can also be a false alarm: if the last submission of one frame and the first of the next fall into the same frame number just as the map opens. That does no harm either; the next opening is judged anew.

So **the end is sharp**: the first frame without the map's interface is drawn as the game has it, however late the depth is. **The beginning is late** by the depth's four frames and one more, 5 frames in the test, 170 ms at 30 frames a second. Until then the icons stand at the screen, as today.

**What lies on the land** (`src/ports/anvil12_map_icons.h`, no graphics card needed):

- in the first call: everything from the first element on that neither covers the picture nor is faint (at most a quarter solid). Before it come the background and the menu's ornaments, which are 10 to 20 % solid.
- the ring's call.
- in any other call: a panel whose side touches the ring's, level with the middle, and what is drawn after it and lies on it. That is the info box.
- nothing else. If the contents of a buffer aren't known, that call stays at the screen; if the first or the ring's isn't known, all of it does.

*Tried* on all 120 frames of each of r36's recordings: on the map every element is sorted as decided above; in both recordings from play nothing is taken for the map. But that map stood still, so **one view is all that is shown.**

**What can go wrong, and how it would look:**

| | What one would see |
|---|---|
| an ornament of the menu becomes more solid than a quarter, or something of the menu is drawn after the first icon | that piece stands at the land's depth, 19 pixels off in each eye |
| the first icon in the order is a faded one | that icon stays at the screen until a solid one is drawn before it |
| the map's camera has another near plane than the world's | the depth sign fails: all as today. The log says nothing then |
| the ring follows a mouse | the second sign fails: all as today. The log says so after 60 frames |
| a spyglass with a far view, a full-screen frame, a round one in the middle *and* a text right below it | its frame would jump. r38 is to record one |
| 3D or the option is switched on while the map is open | the interface's buffers were filled before anybody looked: at the screen until the game fills them again |

**In the game** (live and measured, r43, RTX 5090, 3840x2160, build `6da5a37c`): the quest icon, the ring, the coordinates, the skull shield, the tick, a region's name and the land all have 38 pixels between the eyes, at rest (frame 11536) and in two pictures while the map moves; the menu has 0. The log says the same (58 of 123 elements
on the land at 10290 m, 66 of 136 at 2327 m, 19 pixels each way). No call was unknown, and in r38 and r43 the interface never came in several submissions. *Not seen:* the map while it zooms, the tab beside it.

**Not on the map as it opens** (live, r40, and seen again in r43's log). In r40 the icons stood at the screen (0 pixels) and the land 48 pixels behind; the log never said that the map is open. In r43 the option was on before the map opened too, and it took 9 seconds, until the script moved the map. That run's check "at rest" came after that.
*Cause (recorded blocks of r38 and r43, and the code):* the map opens looking straight down, so its camera's axes are exactly the world's. `shapes::rigid()` refuses a matrix without a turn, because an empty one looks the same, and so `camera::read()` doesn't take the block for the main camera. The mod keeps play's camera,
with its near plane of 0.1 instead of 18066, and every depth it reads is far too near for a map. The lens is play's too, 1.55 instead of 1.21: that is why the land lay 48 pixels back instead of 38. After the first move the recorded camera has a turn of 0.0003, and from then on all is right. Neither the recorder (`interface_keep`) nor switching the option live has a part in it, and no key cures it.
*Cure, not built:* let `read()` take a camera without a turn if the matrix moves it away from the origin and both projections are perspective ones. The recorded blocks pass that. The jump as a zoom begins may have the same cause (not checked).

**The option:** `stereo.markers`, on in the package since dev.15, although it acts only from the map's first move on (see above): until then the icons stay at the screen, as without it. `front`, `through` and `1` all switch this on; markers in the world don't exist yet. It also makes the mod read each copy into a buffer for vertices or indices of up to 256 KB as it is submitted, and keep those bytes, at most 64 MB in all; the ones not used for longest go first, and the log says how much when the map closes (about 1.5 MB of copies of all kinds in a frame, captured, r11); the cost isn't measured. When the map closes, the log says how often its interface went away and came back while the depth still said map: each time everything would have jumped.

**The test** (`tools/lab/eyes-test map`): an interface laid out like Resynced's, drawn over the finished picture: 60 frames of map (standing, then moving), play, a loading screen with the map's interface and no depth, a spyglass, play with nothing near, a menu's tab and the map again. `tools/lab/eyes-map` looks for each element's edges in both eyes, in every frame. *Measured there* (software driver): the icons, the ring and the info box
lie 11 pixels to the left and to the right, as calculated, from the fifth frame on; coming from the menu's tab at once; the menu, a cut icon's cut and what is drawn afterwards with the game's viewport are where they belong; the end is sharp. To the bit as without the option: an interface that isn't the map's though recorded as our calls. The runs that must fail do: the viewport not set
back, calls that nobody fills when 3D goes off between recording and submitting, and those filled with what was there before.

**In the release's settings (r40 and r45, live, measured in pairs, 30 December 2026).** `markers=1` from the launch, without the interface recorder; DLL 40e70ba2. Right eye minus left, 3840 pixels for each eye:

| | Icons, names, ring | Land | "The map is open" in the log |
| --- | --- | --- | --- |
| Just opened (r40 and r45) | 0 px | 48 px | no |
| After moving it sideways, x1 (r45) | 38 px | 38 px | yes |
| After zooming in, x2 (r45) | 38 px | 38 px | no new line, so no gap seen during the zoom |

The map opens looking straight down, and the mod refuses a camera matrix without any turn (static, by the author of the code). So the icons reach the land only once the map has been moved. Not tried: opening the map a second time without moving it.

### What is missing

1. **At the dock** (dev.9, no new DLL): the two matrices (`look 3 148 0` for `PhoenixVS`), and pairs standing, turned sideways, turned up or down, after some steps, and with the marker at the screen's edge.
2. **Then lab code:** for about 120 frames in a row, while the camera turns, tilts and walks: the main camera, each call's matrix, and for each element its corners, colour and five rows of the list. All of it can be read on the CPU when the game copies it, so no
   copy on the card is needed. With that, rule 2 can be tried on the laptop, as Origins' rules are with `marker-look`.
3. The same recording on the map: opening, panning, zooming, an icon under the ring; and one with icons over people, one of them in the open.
4. A health bar, a name, a prompt and the reticle in such a recording. The benchmark in Havana very probably has none of them.

### Left for later (Resynced, 30 December 2026)

Prepared, but not flown: the coordinator took these out of the next start (r40) so that a version for playing comes first. The scripts are in
`tools/lab/resynced-later/`: `jackdaw.seq` (the order) and `steps.sh` (the single steps). They are copied out of the lab harness, which isn't in the repository
(`~/.cache/ac-dlss-scratch/newgames/p7` on the laptop), and don't run without it. "Pretend game" below means a rehearsal of the script's steps; it says nothing about
the mod.

| Question | Step | State of the script |
| --- | --- | --- |
| Does `blur` also cure near things that are 60 to 80, 80 to 120 and more than 120 px in front of infinity? Two or three pairs of each while the camera turns, with frame and thing noted, no water behind | `nearby` | passed in the pretend game |
| An icon over a head from about 15 m: at whose depth is it? (At about 2 m, r43, measured: icon 0 px, merchant about 5 px behind the screen) | `faricon` | passed in the pretend game; its failure case (nothing found) isn't rehearsed |
| The first frames of a zoom on the map: do the icons jump to the screen for about three frames? (static, from the code; not seen live) | `zoomstart` | passed in the pretend game with the keys `save_frames` and `save_at_gap`, which only a later build has. Keep the log's whole `the depth didn't say map` line: whether it says "no depth was read" may name the cause |
| The Legend of the map, and one Fast Travel to the Jackdaw in the lab's copy of the save | `legend`, `v_trip` in the sequence | passed in the pretend game. A question on top of the map is written down and never confirmed |
| The lanterns at the ship's stern: is their light at the wrong depth? | `v_stern` | the finder also takes sunlit wood for a flame (r43): look at the picture first |

What r43 showed that the scripts still need:

- **Our own marker:** the finder took the merchant's icon for it. Compare with the sign that is new on the compass, and place the marker away from the save's position.
- **Spyglass:** the button that was tried didn't open it. Read in the picture which button the game names.
- **The tab beside the map:** nothing was written down in time.
- **Pause menu with "Save" marked:** not among the pages the script knows.
- **A part that ended without an error proves nothing about what was recorded.** Look at the picture before reporting it.
- **Not usable:** the interface recordings `zooming` and `cycle` of r43 are incomplete.

