# Fanous: Assassin's Creed Mirage

Fanous (id `fanous`, until 27 December `mirage`) is the Direct3D 12 port in progress for `ACMirage.exe` and
`ACMirage_plus.exe` (ubisoft:6100, patch 1.1.1). It builds from Bifrost's sources (`ANVIL12_SOURCES` in
CMakeLists.txt) and adds `src/ports/fanous_settings.cpp` (the game's graphics settings). **Everything is off by default.** 0.1.0-dev.3 is the first version that was shipped (29 December 2026, one PC): 2D in SDR, without 3D on its options page. Runs named rN
are runs of the lab instance `mirage` on rayblaster (RTX 5090, GE-Proton11-12, 1280×720@60 unless stated, no network but
Quiver's own). r30 to r35 (28 December 2026, Quiver r2739) ran one build, r30 to r34 with frame generation on. All six
ran to their planned end; the kernel log, followed through each run, has no fault of the graphics card.

## What Mirage shares with Valhalla

- *Static:* `ShaderDataDX12.bin` has Valhalla's format, with 6,803 shaders, all DXIL. 4,965 of Valhalla's
  permutation names are there again. `tools/lab/port-shaders mirage` makes the table.
- *Live, r5:* the camera constants are at `b0/space1` in the same rows as Valhalla's (dumped from the TAA pass:
  rows 0 to 81). The game binds 2,560 bytes. Rows 82 and up aren't fully understood.
- *Live, r4:* the UI is composited by `PS_ShadePixel` with `CompositeTextureInvSrcAlpha`, as in Valhalla.

What differs:

- *Live, r4 and r5:* the scene's TAA permutation has the suffix `WithSharpen`. With DLSS chosen in the menu,
  `CS_GeneralUpscalePreprocess` runs instead of TAA.
- *Live, r6:* another pass sits between TAA and the UI, so the UI doesn't read TAA's own output.
- Bifrost's render scale and marker positions use addresses in Valhalla's executable, so they are left out.

## Stereo 3D

*Live, r7:* both eyes are rendered, with Bifrost's method (docs/PORTS.md): each command list, writable resource and
descriptor heap has a twin, and each eye has its own camera. The disparity follows distance: −4 px on the
character, +3.5 px on a door behind them, +6.25 px on the far wall and 0 on the HUD, at 640 px per eye with the
default separation and convergence.

![The two eyes in Harbiyah, r7](img/mirage-second-eye-r7.jpg)

In r6 the two halves were the same picture, to the pixel, and looked fine. Look for `packed synchronized stereo
frame` in `fanous.log`, and measure the halves.

### DLSS for each eye

*Live, r12:* with DLSS at Native (DLAA) both eyes are rendered and upscaled, each by its own DLSS. Standing still, at
640 px per eye: −3.5 px on the character, +1.5 on the ground, +3.5 on the door, +4.25 to +5.25 on far walls, 0 on the HUD.

![DLSS in both eyes, r12](img/mirage-dlss-3d-r12.jpg)

Mirage calls NVIDIA's NGX library itself. Bifrost's pairing can't repeat that call, because DLSS's own work
doesn't go through the command list functions it hooks. `src/ports/bifrost_game_ngx.cpp` redirects three
exports of `_nvngx.dll` (create, evaluate, release). Each DLSS feature of the game gets a second one for the right
eye, evaluated on the right command list with that eye's textures (5 of its own, none shared: log of r12), so each
eye has its own history. The game's DLSS version, preset and quality stay in use.

The scene camera comes from `CS_GeneralUpscalePreprocess`, which by its place in the shader table comes before XeSS and FSR
as well; neither has been tried in 3D. *Live, r9 to r12:* the game fills that camera block only after it has recorded the pass, so the
mod reads it when the list is submitted. The block leaves the picture size at 0 there, so the size comes from the
number of 16×16 groups. In r8, before this was fixed, DLSS ran for both eyes and the halves were the same picture.

### What the eyes must not share

*Live, r14 to r16:* bright square tiles flickered in the left eye, most visibly after fast turns (first seen in r7).
Mirage keeps 11 GPU-written buffers in reserved resources (720 MB of address space, r18), and Bifrost made no copy of
those for the right eye. Each now has a full copy, as an ordinary buffer, so 3D needs up to that much more
video memory. Ten fast turns at zero separation, where both eyes must be equal, five pictures each:

| | pictures where the eyes differ |
|---|---|
| shared (r14) | 15 of 50, always brighter in the left eye |
| own copies (r16) | 0 of 50 |

![Left eye, right eye and difference before the fix, r14](img/mirage-shared-buffers-r14.jpg)

The likely mechanism is that the right eye's commands clear a buffer while the left eye still reads it; that order wasn't
observed directly. Valhalla's 3D makes the copies too, since it keeps such buffers as well (at least ten, about 450 MB; live,
r1 of the shared-code check). That part is written but hasn't run there yet, and nobody has seen the flicker in Valhalla. In the lab the log names everything the
GPU writes that both eyes share (`both eyes write one ...`); in r16 there was nothing left.

*Live, r18:* the probe captured one frame in the world: one graphics queue, one submission, no ray tracing. The only
commands in it that the second eye doesn't repeat are GPU queries (10 `BeginQuery`, 16 `EndQuery`, 11
`ResolveQueryData`). *From the capture:* six of the ten measured ones count visible water (rivers, puddles, a visibility
pass) and three are single quads late in the frame; one was empty. The game reads most answers on the CPU, for the left
eye only. So water that only the right eye sees could be missing. Not seen so far.

In the same frame three draws are skipped or not by a buffer that compute shaders fill (`SetPredication`). The right eye
now decides by its own copy. It has run since r19 without visible harm; no view where it matters was compared.

The camera rows that Bifrost doesn't move (84, 92, 106, 114, 134, 146, 147, 150, 154) are right as they are. *Static, all
shaders in Mirage's and Valhalla's banks:* no shader there reads the last seven, and 84 and 92 are fog parameters. The camera
position seen there in r5 was leftover memory. Materials' own shaders aren't in the banks (326 of the 709 that ran in r18).

### Checking the two eyes against each other

`tools/lab/eyecheck shot.png ...` takes side-by-side 3D screenshots and counts the 16 px blocks of each eye that have
no match in the other eye at any shift up to 16 px. On the pictures from r7 it marks both coloured patches after the
fast turn (8 blocks in the left eye) and finds nothing in two other pictures taken while moving. Edges of objects
right beside the camera are counted too (50 blocks in the left eye, 57 in the right, in a picture without a fault),
so compare a count with the same view in a good run. It also shows how much each eye changed since the last picture,
which gives away an eye that has stopped updating.

*Live, r29* (virtual clock, DLSS Native, half width): at zero separation both halves must be the same picture. Stills every
5 or 6 frames, counted as different when a 16 px block or more than 0.05 % of the pixels differ:

