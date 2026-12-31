# The head window

With head tracking, the display is a window: the picture is drawn from where the viewer's head is, through the
display's frame. Head movement changes the view only. The game's own camera, aim, stealth and enemies never see it.

Everything below names how it was established: *test* (offline), *static* (read from the executable or a shader),
*live* (seen or read in the lab) or *measured*. Live results are from Origins 1.62 on rayblaster (RTX 5090),
1920x1080 window, 1280x720 render, stereo side by side unless a line says 2D.

## Settings (`[head]`)

- `mode`: `off`, `miniature`, `life-size`.
  - **Miniature** keeps the game's framing: the glass is the whole view, `glass` metres in front of the camera
    (4 by default). The scene looks like a model behind the display. Head movement is scaled up with it: 150 mm
    sideways moves the camera 1.45 m, 60 mm up moves it 0.59 m (*live*).
  - **Life-size** draws one metre of the game as one metre behind the display. The picture shows as much as a
    real window that size would (67.6 % of the game's view at 600 mm), and 150 mm moves the camera 0.146 m (*live*).
- `viewer`: `fixed` (the position in `at`), `eyes` (HypXRland's eye page, `src/xr/eye_page.h`) or `openxr`
  ([OPENXR.md](OPENXR.md)). `eyes` without a running `hypxr-eyes` is a fixed viewer in front of the display, and the
  picture eases to the real one when the page appears (*test*: the page's reader under Proton). The options show which
  ("Window view follows").
- `motion`, `reach`, `depth`: the share of the movement used, its limit, and the share of the eye distance used.
- `aim`: `hold` (default) lets the movement sideways and up fade out over 0.3 s while a bow is drawn or Senu searches, and back in
  afterwards; `move` doesn't. Below, "While aiming".
- `centre`, `recentre` (`viewer=eyes`): where the viewer sits. Below, "The viewer's place".

## How it works

`src/head/window.h` has the geometry (*test*: `tools/interop-test/head_window_test.cpp`). `src/head/camera.cpp`
gives the renderer a copy of the camera from the job that builds the frame (0xa60390) to the frame graph's last job
(0xa6cb40), with a moved position and an off-centre frustum. The game's camera object is never written (*live*: the
`touched` counter of the `head` lab verb stayed 0 in every check).

The engine handles an off-centre frustum itself in the camera's matrices and planes, reflections, the sun's flare
and the cloud composite (*live*, constants compared). Where it assumes a symmetric one, `src/stereo/camera.cpp`
corrects its constants, in the per-eye copies stereo makes anyway:

| Constant | Uncorrected, leaning | Fix |
|---|---|---|
| Light tiles' rays | Blocky shadow and light edges | The window's middle and each eye's offset |
| `SSToWS`, `LastSSToWS` (fog, shadow history) | Shifted fog and shadows | Third column takes the window's middle |
| `SSToLastFrameSS` (cloud and fog history) | Clouds repeated across the sky in bands, wrong haze | The same |

The last one was read live: the third column was 0.4898 with a still camera, where the projection's off-centre
term is 0.48982 and the right value is 0. With the fix the sky is whole at 150 mm either way and at 60 mm up,
420 mm away, in both modes, and the haze on the mountains matches the window switched off (*live*).

The `cull` group of `[stereo] effects` fixes holes beside near edges, which stereo had without the window too (*live*, A/B).

**Icons, labels and the crosshair** are placed by the game in its own view. The marker shader moves each one to
where the drawn picture shows the same point; the crosshair follows the game's own line of sight to the surface it
hits ([STEREO.md](STEREO.md)).

**Zoom:** life-size narrows its window by the game's lens over the normal one (45° vertical), so aiming still zooms.

**While aiming** (`aim=hold`; built on 30 December 2026, *test* and *live*, below). A player with eye tracking found the
bow's reticle and Senu's rings hard to find: they sat 10 to 25 cm beside the display's middle, and the reticle follows the game's line of
sight, which such a head sees far from the middle. Without movement sideways and up the middle of the picture is that line at every
depth (`head_window_test.cpp`), so the reticle, what lies under it and the blur around it are in the middle. The distance from the
display still counts: letting go of it would zoom the picture each time. The signs, looked for once a Present:

- *A bow is drawn:* the spread bars beside its dot, a 32x16 texture. In the recorded draw lists of six runs they appear only at the middle and
  only then; the dot's own 32x32 texture also makes key plates. The Predator Bow: the view through its sight that `stereo.aim_eye` uses.
- *Senu searches:* the game's camera is more than 18 m from the player, and its lens is narrower than 0.8 of the normal one. In a player's log
  the lens was 0.65 of its usual width during the search and unchanged in free flight (*live*, one session), so free flight keeps the
  movement. A cutscene with a narrow lens far from the player would hold still, too.

**The viewer's place** (`viewer=eyes`; built on 30 December 2026, *test* only: the lab has no eye tracker). Without it the game's own framing is seen from in front of the
display's middle at `distance`; who sits elsewhere sees everything shifted for good. `[openxr] recenter_key` (F8) or `recentre=here` ("Middle of the
window view" in Sight) takes the mean place of the eyes over half a second in which they are tracked throughout (`SeatFinder`, `eye_page_test.cpp`),
gives up after five seconds, says so in `pharos.log` and saves the place as `centre`. `recentre=middle` goes back. Seen from a place beside
the middle the picture is then no longer exactly the one a real window would show.

**Depth of field** (built on 30 December 2026, *test* and *live*, below). The window draws from another place than the game's camera: a viewer 750 to 800 mm away
with `distance=600` moves it 0.9 to 1.25 m back, and faces in a cutscene's close-ups were out of focus while wide shots were sharp (a player's
pictures). The engine's blur radius is `|a/z + b|` pixels, so it is sharp at `-a/b` metres (*static*, all eight shaders of Origins). `src/stereo/eye_blur.h` adds the camera's
movement along its line of sight to that distance and keeps `b`, the blur at infinity. With the game's shaders a spot of light on a face at 1.5 m
is 4.6 pixels wide in the game, 8.7 drawn from 1.02 m farther back and 4.6 with the cure; the background stays 18.8 (`tools/lab/eye-blur-test`). It is
applied where stereo makes its copies for each eye, so not in 2D.

**The map** is drawn without the window (`"skipped":"the map"`).

**The eye page:** when tracking is lost, the last position is held until it returns. If the writer stops, is killed
or writes an unknown version, the view eases back to the middle after about three seconds.

**A steady eye distance** (`EyeDistance`, `viewer=eyes` only). A camera tracker's distance between the eyes
wandered by several mm and fell to 20 to 30 mm for many seconds while still marked as tracked, which changed the
stereo depth. When it fell or came back within 50 ms, the pair closed in on the point midway between the eyes
and that point stayed: no eye was the better one to keep (*measured*, from one recording of the page with no
true positions to compare; why the distance falls is unknown). So the midway point is used exactly as it comes,
with no lag, and only the distance is replaced: it starts at `ipd` and follows the plausible readings (54 to 74
mm) by at most 0.1 mm a second. The window uses only that point and the distance, so the noisy direction from
eye to eye needs no smoothing (*static*). On the recording a Python copy of the filter kept the distance within
3 mm, where the page's ran from 20 to over 100 mm, and moved the midway point by less than 0.001 mm. A tracked
pair closer than 20 mm counts too, down to 1 mm, where the two are one placeholder position. A made-up tracker
with the same faults passes `eye_page_test.cpp` (*test*). In the game a pair 25 mm apart left the 3D picture as
it was, where v38 lost over half its depth, and a pair 5 mm apart left the view in place, where v38 took the
viewer for gone and went back to the middle after three seconds (*live*, table below). `viewer=openxr` keeps the
runtime's distance: a headset's is exact, and a panel's eyes go back to the runtime with the picture.

**v46 in the game** (*live*, 30 December 2026, RTX 5090, 3840x2160 half side by side, a copy of a player's save in Alexandria, a fixed viewer up to 130 mm to
the side, 45 to 60 mm up, at 770 mm, `distance=600`; pictures of both eyes, no real display):

- The HUD is at the same place in both eyes, within 0.1 pixel, with the window view and without. A marker's distance stays beside it.
- The bow's reticle and Senu's ring are in the middle while aiming, and the log says when aiming is over. Senu's thick ring for a target found wasn't seen.
- Faces in one tavern cutscene are sharp. The map shows the same picture as without the window view. Photo mode works, marks in place.
- Frame rate at one place indoors: 91.8 and 89.6 fps with the window view, 91.1 without (24 s each).

## Checked live

Commits: A is before the OpenXR merge (`c84573b`), B after it (`0b2eebb` to `a8a8976`),
C is v38 against the steady eye distance (`f40430f`), 1920x1080 side by side.

| Check | On | Result |
|---|---|---|
| World icon on its light beam, tour, 10 views | A | Passed |
| Loot markers, Senu's reticle, compass, HUD | A | Passed. No enemy markers appeared, so those are unchecked |
| Fire arrows: crosshair on one spot and arrow at it, head centred, ±150 mm, up and near | A, B | Passed, story bow. Predator Bow not run |
| Life-size at full draw (lens .41 to .344) shows .6756 of the game's view | A, B | Passed |
| Photo mode, 2D, head off against centred miniature | B | 0.38 % mean difference; two shots with it off differ by 0.31 % |
| Map, pause menu, photo mode, Senu | A, B | Passed, `late` and `touched` 0 |
| Tour fast travel; story death and respawn | A | Passed |
| Start-up, menus and loading a story save, leaning 150 mm throughout | B | Passed, `late` and `touched` 0 |
| `viewer=eyes` from a scripted page | B | Same offsets and window as `fixed` at three positions |
| Tracking lost, writer stopped or killed, page missing, unknown version | B | As described above |
| `viewer=eyes`, a scripted pair 25 mm apart, v38 / with `EyeDistance` | C | Drawn for 25 / 64 mm. Distant rocks: 107 to 39 / 99 to 99 pixels between the eyes |
| The same, 5 mm apart for 7 s | C | View back to the middle after 3 s / unmoved. Tracking lost for 5 s: held in both |
| The same, head swaying 90 mm twice a second | C | Follows alike in both; the polling can't show differences under some 10 ms |
| Frame rate, off / centred / leaning 150 mm (miniature) | B | 90 to 93 / 88 to 91 / 92 to 93 fps |
| Frame rate, `fixed` / `eyes` | B | 89.8 to 91.0 / 90.2 to 90.4 fps |

## The hang of 2026-12-28

On the first evening with the window on the Odyssey 3D G9 (RTX 5090, driver 620.85.02, half side by side, 165 fps with VSync, `viewer=eyes`),
the GPU stopped with Xid 109 as Options was opened from the main menu, 11 s after that appeared (*live*, once). The
likely cause is a fault of ours that is now fixed, the first one below; that isn't proven.

**It happens in the lab too** (*live*, `hang-runs A` on the same card and driver, build 587f3a73, 1920x1080 at 165 fps, later that night):
the first launch did 10 rounds without it, the second hung with Xid 109 on its first click on Options. Both hangs known in Origins came with
the first Options of a launch. The second launch began with the first one's shaders in the driver's cache. By the timestamps, read after the stall of 4.9 s, the GPU had passed call 512 of the game's
own drawing in frame 14949 and not call 576: before that frame's upscaler and before the right eye, while the menu was changing
to Options. The renderer had gone on for two more frames and waited in Present. Timestamps say how far the GPU got, not which call or
program is at fault. Calls 512 to 576 are about the last 64 before the upscaler; matched by order with an older capture of the
main menu (*static*, approximate: no capture of the change to Options exists), they hold roughly the second half of the
frame: cloud rays, the shadow cascades and their culling, indoor light, deferred lighting, sky and transparency. The window, the display and the swapchain were all 1920x1080, so a mismatch of sizes isn't needed. The
eye tracker's program was on the GPU here as well. A0, H, P, V and L haven't run.

**With the fix it ran clean** (*live*, `hang-runs A` with build 4a817716 the next morning, same card, driver, DXVK build and size):
eight launches with three rounds each, no Xid. In six of the eight the log names the old fault: at the first change from the main menu
to Options the context's own copy for the light tiles (`ab47b9209d4c0b68`, `2a06afd367972f4a`) was another shader's block, and
the old way would have given them loops of 131 thousand to 151 million turns. That is the moment of last night's hang. The descriptor heaps were on in all
eight, so they alone don't bring the hang at this rate. What this leaves open: the old build wasn't run again that morning, and the setup had
changed (a fresh boot, Quiver r2726 with a new preload); the old build itself hung in only one of two launches; and only the menus were run that time, not the world.

In the world (*live*, `tools/lab/world-look`, build bc8f8d0c, the same day, 3840x2160, 18 minutes) it ran clean too. There the fault came with Options in the *pause* menu:
in the first two openings, for at least 19 frames in a row at the second (the log then stops naming them), the old way would have read another shader's block, with a count of about -1,004 million (a float's bits;
what the shaders do with a negative one wasn't looked up). So the old build could meet it at any opening of Options, not only from the main menu.

- **A fault of ours that can do this: the light tiles' constants could be another shader's** (*static*; *test* `written_test.cpp`
  for the choice itself; *live* that it was wrong in six of eight launches, above; no hang has been tied to it directly). For the window's corrections `camera.cpp` copies the whole constant buffer of the light shaders,
  loop counts included. It took what the same context had last written into that buffer, even if another context had
  filled it since. The engine shares its 8192-byte buffers between shaders: in two captures of the main menu the light tiles and the
  ambient occlusion's capsules swap theirs from one frame to the next (*live*, `r25`). The capsules' block begins with a float, whose bits as a
  count are a loop of about a thousand million turns. In the logs of both launches two buffers a frame came from another context, in every line until the first Options;
  after it, in the launch that went on, the number moved between 2 and 0 while as many buffers were corrected (*live*), so
  the buffers had changed hands and older copies may have been used. The path runs only with the head window on. Now the
  newest write counts, a light block with an impossible count is left alone, and the log says how often the old way would have
  been wrong ("there an older one of its own") and names the first cases. "Newest" is by the order of recording; what that can
  get wrong, and the log line that counts it, is in STEREO.md, "Which write a bind reads".
- **The other candidate is a known fault of the driver with DXVK's descriptor heaps on RTX 50 cards** (*public reports*; run P, with
  them off, hasn't run). [DXVK #6067](https://github.com/doitsujin/dxvk/issues/6067) has D3D11 games hanging with Xid 109, mostly with an Xid 31
  as well, on RTX 50 cards with drivers 615 to 620.85.02; `dxvk.enableDescriptorHeap = False` stopped it for the people there. DXVK 3.2.1 turns the
  heaps off on these cards ([#6099](https://github.com/doitsujin/dxvk/pull/6099)). The lab ran GE-Proton11-12, whose DXVK (v3.1.1-174) turns them
  on for NVIDIA drivers from 595.84 (*static*, its source); the neighbouring build v3.1.1-177 logged `descriptorHeap : 1` on an RTX 5070
  Laptop with 620.85.02, and 0 with that setting (*test*). Our hang had no Xid 31 line, and the lab's DXVK log was off; in the clean runs DXVK logged them as on. GE-Proton11-19 has DXVK 3.2.1-8.
- **The moved planes themselves are harmless** (*static*, from captured shaders). The window moves the planes that sort lights into tiles.
  In the shaders read, a plane that is wrong, infinite or not a number can't lengthen a list past its buffer or keep a loop
  going: the loops count to numbers the window doesn't change (but see the first point), and the one that follows a linked list only goes to earlier
  entries. Two shaders the window's constants also reach, `4115c807ecfd5f5a` (tiles) and `9b4d7a7e8f20ba58` (indoor
  volumes on cube map faces), were in no capture; `hang-runs` wrote them out and they read the same: the loops end at the game's own counts, and each
  writes one texel at its own thread's place. The tile classification has one loop whose end depends on the picture: it steps through depth slices, and
  would not end at an infinite depth. No way to such a depth was found, and the window doesn't touch it.
- Since then the constants stay the game's own when the window's values aren't finite (*test*, `head_window_test.cpp`), and
  `[debug] light_tiles=0` leaves these corrections out altogether.
- **Nothing of ours is released or made anew at the moment of the hang** (*live* logs). The first Options does start the per-eye copies'
  learning again, which replaces 16 textures and buffers, but only after 90 frames of the new size; the hang came within three,
  and its log has no such line. DLSS's two features are made once, in the menu.
- **A window left behind** (*static*). When the game's camera was in none of the lists the engine builds, or its view had gone to
  another camera, the window stopped moving the camera but 3D went on using the last window's eyes. Now that ends after four
  Presents, and the log says why. Whether it happened in the hang isn't known: nothing logged it.
- **Another program on the GPU** (*live* logs, no proof either way). The G9's eye tracker runs CUDA jobs. It was running, its cameras
  at a steady 60 a second before and after the hang, and Xid 109 is a timeout while switching between programs. But Resynced
  hung with the same Xid on the same card at 19:01 on 2026-12-27, in the lab with moved cameras, four hours before the
  tracker was installed, so the tracker isn't needed for this kind of hang. Run H puts such jobs beside the game.
- `tools/lab/hang-runs A` to `H` repeat the moment in the lab, each with one thing changed (`--help`). `P` is A with the
  descriptor heaps off, `V` the unmodified game, `L` A with the game's own level of detail. These three have only run against a stand-in for the lab. What the renderer did last is now kept: ENGINE_NOTES.md, "The last step".
- **The window was laid out for the other monitor** (*trial log, and a stand-in offline; the picture's place is inferred*). X's
  main monitor was the 5120x1440 one, and the game was shown on the 3840x2160 one. The stand-in, making Origins' own calls,
  goes through the same modes and window sizes in the same order. Wine then enlarges 1920x1080 to 2560x1440 inside a
  3840x2160 window on every Present (STEREO.md, "Which monitor"). It looks wrong, but it was steady: about 2,150 Presents in
  Wine's Vulkan trace, and DXVK rebuilt its swapchain once during the mode change and was told "out of date" once more, late
  in the run. In the trial's log no resize followed 13.826, and Present took 0.6 to 2.2 ms until the stall 31 s later. So a
  constantly changing swapchain is unlikely to be the cause. DXVK's own log from the trial doesn't exist, so this isn't ruled
  out there.
- **A window of another size than its swapchain: seen only for 0.13 s, and not in the hang** (*live* logs of the person's two sessions).
  In the session after the hang the game was told a window of 1280x2160 while its swapchain was 1920x1080. That was in the middle of a change of size:
  0.13 s later the swapchain was rebuilt at 3840x2160, and ten rounds of Options there, with the head window off, didn't hang. (These notes used to
  read as if that state had lasted.) In the session that hung, the last size the game was told is 1920x1080, its swapchain's, half a minute before the Xid.
  - `hang-runs S` has the same short mismatch (*live*, v43, build a088577a, Quiver r2734): it resizes the window two seconds before each opening
    of Options and again while they are open. Three launches with three rounds each ran without an Xid. 15 of the 18 resizes took, each with
    window and swapchain apart for 0.14 to 0.16 s; the other three changed nothing, so 7 of the 9 openings came after a resize.
    The sizes agreed again at every click, so Options opened during a mismatch is untested.
  - **A mismatch that lasts can be made with HypXRland and a stand-in** (*live*, 2026-12-28, its isolated compositor in a container, AMD 890M, GE-Proton11-12;
    a small D3D11 program without Pharos that never resizes its 1920x1080 swapchain): made fullscreen or tiled by the compositor, its window stayed at
    3840x2160 or 3786x2106 for as long as it was left there, and the picture filled the panel. DXVK's log shows why: it makes its Vulkan
    swapchain the window's size and stretches the game's buffer into it. So there the mismatch touches the last copy to the screen and none of the game's own passes.
  - The light tiles were not part of that test. Neither they nor the head window read the window's size (*static*; only the
    check that may turn 3D off and the drawn mouse pointer do). A stand-in for them would need the game's shaders, its deferred contexts and the
    camera blocks Pharos knows its frame by, and on an AMD GPU it could say nothing about an Xid.
  - The way to test it in the game itself, not tried in Origins: lab verb `display virt 1920 1080` first, which hides the window's
    real size from the game, then the resize from outside to 1280x2160. `display` must go on saying client 1280x2160 and buffer 1920x1080, and DXVK's
    log "Buffer size: 1280x2160". The game may still follow the display's own change of mode.
- `tools/lab/world-look` checks the same rule in the world: one launch on a story save, with menus, a ride and an indoor hall, and the
  counters, frame rate and pictures of each step.

## Known limits

- **White glare in dark interiors.** Leaning in the buried hall near Siwa showed glaring white patches at the
  revealed edge in 7 of 16 views, in both modes (*live*). The engine lights indirect light from five nested boxes of
  probes, pushed forward to fit a symmetric view. From the live constants, a window reaching past a slope of about
  .85 leaves gaps between the boxes from about 14.5 m away (the normal edge is at .74; 150 mm sideways reaches
  1.10), and there the shader uses the open sky's light. The gaps are computed; that they cause the patches is
  inferred, since no fix has been tried. The code that places the boxes wasn't found.
- **2D is not corrected.** The constants above, the focus of the depth of field and the icons are only corrected in stereo. In 2D, leaning shows the
  repeated clouds and blocky light, and icons slide.
- **Close-ups in cutscenes are framed off** for a viewer away from the middle: the glass stays 4 m from the game's camera, and a face at 1.5 m
  stands far in front of it, so it moves with the head. The glass could follow the depth of field's focus; the mod knows that only
  one picture after a cut, so it isn't done yet. In the lab the log says the focus (`sharp at`).
- **Walls.** Nothing stops the camera from entering geometry. In 96 leaning views at six places, one direction at one
  place showed it: with Bayek pressed against a rock, the centred view was already partly inside it and leaning left
  in miniature went right in (*live*). Most of the places were not narrow, so this undercounts tight rooms.
- **The tracker loses you at the sides.** On the Odyssey 3D G9, seen from about 55 cm, the face left one of the two
  cameras from about 22 cm off centre in one run and 30 to 35 cm in the others (measured by the HypXRland project on
  2026-12-27, in its own sample). The tracker's own log gives its zone for this monitor: 20 cm to each side at 50 cm
  from the screen, 45 cm at 90 cm, 48 cm at 130 cm, and nothing beyond that. The view then stays put, as described above. `reach=200` ends the effect just before
  that; for more effect with less leaning, raise `motion` (up to 2; above 1 it no longer matches a real window).
- **The camera can end up in a wall** (*live*, 30 December 2026): with the viewer 130 mm to the side in a narrow room the near wall filled both eyes. The
  window doesn't ask the game where walls are. Not cured; a shorter reach near walls would do it, but the mod would need the distance to them.
- **Not run in the lab:** the Predator Bow, enemy markers, and the sensor rig with these changes.
- An untracked icon floating above something takes the depth behind it, and icons pinned to the screen's edge stay there.
- The zoom's 45° reference is fixed: a field-of-view setting other than 100 % changes life-size's scale.
