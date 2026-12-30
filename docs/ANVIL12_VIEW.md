# Moving the view in Shadows and Black Flag Resynced

The smallest experiment that decides the stereo route: move the game's view sideways by a set distance in **one** picture. No second
eye yet. It is the first part of the shared base for a second eye in both games ([STEREO_PLAN.md](STEREO_PLAN.md)).

**State, 2026-12-28 (live, Resynced, lab, RTX 5090):** the group `main` moves the view: up to 0.5 m in photo mode, held for 36 s, ray tracing off, GPU marks off, no Xid (r15, r17, r18). Near things shift
with their distance. Alone it makes masts and rail smear; the group `mvpbefore` cures that ("The cure for the smear"), so move `main,mvpbefore,mvpnow`. Two earlier runs lost the GPU, r8 and r13; the cause of neither is
proven ("What is known about r8 and r13"). A second eye has run since (r16, [STEREO_PLAN.md](STEREO_PLAN.md)). What else is said about a game here comes from Resynced's captured frames or from the
shader files (static). Shadows has never run with this build.

## How it works

- `src/ports/anvil12_camera.cpp` is plain arithmetic. It reads the main camera from `b0/space1` and finds, in any constant block, what is
  tied to the camera's position, by content (which also finds leftovers, see "The hang"): view and view-projection matrices, side planes, their inverses, the position itself,
  for this frame and the previous one, in either storage order. Rotations, projections and camera-relative values don't change and are left alone.
- `src/ports/anvil12_shift.cpp` notes, at each draw and dispatch, the pipeline and the constant blocks bound for it. Just before the list is submitted it moves
  those fields along the camera's right axis, in the game's own upload memory.
- `src/ports/anvil12_rows.cpp` holds the list of what may move: shader, slot, declared size and rows. Blocks that no listed shader reads aren't even looked at. A block bound with another
  size than the declared one, rounded up, is another layout and is left. **Without a list nothing moves.**
- A matrix or position is allowed by the row it starts at. Planes lie side by side with other data, so in a listed range each row is judged by itself.
- Blocks of other views (shadow maps) are recognised and left alone: their own projection differs from the main one beside it.
- What was moved is remembered row by row. Rows the game doesn't write again aren't moved twice, and are put back at distance 0 or
  when no list has read them for 64 frames.
- Only the numbers that change are written, never a whole row, and only if they can be coordinates. The buffer is held until nothing of ours is left in it. See "Did our build free or overwrite something the GPU was using?".
- Lists submitted before the frame's camera block are searched with the camera the game told Streamline, once that has been seen to agree. A
  camera that follows on from the last one is taken as the next frame's, since a game may submit that before it presents.
- Only constants change, through Direct3D. Nothing in the game's executable or files, and nothing handed to Streamline.

It is a build of its own, `anvil12-view`; the probe (`anvil12-probe`) has none of this in it. The rules in
[ANVIL12_PROBE.md](ANVIL12_PROBE.md) apply unchanged. In `anvil12-probe.ini`:

```ini
[probe]
enabled=1
[shift]
; off unless 1; read once
enabled=1
; metres to the camera's right, up to 10 either way
distance=0
; which groups of the list may move; main if empty
groups=main
```

`distance` and `groups` are live: they are read every 30 presents, from `anvil12-shift.ini` in the run folder if it is there (same
`[shift]` section), else from the file above. A change is written to the log before it takes effect, then the time of single presents after it. **After three presents in a row over 100 ms
and over three times the usual, the distance goes back to 0** and stays there until the setting changes. That can't help once the GPU hangs. 60 presents after a change, the log says what moved for each rule, what
was found in rows that aren't listed and left, how many blocks couldn't be read, and how long the search took.

**The list.** `tools/probe/view-rows/resynced.txt` holds the rules by shader name; `shadows.txt` holds Shadows' 343, read from its shaders only (static, 2026-12-29): no capture has confirmed a row. Join them with the game's shaders and put the result beside the DLL (keep it and the
shader names out of the repository):

```sh
tools/lab/port-shaders <game> --all <install> shaders.tsv
tools/lab/view-rows tools/probe/view-rows/resynced.txt shaders.tsv anvil12-rows.txt --capture frame-1.txt
```

It fails if a rule finds no shader that declares its slot. With captures it also leaves out shaders that had a block of another size there, and says so.

| Group | What | |
|---|---|---|
| `main` | the main camera's block, for every pipeline, and the water tree's matrix that belongs to it | the first step |
| `mphdepth`, `passdepth` | only the place from which culling asks the depth pyramid: micropolygons; instances and terrain | first, one at a time. Not run yet |
| `mph` | micropolygon culling, both blocks | must move together |
| `cull`, `light`, `hair` | other culling, lights and fog, hair | confirmed by the shaders |
| `water`, `splash` | keep state from frame to frame. `splash`: rows 251 and 288 of the main block | last, one at a time |
| `unsure` | read like a camera, no value yet | only after a value confirms them |
| `mvpnow`, `mvpbefore` | the camera's place for micropolygon objects' matrices: this frame's, and the previous one's for motion | move them with `main`: `mvpbefore` removes the smear, `mvpnow` changes nothing that shows (r18) |
| `before` | row 8 of the main block: the previous view, view to world | off; ran without a fault in r18, no visible effect |
| `materials` | rows 9 and 13 of the 512-byte blocks, for pipelines whose shaders aren't in the bank | off; ran without a fault in r17 with a list cut down to 38 shaders that write motion |

**Offline checks** (`tools/lab/probe-test`; on a software driver unless `GPU=amd` or `GPU=nvidia` is set, and a card is refused until the same files have passed in software, `tools/lab/gpu-guard`):

- The GPU copies out the blocks it reads, and they are compared with blocks made for a camera that really stands there: while
  the camera walks and turns, creeps by 0.5 to 20 mm a frame, or turns where it stands, at rest, after a live change of distance and groups, and back at 0. Culling is submitted before the camera block, two
  frames before two presents, one block goes unused for a while, and one is shaped like micropolygon culling with several views. A shadow view's block must come through unchanged to the bit,
  and at distance 0 so must everything. An error of 4 mm fails the test.
- Must stay unchanged to the bit: the camera's true position in rows that aren't listed, a plane that isn't listed between listed ones, and the block of a pipeline that isn't listed. The last one moves once
  its group is switched on. Presents of 200 ms must end the move.
- With eight threads recording, a picture without a known camera stays identical.
- The search takes 2.8 ms for as many bytes as Resynced binds in a frame (measured on the laptop, one thread, made-up data). Reading the game's
  memory comes on top; the log gives the total. Enough for this experiment, too slow for a second eye: there, remember which slots hold what.