| | stills that differ |
|---|---|
| walking and turning, near posts, trunks and people fading at the camera | 0 of 155 |
| running, climbing, jumping, swinging, turning | 1 of 144 |
| the map, opened and closed | 0 of 6 |

The one difference was a patch of ground, 37 by 43 px, that had just come into view: sharp in the right eye, still soft in
the left. The next still was equal. With the normal separation, objects right at the camera (a lantern, a post, a palm
trunk) are blurred and faded alike in both eyes, and shifted in the right order. The map is flat, at the screen's depth.

![A lantern and a palm trunk right at the camera, r29](img/fanous-near-objects-r29.jpg)

Limits and faults:

- While turning past something very close at full width (r25), a blurred band sat in a different place in each eye: 620 of
  4,020 blocks without a match, no colour fault. Explained as a fading object right at the camera, by the control below;
  that same view wasn't found again.
- The interaction marker on the door sits about 4 px too near: it shows at the character's depth, not at the door's.
  See "Markers at their target's depth" for the plan.
- Seen: one quarter by day and at dusk; standing, turning fast, walking, running, climbing, swinging; the map; DLSS
  Native, Quality and half size (r35), and TAA. Not checked: water, interiors, cutscenes, HDR, and Eagle Vision (its button was pressed
  in r32, but the picture doesn't show the effect).
- **Full width hasn't reached a display yet.** In r25, r26 and r31 each eye was drawn at 1920×1080 into a buffer 3840 wide, but the lab's display
  was 1920×1080, so the swapchain that left the game was 1920×1080 too (Sight's log): the picture was squeezed to half width on its way
  out. This file used to call these runs 3840×1080. What the next one needs is under "The next starts".

## Frame rate

*Measured, r19 to r27:* RTX 5090, the same street by day, real clock, no other game running, `[debug] timing=1`. All rows were taken under `quiver lab gpu` (`quiver lab gpu --for mirage -- quiver lab shot ... --settle 26`).

| | standing | walking and turning | worst frame |
|---|---|---|---|
| 2 × 1920×1080, 3D, DLSS Native (r25) | 88–90 fps | 88–95 fps | 19 ms |
| 2 × 1920×1080, 3D, DLSS Quality (r26) | 98–99 fps | 96–108 fps | one of 68 ms |
| 1920×1080, 2D, DLSS Native (r27) | 148–152 fps | 140–149 fps | 27 ms |
| 1280×720 half width, 3D, DLSS Native (r24) | 100–101 fps | | 13 ms |
| the same with TAA (r23) | 102–103 fps | | 15 ms |
| the same before the changes below (r22) | 13.3 fps | | 108 ms |
| 1280×720, 2D (r21) | 154–157 fps | | 11 ms |

The first two rows drew full width per eye, but showed it squeezed into 1920×1080 (above). So 90 pairs a second aren't held steadily at full width: Native needs 11.1 to 11.4 ms, and Quality's worst frames miss it.
In 3D the GPU works nearly the whole frame. Resolution matters little: Quality at full width costs about as much as half width.

Where the GPU's time goes in 2D: *measured, r28* (the view build's `[times]`, docs/ANVIL12_VIEW.md; 1280×720, DLSS Native, the same
street, standing still, under the lock, three cycles of 300 frames that agree within 0.03 ms). 4.5 ms per frame in all; the groups are
made by pass name (`GPU time of draws by render target` for the draws):

| | ms | |
|---|---|---|
| culling, main view and shadows together | 1.25 | per eye; the shadows' part could be shared, its size is unknown |
| scene geometry | 0.88 | per eye |
| shadow maps (9 passes to 4096×4096) | 0.46 to 0.48 | same for both eyes |
| copies, clears and resolves | 0.41 | mixed |
| cloud compositing | 0.36 | 0.24 of it blends the cloud cache, which may be the same for both eyes |
| small sky and noise targets | 0.19 | same for both eyes |
| reflection cube maps | 0.12 | same for both eyes |
| skinning, splashes, grass, snow | 0.08 | same for both eyes |
| light probe cascades | 0.05 | same for both eyes |

3D draws all of it twice. The parts that are surely the same for both eyes add up to about 0.9 ms of the second eye's 4.5 ms, half of it shadow maps.
Which passes are the same is judged by their names, not proved. So sharing them all would bring a pair from about 11.2 ms to about
10.3 ms at full width (an estimate): enough for 90 pairs standing still, with little to spare.

What made 3D slow (r22): the camera blocks were read back from upload memory with ordinary copies, 110 µs each, about 475
per frame, behind one lock. That took 34 ms of each submission and held up the recording threads. Streaming loads take
about 5 µs with the waiting (r19). List state in private data and the lock around the descriptor record cost less here than in the
test program (docs/PORTS.md, `[debug] timing`).

## Frame generation

**It runs in Mirage, 2× in 2D and in 3D** (r30 to r34). It is NVIDIA's DLSS Frame Generation, 2× to 4×; 3× and 4× ran only in a stand-in
program. It is off by default and starts only if `[fg] enabled=1` is set when the game starts; after that it can be switched live.

*Live and measured in Mirage* (RTX 5090, walking and turning by day in Harbiyah; intervals over 1,200 pictures per row):

| | pictures a second | between two pictures: median, 99 %, worst | generator |
|---|---|---|---|
| 2D, 1280×720, DLSS Native (r30) | 60 from 30 | 16.7, 18.0, 30.5 ms | 0.9 ms |
| 2D, 1920×1080, DLSS Native (r34) | 60 from 30 | 16.7, 18.7, 33.2 ms | 1.0 to 1.3 ms |
| 3D, 1920×1080 per eye, DLSS Quality, 90 Hz display (r31) | 90 from 45 | 11.1, 12.6, 13.9 ms | 1.7 to 2.1 ms for both eyes |

- Rendered and generated pictures alternate without a break in all three rows, and no run dropped a picture. Late pictures came mostly
  while the game loaded, around menus and size changes, and with `verify` on.
- **The generated pictures in 2D are right by measurement** (r33, `[fg] verify=1`, 215 checks): while the camera moves, 72 to 100 % of the
  changed pixels lie strictly between their two neighbours, about halfway (0.44 and 0.56 of a distance of 0.99).
- **In 3D they are right by eye, not by measurement:** `verify` doesn't work in 3D. Five pictures taken while walking and turning show no
  tear, ghost or doubled edge in either eye, and the distances between the eyes are in the range seen with it off (−2 to +1 px in the
  same place). Whether a given picture was a generated one isn't recorded; every second one is.
- The map, the pause screen, off and on again three times, and the game's own Quit to Desktop work (r32, 3D). The game ended with exit
  code 0 within 4 s.
- **Changing the size works with it on** (r30, r33, r34): Windowed, Fullscreen and back, and at 1920×1080 a real change to 1600×900 and
  back. The swapchain resized without waiting, and the generator was made again each time. A smaller Resolution in Borderless changes only
  the size the game renders at. The interface pass then scales the scene, so frames are generated with the interface in them.

![Frame generation in 3D while walking, r31](img/fanous-fg-3d-r31.jpg)

How it works (*static*, `src/ports/bifrost_guides.cpp`, `bifrost_present.cpp`, `bifrost_pacer.cpp`):

- Motion, depth and jitter come from the game's own DLSS call, once per eye, so **the game's upscaler must be DLSS** (DLAA too).
  The camera comes from the upscaler's constants, moved to each eye and without its jitter.
- The picture without the interface is drawn a second time from the interface pass's own scene input, so the interface stands still.
- In 3D each eye has a generator and a history of its own. A generated pair is shown only when both eyes have one. A frame drawn for
  one eye (menus, loading) is shown alone to both, and both histories start again after it.
- Bifrost's present thread shows the pairs at equal distances, and the game is held to the target rate divided by the multiplier:
  45 pairs for 90 Hz.
- Quiver's readout `fg.stereo` ("Frame Generation in 3D") and the log say "on", or why it is off.

Limits: DLSS only; in HDR only HDR10 (see HDR below); not in 3D with `present_thread=0`. If the interface pass scales the scene, frames are generated with
the interface in them.

*Measured in the stand-in* (`tools/lab/fanous-fg-test` and `fanous-fg-check`, RTX 5070 Laptop, GE-Proton11-12, 27 December 2026):
a scene of boards at 6, 9 and 14 m that the camera passes sideways, with real DLSS calls. Every picture that reached the swapchain is
measured.

| | result |
|---|---|
| place of the boards, 2×, each eye | halfway between the rendered ones: −4.35 px per picture for −8.69 rendered; the board that moves by itself too |
| 4× | a quarter each: −2.17 px |
| distance between the eyes, generated and rendered pictures together | −4.73, −7.89, −10.08 px; by the camera −4.71, −7.85, −10.09 |
| 960×540 with jitter to 1280×720 per eye | halfway as well; distance between the eyes within 0.3 px |
| the interface | no pixel moves in any of 24 pictures |
| pace, full width (2×1280×720) at 90 Hz | 90.2 pictures a second from 45.2 rendered pairs, 11.1 ms apart (sd 0.9 to 1.4) |
| cost of generating | 1.5 ms in 2D, 3.1 ms for both eyes |
| 3D without frame generation, half and full width | every picture rendered, distance between the eyes as above |
| menu frames in between, off and on again, resize, closing the swapchain | nothing lost or hung; generation comes back |

Not seen in Mirage yet: 3× and 4×, cuts and cutscenes, HDR, a run longer than nine minutes, and any card but the RTX 5090.
Valhalla can end itself with frame generation on (docs/PORTS.md, Known problem); Mirage didn't in five starts.

## The package in the game: r36 and r37

*Live, 29 December 2026* (0.1.0-dev.2, RTX 5090, GE-Proton11-12, Quiver r2774). Both runs ended as planned, with nothing in the kernel's log.

- **Full side by side needs the one-eye window.** On a display 3840 wide Mirage made its picture 1920 wide, as ACMirage.ini says, but took its shape from the window:
  the title was squeezed to half its width in each eye. With `eye_window=1`, switched on at the title, title, menus and world were round, and mouse clicks landed where they should.
  The game kept running with the hook in user32 for almost nine minutes. Setting the key from the start of the game hasn't been tried. The log's "asked for a picture 1920 wide" alone doesn't show the fault.
- **HDR: the game drops it.** Wine reports its display in HDR and DXVK answers `G2084 P2020`, 1499 nits, but `HDREnabled` was 0 in the file and in the game's settings 0.1 s after the
  swapchain; the start script had written 1. The swapchain is SDR, and the Screen page has no HDR entry. So the reason is in the game, not in the display's answer. Which condition it is isn't known.
- **Options for the next start work.** `[game] quality=quality` was written before the game read its file, and DLSS ran from 1280×720 to 1920×1080 in each eye. The game's menu
  still said Native, so the menu is no proof. With `quality=game` the next start had 0 in the file again and DLSS ran 1:1.
- **Live options:** clouds, separation (20 instead of 32.5 brings 10 and 16 px down to 6 and 10) and `target_hz` acted during play and went back.
- **Twelve minutes** at 2 × 1920×1080 with frame generation at 60 Hz: pictures 16.67 ms apart near the end (sd 0.26, at most 17.9). The game's memory went from 4.96 to 5.25 GB while walking
  into new places, the card's from 14.4 to 15.2 GB. Quit to Desktop ended it.
- **The marker's place is 2.5 m from the camera, on the line to its target.** At the door it lands within 1 px of the marker, from two other places within about 3 px (read off scaled pictures).
  So it gives the direction, not the distance: that has to come from the scene's depth. When the target is off screen there is an arrow as well, and it becomes draw 0 and the marker draw 1,
  so the marker can't be known by its draw's number.

*In the stand-in on the RTX 5090, the same day:* `fanous-fg-test` passes in 2D, at half width (generated pictures halfway, the eyes' distance within 0.05 px of the camera's),
with resizes, and at full width in HDR10 (it ran through; its pictures weren't measured). `fanous-settings-test` passes.

## 0.1.0-dev.3 in the game: r38 and r39

*Live, 29 December 2026* (DLL 827716ec9d2a, RTX 5090, GE-Proton11-12). Nothing in the kernel's log in either run.

**r38, 2D at 2560×1440 and 240 Hz, DLSS Quality, eight minutes, normal quit:** every multiplier reached 240 pictures a second.

| | shown/s | rendered/s | between two pictures: sd, worst | a rendered picture waits |
|---|---|---|---|---|
| 2× | 240 | 120 | 0.26 to 0.30, 7.0 ms | 11.4 ms |
| 3× | 240 | 80 | 0.20 to 0.27, 7.4 ms | 15.6 ms |
| 4× | 240 | 60 | 0.24 to 0.28, 8.4 ms | 19.7 ms |
| Automatic (it chose 2×) | 240 | 120 | 0.25 to 0.26, 7.2 ms | 11.5 ms |

- The median distance is 4.18 ms. The wait is counted from the end of the game's own work on a picture until it is shown.
- With `target_hz=0` the target was the display's rate, 240, by itself. NVIDIA's library allows up to 4× in Mirage (6× in the stand-in).
- It started with 4× on and loaded a save that way. Automatic went from 4× over 3× to 2×, to 120 Hz and back. Off and on again worked.
- Place of the generated pictures (`verify=1`): the order was right, but little moved. One check at 3× gave 0.63 of the way instead of 0.67; at 2× and 4× nothing could be measured. The exact places are known from the stand-in only.
- *In the stand-in on the RTX 5090, the same day:* changing the multiplier and Automatic at 240 a second, in 2D and at full width in 3D: 4.17 ms apart (sd at most 0.18). 4× in both eyes a quarter of the step
  apart (−2.17 px of −8.69), the interface still. `fanous-settings-test` passes.

**r39, 3D at 3840×1080, one-eye window on from the start: wrong, ended at the title.** The title filled the left half of each eye; the rest was black. The game had made its picture 1920 wide before its window
covered the display. After that the log has the swapchain at one eye 3840 wide, so 7680 in all, while the game went on drawing 1920.
*Cause* (read from r40's log): the game was told 1920 and still asked DXGI for a picture 3840 wide, the whole window, which holds both eyes. In r36 the window was switched on during play, and the game asked for 1920.
So 3D isn't on the options page of dev.3 (the keys are still in `fanous.ini`).

**Not run in the game:** the shipped settings from a fresh start (generation on, Automatic), DLAA with 4×, a display that isn't gamescope's, HDR.

## 0.1.0-dev.4 in the game: 3D from the start (r40)

*Live, 29 December 2026* (DLL f5e3fa1dfc53, RTX 5090, GE-Proton11-12, nine minutes, normal quit, nothing in the kernel's log). dev.4 is dev.3 with master's newer frame generation code and one change: while the one-eye window is on
and the window covers the display, a picture asked for as wide as the whole window, or with width 0, becomes one eye wide (`one_eye_picture` in `src/ports/fanous_window.cpp`).

3840×1080 at 240 Hz, 1920×1080 per eye, DLSS Quality. Title, save list, world, inventory and system menu are round and whole in both eyes.

| | shown/s | rendered/s | between two pictures: sd, worst | a rendered picture waits |
|---|---|---|---|---|
| 2× at 120 | 120 | 60 | 0.35 to 0.44, 13.7 ms | 21 ms |
| 4× at 240 | 240 | 60 | 0.21 to 0.23, 6.7 ms | 26 ms |
| 4× after quick changes 2, 4, 3, 4 | 240 | 60 | 0.22, 5.3 ms | 26 ms |
| 4× after off and on again | 240 | 60 | 0.29, 7.9 ms | 26 ms |

- The way into the world used mouse clicks in the menu and the save list, with the one-eye window on from the start. Both landed on their entries.
- HDR: as in r39 the game's own list had the display in HDR, and the game switched its setting off.
- *In the stand-in on the RTX 5090, the same DLL:* 3D at full width with changes and Automatic at 240 a second (4.17 to 4.19 ms apart, sd at most 0.11), 4× a quarter of the step apart in both eyes, `fanous-settings-test`. In 2D the same at 240 a second (sd at most 0.12), 3× and 4× a third and a quarter of the step apart, off and on again.
  Half side by side at 3840×2160 with 4×: each eye is rendered and generated at 3840×2160 and then squeezed; places right in both eyes (−2.17 px of −8.69, distance between the eyes within 0.2 px of the camera's), the interface still. Its speed wasn't measured.
- **Not run in the game:** dev.4 in 2D, half side by side with dev.4 (r37 ran it with dev.2 at 1280×720), Automatic in 3D, the map with dev.4, fights, a real 3D display.

## The next starts

**30 December, before dev.4 ships** (two starts, on the coordinator's word): 1. 3D as on a half side by side display, 3840×2160, DLAA and then Quality: rendered rate, Automatic, memory, map, a mouse click in the
menu, at most 15 minutes. 2. 2D from a fresh start with generation on Automatic, at most 6 minutes.

*What follows was written before r38 and r39. Done: Multi Frame Generation in 2D and the HDR log. The 3D part was done with dev.4 (r40).*

**0.1.0-dev.3** is dev.2 with the one-eye window on by default and the HDR log described under "HDR". Its next start checks that window from the beginning, and the script compares
the title's emblem with the 2D picture instead of trusting the size.

*Multi Frame Generation is the next start's main subject,* in two parts because 3D waits for a restart: 2D at 2560×1440 and 240 Hz with 2×, 3×, 4× and Automatic while walking, `verify=1` for the place of
every generated picture, changes during play and a load with 4× on; then 3D at 2 × 1920×1080 with 2× at 120 and 4× at 240 pictures a second. Stand-in on the RTX 5090, 29 December, 2D (*measured*): the
pictures of 3× and 4× lie a third and a quarter of the step apart (−2.90 and −2.17 px of −8.69), the interface stands still, and NVIDIA's library allows up to 6×. At 60 pictures a second 3× is even
(16.7 ms, sd 0.4); **4× is not** (12.5 ms three times, then 29 to 34): the present thread counts a rendered frame as at most 50 ms, and 15 a second take 67. That only matters below 20 rendered pictures a second.
Changing the multiplier, Automatic and 3D in the stand-in were measured afterwards (`fanous-fg-test … count` and `… auto`, judged by `fanous-fg-pace`; results above).

`fanous-window-test` and `fanous-hdr-test` pass on dev.3's DLL (in software, 29 December). `fanous-settings-test` passes too (RTX 5090).

**Fanous has no Reflex** (*static*), and the ACMirage.ini that Mirage wrote in the lab has no key for it. What Fanous does for the delay: its own cap holds the game back after a picture is handed over, before the next one starts.

0.1.0-dev.2 is dev.1 with the fixed search for a descriptor's heap (`bifrost_ranges.h`); options and `fanous.ini` are the same. Tested without a game on
29 December, in software: `bifrost-ranges-test`, `fanous-window-test` and `fanous-hdr-test` pass. `fanous-fg-test` and `fanous-settings-test` on the RTX 5090 as well.
The fix ran in Mirage (r36, r37); it still has to run in Valhalla before it is merged. **Both starts below are done** (above); the plan stays for what they were meant to show.

For the first package, 0.1.0-dev.1: everything in it is off or "Use the game's setting" (all 30 options compared with `fanous.ini`), and Quiver's lint passes.
**One start is enough for the package,** also for an option that waits for a restart, if it is chosen before the start. A second, short one shows what
happens to it when it is changed back, and is for the door's marker. Not on a day that has already used up Mirage's five.

**What the lab can't show: Quiver's Options page itself.** A lab run gets no option values from it (the lab's brief). So first, without a start, install the package
in a profile of its own that Play doesn't use, change options there, and read in `quiver mods 6100 plan` what Quiver would write. Those lines go into the lab's
`fanous.ini`, and changes during play go through `quiver lab set`. The page beside the running game is seen only in the person's own trial.

*First start,* 15 to 18 minutes. `display=3840x1080@60+hdr+fs`, `env.QUIVER_DISPLAY_STEREO=sbs`; ACMirage.ini 1920×1080 and `HDREnabled=1`; `fanous.ini`:
3D on with `output=auto`, frame generation on, `[debug] settings=1`, and `[game] quality=quality` while ACMirage.ini still says Native.

1. In the first minute, read the log and Sight's: the HDR lines, the size of the swapchain, each eye's size. Right is 3840×1080 out and 1920×1080 per eye.
   The log says how wide a picture the game asked for ("the game asked for a picture"). If Mirage follows its window, each eye is 3840 wide in a swapchain of 7680. Then switch on the one-eye
   window without leaving the game: `quiver lab set <instance> 'fanous:[stereo]eye_window=1'`, and the size must become the right one by itself. If it doesn't, one more start with the key set from the beginning.
2. An exact picture: two whole eyes, each 1920 wide, and round things round.
3. Live options, one each way and back: clouds, separation, frame generation's cap.
4. The waiting option: the log must say that one setting was written before the game read them, and the game's menu must show Quality. **The mod has never
   done this in the game:** in r30 to r35 it wrote none, and the values in those runs came from the lab's own edits to ACMirage.ini. Then `quality=game`
   during play: the log must say "at the next start", and nothing else may change.
5. A walk that ends more than ten minutes after the first frame (the longest run so far was nine): frame rate, memory and the kernel's log at the start and the end.
6. A normal quit from the menu.

*Second start,* about 5 minutes, 1280×720 in SDR and 3D at half width, `[debug] icons=1`: the game's menu must show Native again (the stand-in does this
right), then the door's marker from three places. `icons` stays out of the first start: it is lab code, and the long walk should run what the package runs.

**A script runs both starts** (28 December, local, not in the repository; only on the coordinator's word). It judges the first minute from the log's lines and switches the one-eye window on by itself if Mirage follows its window.
It takes the game and its container down by itself at a new Xid, a lost device, a picture that stands still, is blank or missing, somebody playing on any of the three machines, no answer from rayblaster, the game ending itself, or when the time is up
(19 minutes). In the world a standing picture is looked for once the mod's log has been silent for 15 seconds and at each step, while loading or in a menu after 75 seconds (the longest pause while loading was 42).
Tested with made-up events and a dry run, not with the game.

### The one-eye window

`[stereo] eye_window=1` (**the default since 0.1.0-dev.3**; only in `fanous.ini`, not on Quiver's page, because full side by side is wrong without it) is what Pharos does for a side-by-side stream, plus the mouse (`src/ports/fanous_window.cpp`). While full side by side
is on and the game's window covers its monitor, the game itself reads half the window's width, WM_SIZE says half, mouse positions are halved, and changes of the display's mode are answered without making
them. DXVK, Wine and the mod keep the real window, and the monitor's own size is left alone: Pharos found that faking it squeezes the picture. It hooks Wine's user32, not the game, and only once the
key is 1. Changed while the game runs, the window is told its size again.

Checked offline (`tools/lab/fanous-window-test`, 28 December, in software) with a program that makes its picture as large as its window, on a display 1280 wide: without it the swapchain is 2560 wide, with
it 1280 and each eye 640; switched twice each way while it runs, and set from the start. In 2D the key does nothing. **In Mirage it works when switched on during play (r36) and, since dev.4, from the start (r40; not with dev.3, r39).** The test has cases for that since: the window grows to the display's size, and the program asks for the whole window's width or for 0. They fail without dev.4's change (the one with 0 was run) and pass with it.
The stand-in's picture wasn't looked at, only its sizes.

## Options

`dist/options/fanous.toml` describes them, with the names and texts that all ports share. **None has been changed on Quiver's own page
yet;** the lab wrote the keys that work live, 3D and frame generation into `fanous.ini`. "Next start" means that the mod writes `ACMirage.ini` before the game reads it. "Use the game's setting" is
the default everywhere and puts back what the player had; the mod keeps that in `fanous-game.ini`.

| Options | Takes effect | What is known |
|---|---|---|
| Stereo 3D: eye separation, screen distance, swap eyes, eyes shown | live | live, r7 to r29, from `fanous.ini` |
| Stereo 3D: mode, side-by-side format | next start | live, r7 to r29 |
| Frame Generation: on | next start | live, r30 to r34 |
| its multiplier, cap, target, key, steady HUD | live | 2×, the cap and off and on again: live, r30 to r34. 4×, target and key: stand-in only |
| Upscaler | next start | not yet written by the mod in the game, as all that wait for the next start. DLSS and TAA are 1 and 0 (live); XeSS and FSR as 2 and 3 follow the menu's order, unverified |
| Quality mode | next start | Native and Quality are 0 and 1 (live, r12, r26, r31). Value 4, which should be Ultra Performance by the menu's order, gave half size where a third was expected (r35, 640×360 to 1280×720): either the order is another one or the game goes no lower. So the three lower levels aren't offered |
| Sharpening | next start | the menu shows 60 % for 0.6 (live, r1) |
| World Details (`graphics.environment`), Clutter, Shadows, Environment and Character Textures | next start, the game's own rule | see below |
| Clouds, Water, Reflections, Depth of Field, Motion Blur | live, through the game's own menu code | live, r33: the game's menu shows each new level, and "Use the game's setting" brings the old one back |
| VSync, Window Mode | next start | 0 is off, 2 is Borderless (live, r1); Windowed as 1 and Fullscreen as 3 are read from the code, unverified. In the game's menu all three work, in 2D with frame generation on (r30, r33, r34) |

**The game holds 23 quality settings in a table** (*static*, ACMirage.exe 1.1.1): name, number of levels, and whether a new level
waits for a restart. Its own setter limits a value to the number of levels. The code around it is Valhalla's, so Bifrost's way works
here too: set the live record, then ask for the menu's Apply. `src/ports/fanous_records.h` compares the code before use, and
`fanous_settings.cpp` compares the table's names, levels and restarts; if anything differs, all changes wait for the next start.
`tools/lab/fanous-settings-test` checks the first part on the executable and the ini handling in the stand-in.

| Levels | Settings in the game's menu, and the level it showed in r1 | Not in its menu, only in `fanous.ini` |
|---|---|---|
| 5 | World Details 4 = Ultra High, Shadows 4 = Ultra High, Environment Textures 4 = Ultra High | Character (restart) |
| 4 | Clutter Density 3 = Very High, Volumetric Clouds 3 = Ultra High | Rain, SSAO, Tessellation, AdaptiveQuality (in the menu, but only 0 = Off is known) |
| 3 | Water 2 = High, Character Textures 2 = High, Depth of Field 2 = High | Antialiasing, Fog, TextureFiltering |
| 2 | Screen Space Reflections 1 = On, Motion Blur 1 = On | Bloom, Terrain |

`CrowdDensity`, `Culling` and `Lighting` have a single level: changing them does nothing.

*Live, r33:* the names of the live settings' levels, read in the game's menu after the mod had set them:

| | 0 | 1 | 2 | 3 |
|---|---|---|---|---|
| Volumetric Clouds | Medium | High | Very High | Ultra High |
| Water | Low | Medium | High | |
| Screen Space Reflections | Off | On | | |
| Depth of Field | Off | Low | High | |
| Motion Blur | Off | On | | |

The names of the settings that wait for a restart are the usual Low, Medium, High; only the level in use was read (r1).

**Leave `ssao=0` alone.** Set during play, it takes away all light that isn't direct: 91 % of the picture was black (r33). `game` brought it
back. What it does from the start wasn't tried. `fog=0` and `bloom=0` did no visible harm. None of the three is offered as an option.

With `[debug] settings=1` the log also prints the saved record, which shows where VSync, the upscaler, HDR, the frame limit and the
field of view are kept: the next step to changing those live.

Missing against the other ports: Reflex, a frame rate cap, camera distance, field of view (`FOVScale` in the ini), HDR, texture bias, and
DLSS's model.

## Markers at their target's depth: the plan

**The experiment ran in r35: the marker can be moved by itself, but its record doesn't say where its target is.** So the shift works
and the depth is still missing. The plan was made from one recorded frame (r18), the game's shader bank and the executable.

*Live, r35* (3D at half width, at the door from r7, one picture for each of 18 draws):

- Draw 0 is the marker's icon and draw 1 the dot under it. Each moves alone: 20 px in the right eye, 10 in the half-width picture.
  They are the only draws with the scene's camera; the rest of the interface has a flat one. Draws 6 to 9 are the quest texts and
  the button beside them.
- Unmoved, the marker sits 4.9 px towards the viewer and the door 3.7 px away from them, at 640 px per eye. So it has to move by about 8.6 px here.
- **The object's bounds are empty.** All 4,220 records of indirect draws have the centre 0, 0, 0 and the same radius of −131,008. They were
  the same when recorded and when submitted, so it isn't a matter of timing.

![The marker, left and right eye: with draw 0 moved, then unmoved, r35](img/fanous-door-marker-r35.jpg)

**Where the marker's place is** (*static*, from `VS_WaterZPrePass` in the bank, a vertex shader with the same bindings): the record's first row holds two row
numbers. `.w` leads to the bounds, which are empty here (the radius is the half-float 0xffff, "none"). **`.y` leads to the object's world matrix**, three rows
with its place in `.w`. The experiment read only the first. `[debug] icons=1` now logs this place too, and where it lands on screen; not run yet, neither in
the game nor in the stand-in, whose icons have such a matrix now.

The marker is drawn at the character's depth, so this place is probably on the line to the door but too near, and gives the place on
screen, not yet the depth. The rest, in this order:

1. Done (r37): the place lands on the marker, always 2.5 m from the camera. So it needs the scene's depth, and the design below replaces steps 3 and 4.
3. Read the scene's depth at that point of the screen, from the copy that frame generation already makes of DLSS's depth for each eye: one point per
   marker in a small compute pass, read on the CPU two frames later. This also puts an icon seen through a wall at the wall, as in Valhalla. Without frame generation
   the copy has to be made for this alone.
4. Shift the viewport for draws with the scene's camera, in each eye by half the difference, and let it glide so that a passing branch doesn't make it jump.

Step 3 needs a card to try, first in the stand-in. The game's icon controllers (below) stay out of it, because of the protected code near them.

### Design: the marker at its target's depth

*Not built.* Numbers from r35 and r37, one door, one card. By the picture the door is about 8.4 m away (3.7 px away from the viewer where the marker at 2.37 m is 4.9 px towards them).

1. **Which draws.** Interface draws that use the scene's camera block (its address is known when the draw is recorded). Not by number: an off-screen arrow takes number 0 and the marker becomes 1.
2. **Where to look.** The marker's place from its object record, as `[debug] icons=1` reads it, projected with the scene's camera. It is only known when the lists are submitted, after DLSS's call was
   recorded, so each frame looks where the last frame's markers were.
3. **How to read the depth.** The depth that Mirage gives DLSS was logged as `R32_FLOAT` (format 41). Such a texture can be copied in part: 5×5 texels per marker into a readback
   buffer at the DLSS call, with a barrier to COPY_SOURCE and back, and the nearest of them counts. No shader, no descriptor, and it doesn't need frame generation. Read two or three frames later.
4. **What to keep.** Not the depth but the target's place in the world: camera + ray × depth. A marker belongs to the kept target that it covers on screen, within a few pixels. So the
   late reading stays right while the camera moves, and the distance for the shift comes from the present camera.
5. **The shift.** As in the experiment, by the viewport, for that draw only: in each eye half the difference between the disparity at the target's distance and at the marker's own (2.5 m from the camera).
   The first reading is taken at once, later changes glide over about 0.2 s, so that somebody walking past doesn't make the marker jump.
6. **When not to shift.** No reading yet; sky; a place at the edge of the screen. There the marker is an arrow's companion, its target isn't on screen, and the depth behind it means nothing (Origins had that fault).
   Seen only at the right edge, at 0.94 of the width, so the margin has to be found. Marker and arrow then stay together as the game draws them.
7. **Groups.** The marker and the white dot had places 6 cm apart at the door. Places within 10 cm share one target, else they come apart in depth.

A marker seen through a wall lands on the wall, as in Valhalla. The switch is the shared `stereo.markers`, off until it was seen in the game.

*To test first in the stand-in* (its icons have such records): boards at 6, 9 and 14 m with a marker each, right disparity within 0.5 px, standing and turning; a marker at the edge doesn't move; a board passing in front
moves it smoothly; no message from the validation layer about the barriers. *Then one start in Mirage:* the door from three places, a person walking past, one far target. *Not known:* enemies' markers and
objectives far away, whether every marker uses the scene's camera, and the depth's state at the DLSS call.

**Correction:** this file said that Mirage draws many icons with one indirect draw, so that no draw could be told apart. That was a
misreading of the same frame. The interface has 15 indirect draws there, and the compute pass that writes their arguments
(`FillBatchInstanceBufferClusteredIndexedNoCulling`) always writes an instance count of 1. So each is one object, and depth can be
set per draw. Whether the door's marker was on screen in that frame isn't known, nor whether one object can hold several icons.

What the frame shows (*static*):

- Two of the 15 draws use the scene's camera block, 13 the interface's own. Three more draws are direct, with vertex buffers of their own.
- Every object has a record in the game's large instance buffer (`t0/space2`). Its place is the pass's `b0/space2` [19].y + 2 × the
  object's number. The first row's .w leads to the object's bounds: centre, radius, half size. The culling pass compares that centre
  with the camera's position, so it is in the space of that camera. If the marker's centre is in the world, that is its target.
- That buffer, the constants and the lists of batches are all in upload memory: the mod can read them on the CPU, without a readback.
- The interface's vertex shaders aren't in the bank, and their outputs are unknown.

**How to move one icon: shift the viewport for its draw,** in each eye by half the disparity of the target's distance, and set it
back afterwards. An icon has a single depth, so a sideways shift is all it needs. This needs no shader, descriptor or copy of
the instance buffer. Bifrost's way in Valhalla, a geometry shader, would need the outputs of each vertex shader, and Mirage's
shaders are DXIL while Bifrost compiles DXBC. Giving the right eye its own instance records would mean a second buffer of 407 MB,
because records are found by their row in it.

What can go wrong:

- The game may fill the instance buffer after it has recorded the draw. Then the mod would use the last frame's distance for that object.
- Valhalla's shader also reads the scene's depth, so that an icon shown through a wall sits at the wall. A viewport can't do that.
  The first version would put such an icon behind the wall, which is uncomfortable to look at; it needs an answer before shipping.
- An icon near the screen's edge is cut a few pixels earlier in one eye.

**The cheapest experiment: one start of the game, 3D, at the door from r7.** Its two switches are
built (`src/ports/fanous_lab.cpp`), only in the lab. `icons` is read at the start of the game, the other two live:

1. `[debug] icons=1` logs each interface draw once a second: its shaders, camera block, the object's bounds, and whether the
   record was the same when the draw was recorded and when it was submitted. Where the centre lands is given through both cameras.
   This needs 3D or frame generation: in plain 2D the compute pass isn't followed.
2. `[debug] icon_draw=N` shifts draw N by `icon_shift` px (20) in the right eye. Step through the draws with a picture each: the one that moves
   the marker is the marker's.
3. From three places, compare the marker's place on screen with its centre through the scene camera.

| Result | Then |
|---|---|
| The marker moves alone, and its centre lands on it within 2 px from all three places | build it as above |
| It moves alone, but the centre isn't in the world | take the position from the game's icon controllers, below |
| Other icons move with it | one object holds several: back to a shader |
| No draw moves it | it is one of the direct draws, or in another list |

**Second source for positions** (*static*): Bifrost takes marker positions from Valhalla's icon controllers, four tables of functions
with the position in slot 28. Mirage has six tables of the same shape, 0x118 apart from 0x4954890, and the functions next to that slot
match Valhalla's in order. Two of the six position functions are ordinary code (0x202da20 and 0x202db80, the first an entity's place).
The other four jump into the protected part of the executable. Those weren't followed. Bifrost only swaps the pointer in the table, but
whether the protection watches these tables isn't known, so this comes second and starts with the two ordinary ones.

*Measured in the stand-in* (28 December 2026, `QUIVER_LAB=1 tools/lab/fanous-fg-test NAME 400 4 icons debug.icons=1 …`, three icons drawn
as in the r18 frame): the log gives each icon's right centre, size and distance. With `icon_draw=1` only that icon moves, by 20.0 px in
the right eye, and with `icon_shift=-40` by -40.0 px; the left eye and the other two stay. The same with frame generation on.

The same switch logs two more things. *Live, r32 and r35:* the interface is drawn at the display's size for each eye, also when DLSS renders at
half of it. **The game's samplers have no texture bias** (`MipLODBias` 0) at Native and at half size (640×360 to 1280×720), while NVIDIA advises
−1 or less there. So textures are probably softer than they need to be below Native, unless the shaders add a bias; that wasn't checked.

## HDR

**Frame generation and 3D in HDR10 are built and checked in the stand-in program. Mirage itself stayed in SDR on a lab display in HDR (r34, r36):
it finds its display not in HDR and switches its own setting off. Why it finds that isn't known.**

*Live, r34* (1920×1080@60, `display.hdr=on`, `HDREnabled=1` in ACMirage.ini, 2D with frame generation):

- The display was offered: gamescope reported HDR output on and HDR formats exposed to the game, and Proton got
  `PROTON_ENABLE_HDR=1`, which GE-Proton turns into `DXVK_HDR=1` (read in its script). Unity makes an HDR swapchain in the same lab.
- The game made an `R8G8B8A8_UNORM` swapchain in sRGB, and its Screen page, scrolled to the end, has no HDR entry. This file used to say that the
  menu lists HDR (r1); on this page it doesn't.
- Fanous neither answers nor changes the game's question about the display, `IDXGIOutput6::GetDesc1` (static). Whether the game got the wrong
  answer, or dropped `HDREnabled` when it read the file, wasn't logged.

**What Mirage checks** (*static*, 29 December, ACMirage.exe 1.1.1, ordinary code only):

1. It reads `HDREnabled` from ACMirage.ini into its settings (0x387a6b9), without a condition of its own.
2. It keeps a list of displays with an HDR byte each (made at 0x3c169b0). Bit 0: `IDXGIOutput6::GetDesc1` said G2084 P2020 **when the list was made**. Bit 1: NVAPI
   (`NvAPI_DISP_GetDisplayIdByDisplayName`, `NvAPI_Disp_GetHdrCapabilities`) says that the display takes HDR10. Bit 2: AMD's FreeSync 2.
3. When it makes the swapchain (0x3c19de0) it looks up its display in that list (0x3c14660). Borderless and windowed need bit 0. Exclusive fullscreen takes any of the three. If the
   answer is no, it sets `HDREnabled` and `Freesync2Enabled` to 0 and saves the file.

That fits r36, where the file was written 6 ms after the swapchain's size was logged, with 0. The mod's own question 0.1 s later got the right answer. So either the list was made while the
answer was still another one, or the game looked at another display. Windows' HDR switch and `QueryDisplayConfig` play no part in this check. **Not known: which of the two it is.**

**With `[debug] settings=1` dev.3 logs it,** without a hook: a thread reads the game's list and the file every 5 ms from the start of the game, says when either changes, and asks DXGI itself at the moment
the list appears. The start script reads the file right after writing it and right before the launch.

| dev.3's log says | Then |
|---|---|
| the list has flags 0 and DXGI said something else than G2084 P2020 at that moment | too early: Proton or gamescope has the answer later. See what the game does when the list is made again |
| the list has flags 0 although DXGI said G2084 P2020 at that moment | the game asks something else than the code above: read how it walks through the outputs |
| the display's flags are 2 | exclusive fullscreen (`WindowMode=3`) would do |
| the flags have bit 0 and `HDREnabled` still goes to 0 | the check looks at another display, or something else switches it off |

**r39 showed the last row** (*live*): 1.2 s after the start the game's list had its display with flags 3, so HDR on, and about 10 s after the start `HDREnabled` was 0 in the file. The swapchain was `R8G8B8A8`
in sRGB. So the list isn't made too early. Which of the two in that row it is, isn't known.

*The log lines before dev.3:* with `[debug] settings=1`, `HDREnabled` in the file and in the game's settings, `DXVK_HDR`, whether Wine
says that its display is in HDR, and DXVK's answer to `GetDesc1`; again whenever `HDREnabled` changes (`src/ports/fanous_hdr.cpp`). The answer to
`CheckColorSpaceSupport` isn't logged: that would need the game's swapchain, in code shared with Bifrost.

*Static:* GE-Proton's DXVK gives the answer that Mirage wants only if two things agree: `DXVK_HDR` isn't off, and Wine reports the display as
being in HDR (GE-Proton's patch `dxgi-respect-output-hdr-state`; DXVK itself goes by `DXVK_HDR` alone). *Tested without the game*, in software
(`tools/lab/fanous-hdr-test`): in a headless gamescope with HDR forced on, GE-Proton11-12's Wine and DXVK answer `G2084 P2020`, 1499 nits; without HDR,
sRGB. With another Wine the same DXVK answered sRGB although `DXVK_HDR` was 1. So a display like the lab's can give the right answer, which makes
the game or its settings the likelier reason; r34 itself logged neither.

| The next start says | Then |
|---|---|
| the display isn't in HDR, or the answer isn't `G2084 P2020` | the lab or Proton: nothing to do in Fanous |
| the answer is right, `HDREnabled` is 1 in the file and 0 in the game's settings | the game drops it when it reads the file: look for the condition there |
| the answer is right and both are 1, but the swapchain is sRGB | the game decides against it later: its swapchain code is next |

The plan came first; its second table says what each part needed. What Mirage does by itself (*static*: the interface and upscaler shaders
in `ShaderDataDX12.bin`, and the swapchain code of ACMirage.exe 1.1.1):

- **HDR10, not scRGB.** With `HDREnabled` the swapchain is `R10G10B10A2_UNORM` with the colour space `RGB_FULL_G2084_NONE_P2020`; in
  SDR it is `R8G8B8A8_UNORM`. The FP16 scRGB form exists, but its switch is set only for one of the game's own frame generators.
- **It is offered only if the display is in HDR.** The game asks `IDXGIOutput6::GetDesc1` and wants `G2084 P2020` there. If
  `SetColorSpace1` isn't supported or fails, it turns HDR off again.
- **The finished scene is already PQ when the interface pass reads it.** That pass decodes it to nits, rolls off what is above 90 % of
  the maximum luminance (its constant `b0,space4` .w), encodes it again, and puts the interface on top through a 3D table from sRGB
  to PQ. So the interface's brightness is the game's own choice, and there is no gamma or contrast step as in SDR.
- The pass is a different shader in HDR (`CompositeTextureInvSrcAlphaHDR`), another one on the calibration page (`…HDRCalib`).
- In SDR the pass ends with contrast and gamma from the same two constants as Valhalla's.

What that means for Fanous:

| Part | In HDR before | What it needs | Checked by |
|---|---|---|---|
| Finding the interface pass | looks for the SDR shader's name only, so no 3D pair would count as finished | accept the pass's other forms | stand-in |
| Putting the eyes side by side | copies values as they are, right for PQ; half width mixes neighbours in PQ, as games' own scalers do | the mod's pointer ring is 1.0, which is 10,000 nits: draw it at 200 | stand-in; the pointer in Valhalla |
| Knowing that it is HDR | the format alone, which also fits 10-bit SDR | follow `SetColorSpace1` on the swapchain | stand-in |
| DLSS frame generation | told that the picture is SDR in 2D, refused in 3D | say HDR for PQ in `R10G10B10A2`, which is NVIDIA's required form, so nothing has to be converted | stand-in |
| Picture without the interface | SDR's contrast and gamma | the same roll-off as the interface pass, else highlights differ between the two pictures | stand-in |
| scRGB | would be passed on as SDR | say why it is off. Mirage reaches it only with its own generator on | reading |
| FSR frame generation | takes 10-bit as SDR | off in HDR | reading |
| The options | `HDREnabled` isn't offered | an option for the next start, once the game has shown that it takes it. Its place in the live record is known (+0x14a) | the game |

All rows but the last are done. *Measured in the stand-in* (28 December 2026, `fanous-fg-test … hdr`, an HDR10 swapchain in a headless
gamescope with HDR forced on, pictures read back in PQ):

- 2×, in 2D and in 3D at half and full width: the boards are halfway in the generated pictures (−4.34 px per picture for −8.69
  rendered), the distance between the eyes is the rendered one (−4.73 px; by the camera −4.71), no interface pixel moves, and
  generated and rendered pictures are equally bright, highlights that the roll-off touches too (0.5 of 255 at most).
- Switching between SDR and HDR10 every 90 frames, in 2D and 3D: a new generator each time, nothing lost or hung.
- Generating takes as long as in SDR: 3.1 ms for both eyes at 1280×720 each.
- SDR in 3D gives the same numbers as before the change.
- *Not shown:* that the roll-off in the copy without the interface matters. With a wrong maximum luminance for the copy alone
  (`hdrwrong`) the pictures stayed the same, so this check can't tell whether the copy is right.
- Some runs first showed pictures out of order. The test program had read them before the graphics card was done; it now waits for
  every queue, and twelve runs in a row were in order (nine in HDR, three in SDR, 3D).

Only the game can show: that it starts in HDR under Proton at all (Quiver's lab has HDR displays through its own compositor), that DLSS
runs before the roll-off as in SDR, and how it looks. The lab run, in this order: HDR in 2D without frame generation, the log's
swapchain format and interface pass; 3D; frame generation in 2D, then in 3D, each with an exact HDR capture; switching HDR in the menu
while playing.

## What the game ships

*Main menu, r1:* TAA, DLSS, XeSS and FSR 3 with five quality levels; frame generation with only AMD FSR 3 and
Disabled in the list; field of view; a frame limit. *Static:* DLSS 310.1.0, DLSS frame generation 310.2.1, XeSS 2.0.1,
FidelityFX, and Tobii's game library, which wasn't loaded at the menu (r1). DLSS frame
generation isn't in the list although NGX tells the game that it is available (live, r8: 1, "Success"), and Streamline's
files, which the game ships, weren't loaded at the start, the title or in the world (r8). So the game leaves it out itself.

## Lab

`net=quiver-only` before the first launch: Mirage has its own cloud saves. With it, Continue and Load Game are
greyed out until the instance has its own save (r3). Fixture `mirage-harbiyah-day`: the Valley of Memory start,
in Harbiyah by day (saved in r3, loaded in r4). To get in: Space at "Press any key", Space at "Online Service Error", wait for the
add-on check, then Load Game. *Live, r32:* without the 46 videos that `dist/ports/mirage-skip-intros` removes, the game starts as usual.

```sh
scripts/package-port mirage "/path/to/Assassin's Creed Mirage"
quiver lab edit mirage dll.d3d12=n,b env.VKD3D_CONFIG=descriptor_heap
quiver lab fixture install mirage mirage-harbiyah-day
quiver lab launch mirage --mod build/ports/fanous/mod --wait frame
```