- Checked by hand, not in the test: on a camera block from Mirage's memory it finds every field that Bifrost moves by its hand-made
  table and gives the same values. It also finds nine more fields there that Bifrost leaves, and **those must stay** (static, Mirage's and Valhalla's shader banks): rows 84 and 92
  are fog parameters to the shaders that read them, and the position seen there was leftover memory; no shader in the banks reads rows 106, 114, 134, 146, 147, 150 and 154.
  Five million made-up rows, a sixth of them of unit length as planes are, gave no false find, but that test had no leftovers in it.

## When it hangs

`[steps] enabled=1` in `anvil12-probe.ini` (off by default, read once) leaves behind where the GPU was, in memory that the CPU can read at any time (`WriteBufferImmediate`, vkd3d-proton: `VK_AMD_buffer_marker`).

| `around=` | What the GPU writes | Use |
|---|---|---|
| empty (default) | one number at the end of each list, just before `Close`: this list is done. About 115 a frame in r12's capture | first: which list |
| up to 16 shader digests, with commas | also two numbers at each change of pass, in a list from the first pipeline on that has one of these shaders: this step has begun, everything before it is done | then: which pass. The report offers the digests for the stuck list and its two neighbours |
| `all` | both everywhere, about 1,300 pairs a frame. The only way until r13 | last |

Where a list ends, vkd3d-proton ends the render pass and records what it has gathered anyway, so the default adds one write and splits nothing in the middle of a list (static, its source at 8293130eb; one exception: a
render pass carried on into the next list would end there if query results are pending). What `Close` itself still records after our number, such as late clears, isn't covered by it: a hang there shows up in the next list.

- **In the log:** after 0.5 s without a Present, and again after 3 s, each queue's unfinished lists with submission, list, its steps (kind of work and shader digests), and the last row moved. After 3 s also what the
  device says.
- **In `view-steps.bin`** in the run folder, a mapped file that survives a killed game: the same position, at most 100 ms old, and the last 4,096 rows moved: group, shader and its digest, buffer, offset, row, list,
  submission, value before and after. A row is noted before it is written, a submission before it is handed over. Read it with `tools/lab/view-steps --names shaders.tsv view-steps.bin`.
- **What it can't tell:** a step is a run of calls of one kind with one pipeline, so an indirect draw among several isn't singled out. Copy queues and what NVIDIA's library submits itself have no
  marks. Marked is where the GPU stopped, not what caused it: a list filled wrongly earlier shows up in the pass that reads it.
- **Checked offline** (`tools/lab/probe-test`): one dispatch that kept the GPU busy for over a second. Marks everywhere named it exactly, by queue, submission, list, step and digest (laptop RTX 5070, and the software
  driver lavapipe). The two new ways, 2026-12-28, only on lavapipe: end marks named the list with its passes, `around=` the dispatch; the pictures are the same with each. Not run on a card or in a game.
  rayblaster's driver has the extension (read with vulkaninfo). On the laptop's AMD GPU a list's marks only show when it is over: there they name the list, not the step.

### First real hang with marks (r13, live, 2026-12-28)

Resynced lost its device (0x887A0005) while loading a save, **at distance 0, before any move**: 0 rows moved, no block held. Same save, Proton and settings (ray tracing Standard) as r12, which had
run the passive probe about 4 minutes just before without a fault. The boot wasn't fresh: up since 07:24, about 25 Origins launches that day. No Xid was logged, unlike r8 (Xid 109); why isn't known.

- **What the marks say:** direct queue, submission 155537, list 62 of 90, step 1: `CS_Clear` of `internalshaders.hlsl` (`813532e9...`). It reads one constant and writes it into one 320x180 texture; no loop, no
  buffer, no ray tracing, no row of ours (static, and the captures of r5, r11 and r12, where it runs once in almost every frame). It can't run long by itself.
- **What they don't say:** the build wrote "not done from step 1" both when everything before was done and when it wasn't. So the clear, or work just before it, stopped. Fixed: the line now says which, with the
  raw numbers (seen offline). Earlier lists that had marks were all done; about one list in ten had none. Now every list gets its end mark, empty ones too.
- **The marks aren't ruled out.** r13 was the first game run with them. vkd3d-proton 8293130eb (its source) records gathered copies and acceleration structure builds at every mark, and with query results pending it
  ends the render pass. All of that is allowed, and the game writes 526 such values a frame itself; ours would add about 1,300 pairs (counted in r12's capture). But the commands aren't those of the unmarked game.
- **Nor is the game or the driver.** Eight earlier runs loaded a save without a device loss, none with marks: r3, r9 and r10 without a DLL of ours, r4, r5, r8, r11 and r12 with one. One hang in one run with marks
  against none in eight is too few to call it.
- **How it showed:** only as a white picture with a small box, "DX12 Error 0x887A0005", and in our own log. A guard has to look for that box, not only for an Xid. rayblaster's kernel journal keeps about an hour, so the
  log is followed live now; for r13 the lines from 13:12 to 13:23 were saved from it afterwards: nothing from NVIDIA's driver.
- **Done since (r15):** the same DLL and settings with marks off. Five loads clean; see the next section.

### What is known about r8 and r13

| Run | Build | Marks | Moved | Ray tracing | Result (live) |
|---|---|---|---|---|---|
| r8 | view build before the row list | none yet | every find, whole 16-byte rows, 0.5 m | on | Xid 109 seven seconds after the move |
| r13 | view build with the row list | on | nothing, distance 0 | Standard | 0x887A0005 while loading a save, no Xid |
| r14 | none, the unmodified game | none | nothing | Standard | five loads clean |
| r15 | r13's DLL and settings | off | five loads at 0, then `main` at 0.01, 0.1, 0.5 and 0.379 m | Standard for the loads, off for the moves | clean; 0.5 m held for 36 s |
| r17 | r13's DLL | off | `main` at 0.1 and 0.5 m; `main` with rows 9 and 13 at 0.01, 0.1 and 0.5 m | off | one load and all moves clean |
| r18 | r13's DLL | off | `main` with and without `mvpbefore`, `mvpnow`, `before`, 0.01 to 0.5 m | off | two loads and all moves clean |

- **r13: the marks are the main suspect, not proven.** They are the only setting that differs between r13 and r15. No load without marks has failed; the one load with marks did. That is one failure, so
  chance isn't excluded. The marks have been made cheaper since (one per list by default); that version hasn't run in the game.
- **r8: `main` alone isn't enough to cause it**, at least with ray tracing off. r8 also moved finds in rows no shader reads as a camera, wrote whole rows, and had ray tracing on. Which of these did it is unknown.
- **Still open:** the groups other than `main`, `mvpnow`, `mvpbefore`, `before` and rows 9 and 13; `main` with ray tracing on; a move by more than 0.065 m while the world runs; longer times; the new marks.

### First moved pictures (r15 and r17, live and measured, 2026-12-28)

Photo mode, 1920x1080, ray tracing off, DLSS, the game's motion blur as it was set, rain at night on the ship. One picture per setting, in r17 about 23 s after each change.

- **Real parallax:** in r15 a shroud about 4 m away shifts by 31 px at 0.1 m, 121 at 0.379 and 161 at 0.5. Ships far off shift by a few pixels.
- **Masts and rail smear along the shift.** Width of an edge from 10 to 90 % of its step, r17:

  | Edge | at rest | 0.1 m, `main` | 0.1 m, with rows 9 and 13 | 0.5 m, `main` | 0.5 m, with rows 9 and 13 |
  |---|---|---|---|---|---|
  | shroud | 2.5 px | 3.5 | 3.5 | 22.5 | 19 |
  | end of a beam | 5 px | 6 | 5 | 40 | 40 |
  | thin rope (control) | 3 px | 4 | 4 | 9 | 11 |

- **Rows 9 and 13 don't cure it.** The log confirms that exactly these two rows moved, in 40 of 40 blocks (38 at `b0/space4`, 2 at `b0/space2`). The mark set before the run was at most 5 px for the
  shroud and 8 for the beam at 0.5 m.
- **It doesn't fade:** it is still there after 23 s at rest. So it is a constant error, not one wrong previous frame. The first frames after a move weren't looked at.
- **Not tested: rain.** The rules covered only draws that write motion vectors. The 34 blended draws at half resolution, probably the rain, weren't among them.
- The sailor's hair is cut off at 0.379 m, gone at 0.5 m and whole at 0.1 (r15). Why: "Pieces missing beside a nearer thing, and hair" below.

### The cure for the smear: the micropolygon objects' matrices (r18, live and measured, 2026-12-28)

`CS_MPHPrecomputeInstanceMVP` multiplies every micropolygon object's place by this frame's and by the previous frame's view-projection. Its block has a camera position for each, and `main` alone doesn't move them.
Moving the previous one (row 10, group `mvpbefore`) removes the smear. Same scene and settings as r17, 0.5 m, motion blur on (seen in the menu), two pictures per setting, edge widths in px as above:

| Groups | Shroud | End of a beam |
|---|---|---|
| at rest | 3 | 5 |
| `main` | 19 / 20 | 40 / 38 |
| `main,mvpbefore` | 3.5 / 3.5 | 9 / 8 |
| `main,mvpnow` | 19 / 18.5 | 41 / 42 |
| `main,mvpbefore,mvpnow` | 4.5 / 3.5 | 10 / 9 |
| `main,mvpbefore,mvpnow,before` | 3.5 / 3.5 | 9 / 9 |
| `main,before` | 18 / 18.5 | 40 / 40 |

- **The mark set before the run** was at most 5 px for the shroud and 8 for the beam, in both pictures. The shroud passes. The beam misses it by 1 to 2 px; where that rest comes from is unknown. By eye it is sharp.
- **`mvpnow` and `before` change nothing that shows.** Move `mvpnow` together with `mvpbefore` all the same, so that both positions in the block belong to the same view. That is a choice, not a measured gain.
- **Motion blur off** (in the menu; no blur pass is left in the capture): with `main` alone, ropes and beams have jagged edges at 0.1 and 0.5 m, as in r16. With `mvpbefore` and `mvpnow` they are clean at both.
  `mvpbefore` alone wasn't tried with motion blur off. At 0.1 m the edge widths don't tell the settings apart, the pictures do.
- **Why it works:** *static:* the block, `b0/space3`, has this frame's matrix in rows 0 to 3 and camera position in rows 4 and 5 (high and low part), the previous ones in 6 to 9, 10 and 11. The matrices have no
  translation, so only rows 4 and 10 have to move. *Captured (r17):* 256 bytes are bound, one dispatch reads them, and only nine indirect draws that write motion read its result: no culling, occlusion or
  shadow pass, no draw arguments. *Live:* the log confirms the rows, in 1 of 1 block a frame. That the draws turn the wrong previous place into a wrong motion vector is inferred.
- **Still wrong: pieces of the cloth on the rail are missing at 0.5 m**, in every setting whose picture is sharp enough to tell. Not seen at 0.1 m. The cause is in the next section.

15 more indirect draws write the motion texture without a 512-byte block. What they draw is unknown; nothing in these pictures points to them.

### Pieces missing beside a nearer thing, and hair (offline, 2026-12-28)

From r15's and r18's pictures, r18's captured frame and the shaders. No new run, and no cure has run yet.

**The cloth: it isn't the culling's frustum or cone test but its test against the depth pyramid, which is asked from the unmoved camera.**

- *Measured (r18, 0.5 m):* the cloth lies about 3.3 m away and shifts by 200 px, the sailor beside it about 2.3 m and 280 px. The missing pieces are whole in the picture at rest. A test that knows only the
  unmoved camera (frustum, cone, size, level of detail) decides as at rest, so it can't remove them. The depth is drawn with the moved camera: where the pieces would be without the move, it holds the
  sailor's back. Pieces that reach past his outline are there. The holes have the outlines of clusters, not of screen tiles.
- *Static:* `MPHCullInstances*` and `MPHCullClusters*` project a thing's box with a matrix without translation and a camera position of their own: rows 7 and 8 (high and low part) for instances, 6 and 7 for
  clusters. The group `main` doesn't reach them. `MPHCullBVH*` reads no depth.
- *Captured:* two passes a frame. The main pass asks last frame's pyramid with the **previous** camera; `FixOpaquePass` asks again, with **this frame's** camera, for what was hidden, against the depth just
  drawn. Both positions have to move. The variants for shadows don't read these rows (static).
- *Expected at 0.065 m (calculated, 1080p):* only things that lie wholly in a strip of 85 / distance px beside a nearer thing: 26 px at the cloth, 85 px at 1 m. At 0.1 m nothing was seen missing.
- **Shared or per eye?** In the game there is one set of lists. In the second-eye build each eye has its own copy of everything the GPU writes, lists and pyramids included, so culling already runs per eye;
  only its constants are the left eye's. The holes are therefore in the right eye only. What the CPU culls is shared.

| What moves | Rows (instances / clusters / tree) | What it can change |
|---|---|---|
| **Place for the depth test: group `mphdepth`** | 7 / 6 / none | Whether a thing is drawn now, asked again or left out. One entry a thing; loops over at most 17 x 17 texels |
| Eye for size and level of detail (`mph`) | 166, 230, 294 / 165, 229, 293 / 193, 257 | **How many** clusters and tree nodes are taken: list lengths, dispatch sizes, perhaps which geometry is loaded. All three shaders must move together, or levels don't fit each other |
| Planes (`mph`) | from 424 / from 423 / none | How many things pass |
| Leaving out the cone test | none | More clusters. Doesn't help: the cone test isn't the cause |

- *Static:* the cluster shaders write through `min(size - n, index)`, also in the variants of the second pass, and too long a list gives a draw of zero. So none of these should overflow a buffer. But r8 moved all of
  them and hung, and its cause isn't known; `mphdepth` is the part that changes least.
- **Safest: culling per eye, with only `mphdepth` moved.** One culling for both with a margin would need a pyramid that fits both eyes. The unmoved cone test can drop slivers at outlines (3.7 degrees at 1 m);
  that can wait.
- *Checked offline with the real code:* on the captured blocks it finds exactly these rows, the previous camera in the main pass and this frame's in the second, and changes two numbers in each (x and y).
- **Three more passes ask a pyramid from an unmoved place.** `IndexedInstanceCulling*` and `ClusteredInstanceCulling*` (`b0/space5`, row 77) and `TerrainPatch_OcclusionCulling` (`b0/space3`, 188 bytes, row 8) are the
  group `passdepth`: one entry a thing or patch. Only the variants that ask a pyramid are in it. *Captured:* all that do so with the main camera in row 77 use the main view's matrix; light views use the others. `HZBComputeDatabase` (`b0/space5`, 304 bytes, row 5, in `cull`) is copied to a buffer that the CPU can read (captured), so it may decide for both eyes: leave it.
  `CullPassBatchesOcclusion` reads the main block and moves with `main`. The point clouds' test wasn't looked at.

**Hair: a rectangle from the CPU cuts it, not the group `hair`.**

- *Measured (r15, 0.379 m):* the sailor's hair ends in a straight vertical line at x = 502 of 1920; right of it the hair is there, left of it the head is bald. At 0.5 m all of it is gone, at 0.1 m it is whole.
- *Captured (r18):* hair is drawn into a cut-out of the picture and then laid back. Its size and place come from the CPU: the viewport, `b0/space4` rows 10 to 13, the dispatch size. In one capture it begins at x = 501,
  in the other at 532. It leaves about 105 to 120 px around the heads at 1080p.
- **Not explained by that alone:** a second man, about 1.5 m away, is bald at 0.5 m well inside the cut-out. A rectangle of his own would explain it (inferred). The capture didn't record scissor rectangles; the probe does now (tested in software only).
- *Static:* moving the group `hair` can't help. Its planes only choose cells of the density volume, and its other rows place that volume.
- *Expected at 0.065 m (calculated):* the margin is used up only by hair nearer than about 0.8 m. **Leave `hair` out**; look at close-ups and cutscenes later.

### Hair too bright in the right eye (offline, 2026-12-28)

**The hair asks its own shadow maps at the wrong place.** The maps are drawn from the lights as at rest, but the lookup starts from the moved camera.

- *Measured:* one eye shows it too (r18, 0.1 m): the sailor's hair is 1.3 to 1.4 times as bright in the first photo and 1.07 times in the second, where the ship lay differently. There the red-haired man's red goes from 9 to 19 of 255. Both are back at distance 0. Their skin and clothes stay within 2 %.
  In r19's pairs the hair's red differs by 0.8 at 0.01 m and 5.6 at 0.065 m. By lantern light mostly red grows, by daylight all colours by 1.9 times.
- *Static:* `HairStrandsComputeLighting*` subtracts row 0 of the main block from a strand's place, and `main` moves that row. Then it multiplies by matrices in `b0/space3` (2,816 bytes, rows 22 to 85, four a view) that expect a
  place relative to the **unmoved** camera. They lead into the hair's depth and opacity maps, for the sun and for lamps. So the lookup is off by the whole distance, and 6.5 cm is a third of a head: strands count as lit that lie deep in the hair.
- **Not the cause (static):** the highlight, whose view direction uses the moved row 0, as it should; the screen-space lookups, whose matrices are relative to the camera on both sides; the CPU's cut-out, which only cuts.
- That these matrices are the whole effect is inferred: they serve sun and lamps alike, and the fault shows with both. No run has tested it.
- **The cure is a new kind of rule,** built for the second-eye build and not yet run in the game: groups `hairlight` and `hairmask` (STEREO_PLAN.md, "Third build"). For each of those rows: `w += (x, y, z) . right * distance`. The search by value can't find them, because the camera isn't in them. The same matrices are in the two passes that draw the
  hair's shadow on skin and clothes, `HairStrandsDrawShadowMask*` and `HairStrandsDrawLocalShadowMask*` (`b0/space3`, 1,536 and 1,792 bytes bound, rows 2 to 65), so that shadow is off by the same distance. Sign and layout are checked against the shaders (static); the captures hold the blocks' sizes, not these rows' values.
- **Lamps too:** both shaders read lamps' places, and the hair's lighting also the matrices of their shadow maps, from buffers, relative to the camera (static). Rules for constant blocks don't reach these: in the right eye a lamp stands 6.5 cm beside
  its place, and its shadows are off as much. If lantern light on hair is still too bright after the cure, this is next. The scene's own lighting does the same: next section.

### Lamps light the right eye as if they stood beside their place (offline, 2026-12-28)

**The group `lamps` can't be complete, and no rule for constant blocks makes it so.** It moves the tiles in which a lamp is looked for. The lamp's place and its shadow matrices are in two buffers that no group reaches. No run has tested any of this.

- *Static:* all 40 pipelines in r18's frame that light the scene with lamps, and the three that make the lamps' shadow masks on it, work out a pixel's place relative to the **moved** camera (rows 87 to 90 of the main block, then without row 0).
  They subtract it from the lamp's place in `t48/space1` (96 bytes a lamp) and multiply it by the shadow matrices in `t49/space1` (744 bytes), which are relative to the **unmoved** one.
- *What it looks like (calculated):* at a given pixel and depth both eyes get the same result. So pools of lamp light, their edges and the shadows in them have no shift between the eyes and seem to lie far behind the deck they fall on.
  At 0.065 m and 1080p they are off by 85 pixels divided by the distance in metres: 28 at 3 m.
- **`lamps` alone is half a cure (calculated).** With `main` alone, tiles and light are both at the left eye's place, so they fit each other. With `lamps` the tiles move and the light doesn't: a strip of the same width can be cut off at one side of a lamp's reach, where it is weakest. Switch both on together.
- **So the tiles don't explain the dark squares of r16.** *Static, a candidate:* `DeferredLightingTilingClassifier*` picks the sunlight shader of each square, "fully in shadow" among them. It goes from the view to the world with rows 1 to 3 of `b0/space3`, which stay unmoved unless
  the group `tiles` is on (part of `light` until the fourth second-eye build), and it wasn't in r19. A square at a shadow's edge can then lose its sun or moonlight. Test: that one rule on and off at 0.065 m, at such a square.
- *Captured:* the CPU fills both buffers. In every frame with ordinary work (eight runs, 21 pairs) two copies from upload memory lie side by side, N times 96 and N times 744 bytes, with the same N, 4 to 10. No shader in the bank writes records of either size. That these copies are the two buffers is inferred from the sizes.
- **The cure:** the right eye already has its own copy of both, because they may be written by the GPU, but it is filled from the same source. Fill it from changed records instead, about 4 KB a frame. *Built and tested offline (2026-12-28), not run in the game:* `lamplight=1` in the second-eye build, off by default ([STEREO_PLAN.md](STEREO_PLAN.md), "Fourth build"). With `r` the camera's right and `d` the distance:

| Record | Bytes | Change |
|---|---|---|
| lamp, 96 | 0, three numbers | `- r * d` |
| shadow, 744 | six groups of 80 from 48, one per side of a cube: rows at +0, +16, +32, +48. The fifth, +64, stays | `w += (x, y, z) . r * d` |
| shadow, 744 | rows at 528, 544, 560, 576 (the pattern a lamp throws) | the same; 592 to 623 stay |
| shadow, 744 | six planes: direction at 624, 644, 664, 684, 704, 724, each with two numbers 12 bytes on | second number `+= first * (direction . r) * d` |

  The hair's lighting reads the same two buffers, so this cures its lamps too. `t59` and `t60/space1` have the same record sizes for the lights of what rays hit, and need the same change (static: [STEREO_PLAN.md](STEREO_PLAN.md), "Ray tracing for both eyes"). Passes whose shaders aren't in the bank may read lamps as well.

## GPU time per pass

In the same build, off by default. Not used in a game yet. It answers what one pass costs, for example tracing the ray list.

```ini
[times]
; read once
enabled=1
; presents per phase, 20 to 2000
presents=120
```

Hold the picture still and write a number of cycles (1 to 50, 3 if empty) into a file named `probe-times` in the run folder. Results: `probe/times-N.txt`, one per cycle, and a summary in the log.
Read one with `tools/lab/probe-report --times FILE --names NAMES.tsv`.

- **How:** timestamps written into the game's own direct and compute lists, at each change of compute pipeline. Draws get one line per set of render targets, by size and
  format ("draws to 4096x4096:f53"). Copies with clears, acceleration structures and Streamline each share one line.
- **Its own cost is in every result.** A cycle has three phases: stamps at the lists' ends only, all stamps, none. The log gives the frame time of each, the GPU time with few and with all
  stamps, and our own CPU time. If the frame times or GPU times differ much, don't trust the table.
- **Reading it:** a stamp waits for everything before it, so work that overlaps is counted once, for the earlier pass. Work of the driver's own that vkd3d-proton holds back lands in a later
  pass: it does this with acceleration structure builds (read in its source), so that line is too low and the next one too high.
- With the switch on, the log's `first use l EndQuery` and `ResolveQueryData` can be ours. Don't combine it with a capture.
- **Checked offline** (measured, `tools/lab/probe-test`, laptop RTX 5070): the picture is identical with stamps on. A pass with ten times the dispatches takes 9.0 to 9.4 times as long in three runs, and
  the other passes stay the same. There, 38 stamps a frame cost under 0.005 ms of GPU time and about 0.15 ms of CPU time over all threads. Resynced's frame would get far more stamps. The test fails if draws aren't stamped.
  The passive probe's machine code didn't change.

## The same layout in both games

The shaders that ran in Resynced's frame were compared with the shaders of the same name in Shadows (static): of 252 that both have
and that read `b0/space1`, 109 read the same number of rows there, and up to row 91 (byte 1472) these are nearly always the same rows. After
that, rows sit one or two apart. The block declares 5,156 bytes in Resynced and 4,628 in Shadows. So the camera's place in it is
expected to be the same in both, and the code uses one layout. The values were seen in Resynced only.

| Bytes | Content (Resynced, captured) |
|---|---|
| 64, 128 | view to world: this frame's, the previous one's |
| 192 | the same relative to the main camera: no translation for the main view |
| 256, 320, 384 | world to view, its rotation, the previous rotation |
| 448, 640 | projection: this view's own, the main view's. The latter probably with the lens of the frame before (STEREO_PLAN.md, "While the lens changes") |
| 512 to 639, 704 to 1471 | read by most passes, content not logged by the first probe: very probably the products and positions |

## The hang, and which rows may move

**Finding a camera by value is a search tool, not a permission to move it.** Constant blocks are bound with their size rounded up to 256 bytes, and rows a pass doesn't use can hold old
memory with a real camera position in it. A row may be moved only if a shader of that pass reads it as a camera. The build enforces this (offline test; not yet in a game).

### Did our build free or overwrite something the GPU was using? (2026-12-28)

One of our Direct3D 12 test programs caused the same Xid 109 on the laptop, very likely by releasing an allocator, a fence and buffers with work still pending. Both view builds were read for that (static): the one that hung in r8 (5b35668)
and the present one. What the game's memory looks like comes from ten captures (r5, r11).

**r8 freed nothing.** That build made no GPU object of its own: no upload heap, ring, descriptor, allocator or fence. At distance 0 it returned at once and didn't touch the game's memory. After the change to
0.5 m each submission mapped, read and wrote the game's constant blocks. The hang came seconds later, not within the first frames, so neither an object freed too early nor the change itself fits.

| Place | Guard | Verdict |
|---|---|---|
| Moved rows written into the game's upload memory | the list that reads the block is just being submitted, so the game must keep the block | sound. In Resynced every constant block the CPU can write lies in **one** 43 MB buffer that was there in all ten captures and never bound as anything else: no indirect arguments, no vertices. In the six frames compared no two blocks overlapped, and the game binds no root constant buffers |
| The change 0 -> distance, and back | none | blocks that the game doesn't write again change while earlier frames read them: one frame or so with both positions, at each change |
| Time between reading a block and writing it (r8: up to 10 ms a frame) | r8: none. Now: read again just before the write; what the game wrote meanwhile stays, and is counted | r8 could put an old row over a new one, but only in a block that no list was using: it also took blocks that no shader read. The present build doesn't look at those |
| Rows put back after 64 presents | the row still holds exactly our value | was reachable after the game let the buffer go: vkd3d-proton frees a buffer's memory before it tells us. **Fixed**: the buffer is held |
| `[steps]` marks, `[times]` stamps | memory kept for the whole run; stamps are given back by a fence for each queue | sound while running. At the process's end the DLL released both, perhaps under running lists. **Fixed**: never released |
| `anvil12-probe-test`, `anvil12-view-test` | a fence for each frame | after a timeout they released everything with work pending: **the fault in question, fixed**, they now end at once. Also fixed: compute wrote an image that the last frame could still be reading, builds into the same memory without a barrier, and a root constant buffer left unset that the shader read. The last one stopped the laptop's AMD GPU (page fault at address 0, ring reset) |

**Can a loop count be overwritten or taken from a foreign block?** (static, and a limit in the build)

- The build copies no blocks. It adds to coordinates in place, in rows that the shader's own rule names and where the camera's position is found.
- In the rows of the 163 shader rules, and in those of `main` over all 3,683 shaders that read the main block, no shader reads a moved row as whole numbers. Counts do lie right behind some: row 900 in `CullInstancesBinary*`, row 28 in `CullPassBatches*`.
  `materials` (off) has shaders that read rows 9 and 13 as whole numbers: one more reason to leave it off.
- r8 wrote whole rows, 16 bytes, so also a fourth number it had not meant to change. Now only changed numbers are written.
- **Limit:** a number that is a small whole number, infinite or not a number, before or after, or that would change by more than a camera's step can cause, leaves the whole block as the game wrote it. The first 32 cases are logged with
  row, value and shader, and the report counts them. In the test there are none; the game hasn't run with it.

**Descriptor heaps in the driver** (Xid 109 on RTX 50 cards with DXVK, [DXVK issue 6067](https://github.com/doitsujin/dxvk/issues/6067)): **not in play in r8.** GE-Proton11-12 has vkd3d-proton 8293130eb. There `VK_EXT_descriptor_heap` is only used with
`VKD3D_CONFIG=descriptor_heap`, or by itself for World of Warcraft and NBA 2K27 (its source; and its DLL, run on the laptop's AMD GPU under the game's exe name: off by default, on with the option). The lab sets no such option. The runs' vkd3d logs are empty,
so they don't say. Proton Experimental's 91320c71a uses heaps **by default**; there `VKD3D_CONFIG=no_descriptor_heap` turns them off. That version was set in the lab for some minutes, without a start.
- *Another suspect, not tested:* `VK_NV_raw_access_chains`. Users report Xid 109 with it in DXVK, on an RTX 2070 and a 5070, also with descriptor heaps off. This vkd3d-proton uses it whenever the driver has it; `VKD3D_DISABLE_EXTENSIONS=VK_NV_raw_access_chains` turns it off
  (its README and source).

**Slot and size don't name a layout.** 104 of the shaders that ran in r5 read a block at `b0/space5` of 256 bytes, with many layouts. The list has to be kept by
pipeline (or shader digest), slot, *declared* size and row.

How the rows below were judged (static): every shader in both games' banks was disassembled (6,050 and 5,857), and each row sorted by use: subtracted from a position, used as a
matrix or plane row, an integer, or something else. For Resynced this was joined with the passes of r5 and the finds of r8. A "matrix or plane" pattern also fits things that
aren't cameras. Shadows has never run here, so its rows have no values behind them: they are candidates.

| Block | Resynced: declared size, rows | Shadows: declared size, rows | Read by |
|---|---|---|---|
| `b0/space1`, main | 5,156: 0, 1, 4, 16, 32, 44, 52, 57, 59, 83 (first row of each field), 65 (x, y only), 251, 288 | 4,628: 0, 4, 16, 32, 44, 52, 57, 59, 83. 65 (x, y only) in terrain shaders only. No shader takes row 1 as a point. 251 and 288 have other uses: **don't move** | most passes |
| `b0/space2`, `CullInstancesBinary*` | 15,032: 899 | 15,032: 899 | instance culling for shadows |
| `b0/space2`, `LocalSkylightUpdateHQ*` | 3,312: 3, 22 | 3,984: 3, 61 | local skylight |
| `b0/space3`, `VolumetricFog_*` | 6,480: 5, 6 | 6,528: 5, 6 | fog volume |
| `b0/space3`, `TerrainPatch_OcclusionCulling` | 188: 8 | 188: 8, the same | terrain patches against the depth pyramid |
| `b0/space3`, light tiling; `CbtComputeVertexPositions*`; `CbtClassify*` | 2,360: 1; 888: 2; 552: 0 | none of these shaders | lights, water |
| `b0/space3`, hair | 17,384: planes 1 to 6 (`HairStrandsCulling`); 23 of each group of 45 (`HairStrandsProcessGuide*`, `HairStrandsWriteGuides*WriteDensityData*`); 27 of each group (`HairStrandsProcessDensityUseHZB`) may be the depth pyramid's camera. The simulation itself reads none of them | other layout, not resolved | hair |
| `b0/space4`, `MPHCullInstances*` | 23,700: 7; arrays of 32 views from 166 (eye, high part), 230 (eye), 294 (depth plane), 424 (six planes a view) | 24,132: 7; arrays from 194, 258, 322, 451 | micropolygon culling |
| `b0/space4`, `MPHCullClusters*` | 23,684: one row earlier: 6; 165, 229, 293, 423 | 24,116: 6; 193, 257, 321, 450 | micropolygon culling |
| `b0/space4`, `CullPassBatches*Frustum*` | 1,080: planes 12 to 27. Not 28, 45, 62: how many planes there are. The view matrix in row 0 is there (r5) but no shader reads it | 544: planes 12 to 27 | pass batch culling |
| `b0/space5`, `MPHCullBVH*` | 23,108: arrays from 193 (eye), 257 (depth plane) | 23,092: the same | micropolygon culling |
| `b0/space5`, `ClusteredInstanceCulling*`, `IndexedInstanceCulling*` | 1,456: 0, planes from 2, 69, 77 (the depth test's place) | 928: 0, planes from 2, 36, 44 | instance culling |
| `b0/space5`, `VolumetricFog_LightCullmask*` | 6,316: 1 | 6,316: 1 | fog volume |
| `b0/space5`, `SimulateRainDrops*` | 280: 1 | the same | rain |
| `b0/space5`, `HZBCompute`, `HZBComputeDatabase` | 304: 5 (eye, high part). Not `HZBComputeShadow`: a shadow's view | 304: 5, the same | the depth pyramid's visibility test |

In the arrays only the views that stand at the main eye move: 0 and 10 in r8. In front of them are 5 views of seven rows each in Resynced and 9 in Shadows, which is why Shadows' arrays start 28 rows later.

- **Taken off again after a second look at the shaders:** `VolumetricFog_SunSkyLighting*` row 1 (a texture offset) and `GpuCompositing_WaterCombineWaves*` row 6 (offsets of four texture layers).
- **Left off, whose they are isn't known:** planes from row 130 in `CullInstancesBinary*`. Think of them if objects vanish at the picture's sides.
- **Not to be moved in Resynced:** `b0/space3` 512 rows 0, 4; `b0/space3` 3,840 rows 4, 5; `b0/space4` 2,816 row 4; `b0/space5` 3,840 rows 4, 5; `b0/space5` 6,400 row 5; `b0/space6` 256
  row 0. The search found a camera there, and no shader in the bank that ran reads one. Rows 8 and 67 of the main block: no named shader reads them at a fixed row.
- **Can't be judged:** rows 9 and 13 of the 512-byte blocks at `b0/space2` and `b0/space4`, 133 blocks a frame. Over 100 indirect draws a frame bind them with material shaders, which aren't in the
  bank. Saving those shaders when the game creates its pipelines would settle it.
- **Not listed yet for Shadows:** shaders that Resynced doesn't have, and blocks where the search never saw a value. `b0/space3` of 1,260 bytes (deferred lights) and `b0/space4` of 2,400 (water) have
  rows used as points and need values first.

**Could a moved camera overflow a list or make a loop run long? (static, 2026-12-28)** Nothing was found that would. Every shader of the bank was searched for counters that become a write position and for
loops without a fixed limit; read by hand were the passes named here. 747 of the 940 shaders that ran in r5 and r11 are covered; the other 193, vertex and pixel shaders, aren't in the bank.

- *Micropolygon culling* writes through `min(size - n, index)`, and its indirect arguments are held to the size. Too many clusters give no draw at all: missing geometry, not a hang.
- *Light, decal and cull loops* clear one bit a round, at most 32, over a number of words that a constant block gives.
- *The software rasterizer* holds each triangle's box to the view before it loops. A step along the camera's right axis, as here, keeps every depth, also with the camera pitched or rolled.
- *The water tree* (`CbtSplit`) walks to neighbours without a fixed limit. It goes on only at a node it is the first to mark, or while a shared budget lasts, so with a sound tree it ends. A tree that is already
  damaged could make it long. Whether the marks are cleared every frame wasn't checked.
- **The water tree reads two blocks.** It splits by a view-projection in its own block (`b0/space3`, 552 bytes, row 0) and merges by the distance to row 0 of the main block. So the group `main` moves both; before, the
  first step would have moved them apart.
- *Splashes* (`SplashAllocateAndClassify`) wait for another thread group, up to 10,000 rounds. Row 0 of the main block decides the size class of a splash, so **`main` reaches this pass too**, not only the group `splash`.
- *Lists written without a comparison:* tile lists, `IndexedInstanceCulling`, `HashCulledPassBatches`, `WriteInstanceInfos`, rain, hair and the decals' cluster list. Most add at most one entry per tile or object, so
  a move changes which, not how many. Not compared with the buffers' sizes; decals and hair can add several.
- *Not checked:* tile, slice and cascade numbers one by one, ray queries, and every pair of passes that see different eyes while only some groups are moved.
- Origins hung the same card with the same Xid 109 and runs none of these shaders. If both have one cause, it lies in the driver, the translation layer or the machine (inferred).

## Every place the camera reaches

1,416 draws and dispatches. *Shift*: the camera was seen there. *Leave*: must not or need not move. *Unknown*: the first probe couldn't tell. The
code moves only what the list above allows, whatever this table says.

| Where | Passes | Verdict |
|---|---|---|
| `b0/space1`, main view: 1,021 items in 488 passes | everything drawn, lit or composed for the picture | **shift** |
| `b0/space1`, 37 blocks of other views: 326 items in 32 passes | shadow maps: 29 blocks with a flat (sun) projection, 8 of point lights | **leave**: the same for both eyes |
| `b0/space4`, 1,280 bytes | pass and instance culling (`cullpassinstances`): 35 items with the main view, 28 with others | **shift** the main view's planes; its matrices aren't read |
| `b0/space5`, 512 bytes | one drawing pass: view and previous view | **unknown**: its shaders aren't in the bank |
| `b0/space3`, 512 bytes | part of the depth reprojection for culling (7 items) | **unknown**: only a projection was seen |
| `b0/space3`, 520 bytes (bound as 768) | birth and movement of particles (`SplashGPUSpawnBirth`, `…Spawn`, `…Update`): rows 4, 6 and 7 are the main camera's rotation, its shift from world to view and its position (static, captured); rows 9 to 32 have room for three more views | **leave, and simulate once for both eyes:** moving it would put each eye's particles on different spots (STEREO_PLAN.md, "White splashes in the right eye") |
| `b0/space3`, 768 bytes | the GI denoiser (MSD) and its upscale | **leave**: rotations, projections and the step since the last frame. That step is the same for a moved camera, except while turning |
| `b0/space4`, 23.7 KB, and `b0/space1` | micropolygon culling (`mphculling`), 30 items. In Shadows `b0/space4` only | **shift** the eye's position, one per view (static). It is stored in a high and a low part; only the high part moves. The matrices beside it are relative to the camera and stay |
| `b0/space5`, 304 bytes, no `b0/space1` | the depth pyramid's visibility test (`hierarchicalvisibility`), 31 items | **shift**, the same high part (static, from Shadows). Making the pyramid itself: **leave** |
| `b0/space2`, 15 KB; `b0/space5`, 1,456 bytes | instance culling (`cullinstances`, `instanceculling`): planes and positions | **shift** expected (static, from Shadows) |
| `b0/space3`, 188 bytes, no `b0/space1` | terrain patch occlusion culling | **unknown** |
| `b0/space3`, 72 bytes | clusters of lights and decals. The lights' ran only with ray tracing on (captures of r15 and r17) | **leave**: the size of the grid (static). The lights' places are in `b0/space5`, which the group `clusters` moves, see [STEREO_PLAN.md](STEREO_PLAN.md) |
| `b0/space0`, 23.4 KB, one for the whole frame | declared in 38 of the frame's 127 shader files: lights, shadow masks, water, GI | **unknown**: probably light lists and shadow matrices |
| `b0/space1` plus small blocks | ambient occlusion, screen reflections, sun shadow mask, screen-space shadows, GI rays from the screen | **shift** by `b0/space1`; their own blocks **unknown** |
| `b0/space2`, 2,848 bytes; `b0/space3`, 6,480; `b0/space4`, 1,064 | clouds, fog volume, sky in the distance | **unknown** |
| `b0/space3`, 600 and 888 bytes, and others | water surface, waves around the camera, foam | **unknown**: grids that snap to the camera should be left |
| Motion vectors: `b0/space1` rows 44 to 47 and 83 to 86, `upscalerpreprocess` | camera motion for DLSS, only where nothing was drawn (the sky); elsewhere it takes the motion texture (static) | follows: both frames' cameras move together |
| `b0/space4` and `b0/space2`, 512 bytes, rows 9 and 13 | drawing materials. Row 9 is this view's view-projection: it equals row 32 of the main block of the same draw, in shadow maps too. Row 13 is the main camera's, even in shadow maps, probably the previous frame's (captured; the last part inferred). In 16 blended draws row 13 is another matrix, which the search can't recognise | **unknown**: moved in r17 without a fault and without a visible effect |
| `b0/space3`, 256 bytes, `CS_MPHPrecomputeInstanceMVP` | the micropolygon objects' matrices, this frame's and the previous one's | **shift** rows 4 and 10 (r18: row 10 removes the smear) |
| `b0/space3`, 256 bytes, `tiledzbinlighting` | lights drawn as volumes into 160x90 tiles, ray tracing off (captured). Rows 0 to 3: the matrix from the light's volume to the picture (static) | **shift**, but the light's own transform is in it, so the search can't recognise it |
| Written by compute from the above | draw arguments, tile lists | follow by themselves. The instance matrices for micropolygons were listed here by mistake: they have a block of their own, above |
| `slSetConstants` (position, clip to previous clip) | DLSS | **leave** for now. Super Resolution is expected to work from the motion vectors; frame generation will need it |
| World-space work: probes and probe rays, cube maps, skinning, hair, cloth, simulation, sky tables | | **leave** |
| Exposure, bloom, tone mapping | | **leave**: no camera seen |
| `ComposeUICompute` | HUD | **leave**: it reads no camera block |

**Different in Shadows** (static, from the review): slots and sizes, so nothing here keys on them. Pass batch culling takes up to 16 planes. Only
there: `terrain.hlsl`, `terraindeferredgbuffer`, `newsslr`, `aerialperspective`, `skylookups`, `volumetricclouds`, `cloudsreconstruction`,
`triangleculling`, `batchcompaction`; all **unknown**. In both games rows 64 and 65 of `b0/space1` bend the world with distance from a centre,
probably the camera's place. The search leaves that alone, so both eyes would share one bend.

**The log should confirm** that row 57 of `b0/space1` is the eye's position: `point@912`. Many shaders subtract it from positions, some row 58 as well.

**Known limit:** while the camera turns on the spot, a previous position that stands alone, outside a matrix, can't be told from this frame's.
It is then moved along this frame's right axis: 5 mm off at 0.1 m and a fast turn (0.05 rad a frame). If a pass makes motion vectors
from it, they are off by that much. Matrices are told apart by their own right axis.

Not reachable this way, so a fault may come from here:

- 141 table bindings read a 100 MB buffer that the CPU writes, mostly instance culling, skinning, hair and unnamed drawing shaders. If objects
  are stored there relative to the camera, they won't move.
- About 0.3 MB a frame is copied from upload memory into GPU buffers (instance hashes, light volumes and others).
- `b1/space0`, 112 bytes, lies in memory the CPU can't read. Fog, reflections, GI probes, hair and local tone mapping read it.
- What the game leaves out on the CPU before Direct3D sees it.
- Command bundles are not followed. The log has a line `first use l ExecuteBundle` if the game uses one; Resynced's frame had none.

## What a right result looks like (written before the run)

Distance 0.5 m first, because it is easy to see, then 0.065 m, an eye's distance. Two pictures at distance 0 come first, to know the
noise. At 1920 pixels wide and the captured field of view, a point moves left by 1304 x distance / depth pixels:

| Depth | at 0.5 m | at 0.065 m |
|---|---|---|
| 5 m | 130 px | 17 px |
| 50 m | 13 px | 1.7 px |
| 1,000 m | 0.7 px | 0.1 px |

1. Near things move more than far ones, all to the left for a move to the right, by the amounts above. Nothing moves up or down.
2. HUD, sky, moon and far horizon stand still.
3. Shadows stay on the things that throw them. Water, fog and light stay where they are in the world.
4. After 60 still frames nothing trails, shimmers or crawls that didn't at distance 0. One short smear at the moment of the change is
   expected: the previous frame really was elsewhere.
5. Back at 0 the picture is the first one again.
6. At the picture's edges things may be missing in a strip as wide as the shift, since the CPU chose for the old view. This is expected, and it is what
   a wider field of view for culling would solve later. It is not a kill.

| Fault | Points to |
|---|---|
| Nothing moves at all | `b0/space1` isn't read as expected: the log says whether the camera was seen |
| Everything moves by the same amount | a projection was moved, not a position |
| Some objects stay still, others move | objects stored relative to the camera: the CPU-written instance buffer |
| Objects vanish or flicker inside the picture, worst near other objects' edges | depth pyramid test or its reprojection: `hierarchicalvisibility`, `b0/space3` 512 |
| Objects vanish at one side of the picture | side planes: `b0/space4` culling, `mphculling`; if both are moved, the CPU |
| Only fine detail or whole clusters vanish | `mphculling`, `b0/space4` 23.7 KB. While moving: first look at "before the camera (... with last frame's)" in the log, which must be 0 |
| Shadows slide over the ground by the move | sun shadow mask or light matrices in `b0/space0` made relative to the camera |
| Lamps light the wrong patch, in squares | light clusters, `b0/space3` 72 |
| Dark or light rims that follow edges, wrong contact shadows | ambient occlusion, screen-space shadow: inverse matrices in their own blocks |
| Reflections shifted against the water | screen reflections, or the water's own blocks |
| Fog or clouds shifted against the land | `b0/space3` 6,480; `b0/space2` 2,848; `b0/space4` 1,064 |
| Water slides or shows a grid | wave grids moved that should be left |
| Blotchy light that crawls and never settles | the GI denoiser: its step since the last frame |
| Constant blur or trails at rest | motion vectors: only one of the two frames' cameras moved |
| HUD moves | a camera inside the HUD's own passes |

To pin a fault down, take slots out live with `skip=`, or start with `only=b0/1` and add. **Kill for a second eye by this route:** geometry
still culled wrongly inside the picture with every camera found and moved.

## The next captures

Both use the `anvil12-view` build at distance 0, so one launch serves the captures and the move.

- **Ray tracing "Extended".** The shader file has 20 ReSTIR shaders in both games (static); none ran at "Standard". Look for `restir.hlsl`
  in `probe-report --names --passes`. If none runs here either, sharing between eyes has only the list of rays to work on.
- **Frame generation at 2x.** A frame of the game's own then spans two presents, so capture four: write `4` into the `probe-capture` file. The log
  counts presents and Streamline frames between two requests. **Generated frames are real if presents are twice the Streamline
  frames** and the pictures between two rendered ones differ from both. The capture shows which buffers are tagged, by which call.
  Don't go from 6x to Off in the menu: that crashed twice in four tries. Stop the game and change the setting outside.

## Towards a second eye

The camera code already gives what a second pass over a command list needs: which fields to move, and by how much for each frame. Still missing: an
off-centre projection for the screen's distance, a second set of descriptors and GPU-written resources, and replaying lists. **The second set
has to repeat the game's own memory placement:** it puts many resources in the same memory, so copies placed the same way need about 1.6 GB
against 7.2 GB for separate ones (captured). The probe already records each resource's heap and offset, which is what this needs. Not built.
