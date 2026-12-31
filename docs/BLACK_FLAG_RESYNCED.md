# Assassin's Creed Black Flag Resynced: survey

What costs frames in 3D, and the plan to find out: [BLACK_FLAG_PERFORMANCE_PLAN.md](BLACK_FLAG_PERFORMANCE_PLAN.md).

Ubisoft product 66088, Steam app 3751950, `ACBlackFlag.exe`, Anvil, Direct3D 12. This is a survey for a
port in progress, **Sternlight**, packaged but installed nowhere (STEREO_PLAN.md, "The mod Sternlight"). **The game runs in the lab, into the world, and accepts our logging `d3d12.dll`** (runs r1 to r11).

How each claim is established: **static** (read from the installed files: names, versions, imports, plain
strings), **live** (seen in lab runs r1 to r11 of the instance `resynced`, 2026-12-27, below), **config** (the `ACBlackFlag.ini` in our lab clone of an installed copy that has been played),
**public** (a dated source, listed at the end; not reproduced by us) or **inferred**. Anything only a
running game can show is marked **unknown**.

## Build surveyed (static, 2026-12-27)

- Steam build 26885216, executable linked 2026-11-23. The newest patch notes found are for 1.0.8
  (2026-10-26); the System menu shows **1.0.9** (live).
- About 72 GB, released 2026-07-09.
- Lab instance `resynced` on rayblaster: `quiver lab create` cloned the prefix and install on the same btrfs
  disk, and free space didn't change (57530 MiB before and after).
- **Saves can't leave a lab run** (static and from Quiver's source at the build rayblaster runs; the closed network
  is checked again before each launch). `net=quiver-only` gives the container no route outside; in Unity's runs
  `api-ubiservices.ubi.com` was blocked 143 times. Ubisoft Connect is disabled, Quiver's bridge has no upload
  call, and its save sync reads only the real prefixes. Steam sees no running app, and Steam Cloud calls stay in
  the instance. The copied saves were moved out of the clone before any launch.

## The first run (live, r1, 2026-12-27)

The unmodified game under GE-Proton11-12 in a container on rayblaster (RTX 5090, driver 620.85.02), 1920x1080 SDR, DLSS
Quality, ray tracing "Standard", nothing injected, no way out of the container's network, about ten and a half minutes.

- **It starts and reaches the main menu, with New Game, without a sign-in, an EULA or an update.** First frame after 8 s. On
  the way: a warning that the game is on a hard disk, picture and accessibility pages, and one "Online Service Error" ("A
  problem occurred while trying to communicate with a Ubisoft online service", ANIMUS-6-00003), dismissed with A. It looked
  up `ubisoft.com` and `public-ubiservices.ubi.com`; both were blocked.
- **It crashed in the options menu** with an access violation (0xC0000005) in the second in which it saved Frame Generation = Off,
  after DLSS at 6x had been applied and saved. An earlier change to DLSS went back to Off by itself without a crash. Seen
  once in r1. No protection message appeared. The run left no crash record; r7 below found where it happens.
- **Memory:** the game's peak was 4.5 GiB at the first screens and 6.5 GiB at the main menu, with 2.9 GiB of video memory at
  the first screens. At least 11.9 GiB of 30.5 stayed available. The world: below.
- **Streamline is in use at the menu:** `sl.interposer`, `sl.common`, `sl.dlss`, `sl.dlss_g`, `sl.reflex` and `sl.pcl` were loaded. So
  was `nvngx_dlssd.dll`, NVIDIA's Ray Reconstruction library: the install has none, the NVIDIA driver brings one.
- The real saves were unchanged afterwards (names, sizes and times compared).

## The world, the probe and the crash (live, r2 to r7, 2026-12-27)

Same machine, Proton, resolution and closed network as r1. Only r4 and r5 had a file of ours in the game folder. No protection
message appeared in any run, and the real saves were unchanged (compared after r3, r5 and r7).

- **The world (r3, unmodified):** New Game leads to the ship in the opening mission. The autosave loaded back in r3, r4 and r5, and
  is the lab fixture `opening-ship`. Played for about five minutes, into the first naval battle, at night in rain; nothing
  else has been seen. No crash.
- **Memory:** the game's peak was 7.2 GiB in r3, with 6.4 GiB of video memory. At least 12.1 GiB of 30.5 stayed available.
- **The probe is accepted.** The shared logging `d3d12.dll` ([ANVIL12_PROBE.md](ANVIL12_PROBE.md)) loaded and only forwarded in r4, then
  logged in r5 with the four Streamline functions wrapped. Both runs reached the world without a crash. One frame was captured.
- **Turning off DLSS Frame Generation from 6x can crash the unmodified game.** In r7 the switch passed twice and crashed the
  third time, in the main menu's options, as in r1. The last fault Wine logged is 0xC0000005 in Streamline's `sl.dlss_g.dll`
  2.11.1, offset 0x3f2db. Whether it happens on Windows, or from 2x, is unknown.
- **Two quality settings had been lowered in r1, cause unknown.** Textures went from 6 (Ultra High) to 3 (Medium) and characters from 6
  to 4 (High) in the clone's ini, untouched by us. Set back in the menu in r2, both stayed at 6 through five more starts. The
  menu showed no lock and no reason, and the game sees all 32607 MB of video memory. r1 was also the only start that showed the setup pages.
- **"The game is on a mechanical hard drive" is shown at every start**, though the disk is an NVMe SSD (the coordinator checked the disk). It
  doesn't lower the two settings by itself. We found no storage or streaming setting in the video menu or the ini. Whether the game
  streams differently because of it is unknown.

### What the captured frame shows (r5: ship, night, DLSS Quality, ray tracing "Standard", frame generation off)

- **DLSS runs through Streamline in the world:** 1280x720 to 1920x1080, viewport 0, result 0. The game passes colour in, colour out, depth and
  motion vectors with the `slEvaluateFeature` call itself; neither `slSetTag` nor `slSetTagForFrame` was called in this frame.
  With this SDR output the input is 8-bit colour, after bloom and local tone mapping.
- **The camera is readable without touching game code.** `slSetConstants` hands over projection, position, axes, jitter and the
  previous frame's transform. The same field of view, position and axes stand in the game's own constants at `b0/space1`, as in Valhalla and
  Mirage, but at other rows: view-to-world 4 to 7, the previous frame's 8 to 11, projection 28 to 31 and 40 to 43.
- **The HUD is put together after DLSS**, at 1920x1080 (`ComposeUICompute`).
- **Work is chosen on the GPU:** 658 `ExecuteIndirect` calls, 631 dispatches and 127 direct draws. No indirect signature carries buffer addresses.
- **Ray tracing is done in compute shaders:** no `DispatchRays`, one top-level build. GI ran from probes and screen rays, with the MSD denoiser at
  960x540. No ReSTIR, NRD or A-trous pass ran at this setting.
- Micropolygon geometry ran with a software rasterizer in compute and with mesh shaders.

### The moved view, ray tracing and 2x (live and captured, r8 to r11, 2026-12-27)

The same ship at night, 1920x1080. No protection message, real saves unchanged, container network closed.

- **A moved view hung the GPU (r8).** The `anvil12-view` build ran for about four minutes at distance 0. Seven seconds after 0.5 m was set, the kernel logged Xid 109 (context switch
  timeout) and nothing moved on screen any more. The unmodified game went through the same steps for over two minutes without a fault (r9), so the hang comes with the build. Which block caused it is unknown
  ([ANVIL12_VIEW.md](ANVIL12_VIEW.md)).
- **A second device loss, without a move (r13, 2026-12-28).** The view build with GPU marks, distance 0: 0x887A0005 while the save was loading, no Xid. r12, with the passive probe, had just run the same scene for
  about 4 minutes. The same DLL with marks off then loaded five times without a fault (r15), as did the unmodified game (r14). The marks are the main suspect, not proven
  ([ANVIL12_VIEW.md](ANVIL12_VIEW.md), "What is known about r8 and r13").
- **The view moves (r15, r17, r18, 2026-12-28).** With ray tracing off: up to 0.5 m in photo mode, real parallax, no Xid. With only the main camera's block moved, masts and rail smear; moving the camera
  positions of the micropolygon objects' matrices too removes that (r18). At 0.5 m pieces of a cloth are missing ([ANVIL12_VIEW.md](ANVIL12_VIEW.md), "The cure for the smear").
- **Photo mode is a test bench.** Both sticks open it, Y hides the panel, holding B leaves. The world stands still and keeps being drawn: two pictures differ by 0 px in the median, 3 at most. Its camera
  slides along its own right axis: one short push moved it 0.379 m, with under 0.02 mm in any other direction (camera positions from two captures). That predicts a shift of 494 px divided by the depth in metres.
- **Ray tracing changes in the world, without a restart.** `gi_mode` is 0 Off, 1 Standard, 2 Extended. Frame times of the unmodified game (r10, `quiver lab gpu`, photo mode, DLSS Quality, 30 s each,
  in this order): Off 8.56 ms, Standard 9.08, Off 8.53, Standard 9.48. So Standard costs 0.5 to 0.9 ms here. The GPU was 84 to 85 % busy in the three rounds where that was sampled, so this
  isn't its full GPU cost, and other ships moved between the rounds.
- **"Extended" replaces screen-space reflections with traced ones** (`rtgispecular`): 640x720 rays for a 1280x720 render, screen first, then the world, with a second set of the MSD denoiser's passes. About 50 MB
  more video memory. **No ReSTIR pass ran at "Extended" either.**
- **The buffer behind the list of rays follows the render size:** 921,632 bytes at 1280x720, 254,048 at 672x378, which is one 4-byte entry for each pixel at half the width and height, plus 32 bytes.
  How full it gets was not captured.
- **The preset "Performance" lowers DLSS's output too:** DLSS goes from 672x378 to 1344x756, and a later draw brings the picture to 1920x1080. At "Quality" DLSS writes 1920x1080 itself.
- **Frame generation at 2x:** the game also calls `slSetTagForFrame` with depth and motion vectors (1280x720; another texture than the one Super Resolution gets), the picture without HUD (1920x1080) and
  the back buffer's size, then clears all four. Two more queues get one list each: compute work of about 220 calls, and a copy. The present comes from another thread than the game's
  submissions. **That the extra frames are real isn't counted yet:** each capture held one present. Turning 2x off again once, by letting the menu's confirmation run out, didn't crash.
- **The passive probe slows the game a lot:** about 30 presents a second in r11. Never read frame times with it loaded. A global lock at every descriptor copy is the likely cause (found and removed offline, [ANVIL12_PROBE.md](ANVIL12_PROBE.md); not confirmed in the game).

## Engine

- **Shadows is the close relative** (static). Of 51 names ending in `PSO`/`PSOs` in this executable, 47 are
  also in Shadows'; of 75 with `Producer`, 67; of 1474 lower-case setting-style names, 1440. Both have
  micropolygon geometry, GPU culling, `ExecuteIndirect`-style draw names, hair strands and world GI volumes.
- **Different from Shadows** (static): the camera system. Resynced has 106 `...Handler` names, Shadows 38,
  21 in common; Resynced's extra ones are mostly camera handlers (`FOVCameraHandler`,
  `LetterBoxingCameraHandler`, `CinematicCollisionCameraHandler`). It also has more TAA stages. The author of a
  community fix says the Shadows fix could not simply be carried over (public, PCGH 2026-07-10).
- Mirage is on the older, Valhalla side of the engine split (see the Shadows survey).

## What it ships

| Library | Version (static) | Shadows | Mirage |
| --- | --- | --- | --- |
| Streamline (common, dlss, dlss_g, reflex, pcl) | 2.11.1 | 2.7.15 | 2.7.15 |
| DLSS Super Resolution / Frame Generation | 310.6.0 / 310.6.0 | 310.2.0 / 310.2.1 | 310.1.0 / 310.2.1 |
| FidelityFX | split: loader 2.1.0, upscaler 4.0.3, frame generation 4.0.0 | 1.0.1.39157 | 1.0.1.41314 |
| XeSS / XeSS-FG / XeLL | 2.0.2 / 1.3.1 / 1.3.0 | 2.0.2 / 1.2.0 / 1.2.0 | 2.0.1 / 1.0.1 / 1.0.0 |
| D3D12 Agility | 1.615.1 | 1.606.4 | not found |
| Tobii Game Integration | 6.2.0 | 6.2.0 | 6.2.0 |

There is no DLSS Ray Reconstruction library, and no `slDLSSD` name in the executable (static).

## Settings (config; the meaning of numbers is inferred unless stated)

- **What the menu offers** (live): upscaler DLSS, FSR, XeSS, Automatic or TAA; quality levels, of which Quality was seen and Native and
  Custom are named in the help; frame generation Off, DLSS, FSR or XeSS; for DLSS, once applied, generated frames **2x to 6x**;
  FPS limit and target; dynamic resolution; aspect ratio 16:9, 16:10, Custom, 21:9 (the list may go on); field of view in percent;
  sharpening; ray tracing Off, Standard (diffuse) or Extended (with specular reflections). HDR is greyed out on an SDR display.
  6x is stored as count 5. A change of frame generation asks for confirmation and goes back after about 10 seconds.
  Loading Distance says it needs a restart.
- Upscaling: `upscaler_type`, `upscaler_mode`, `pixel_density`, `sharpness_factor`, `dynamic_resolution_*`.
- Frame generation: `frame_generation_type`, `frame_generation_interpolation_count`. The copied file has type 1
  and count **3**, so 4x is stored for DLSS. A public report pairs type 1 and count 1 with native 2x DLSS.
- Rate: `framerate_limiter`, `framerate_target`, `VSyncMode`.
- Ray tracing: `gi_mode`, `raytracing_gi`, `raytracing_giquality`, `raytracing_bvhquality`. Public (Wccftech
  2026-07-08): off, diffuse GI, or diffuse GI plus specular reflections.
- View: `FOVScale`, `AutoFOV`, `WideAspectStretchedHUDMode`. Display: `HDREnabled`; `HDRMaxLuminance` and
  `HDRExposure` are names in the executable (static).
- 21 quality settings under `[Scalability_Custom]`. Wccftech says many need a restart or a checkpoint reload,
  without listing them.

## Feature matrix

| Feature | State | Established |
| --- | --- | --- |
| DLSS Super Resolution | ships, 310.6 | static, config; live: runs in the world through Streamline, 1280x720 to 1920x1080 (r5) |
| DLSS model preset choice | missing | live: not in the video menu; no setting in the ini |
| Native AA (DLAA or the game's TAA) | ships | public: DLAA (review); live: TAA in the menu, Native named in its help |
| FSR upscaling | ships, 4.0.3 library | static; which FSR runs on NVIDIA is unknown |
| XeSS upscaling | ships, 2.0.2 | static; live: in the menu |
| Dynamic resolution | ships | config, public |
| DLSS Frame Generation | ships, to 6x; in the menu under Proton | live: seen in the menu, applied and saved; generated frames not confirmed. Switching it off from 6x crashed twice in four tries (r1, r7). One user report of it working under Proton |
| FSR / XeSS Frame Generation | ships | static, public; live: in the menu, not applied |
| Automatic multiplier | missing | live: the menu has fixed counts only; no setting in the ini |
| Rate-matched pacing with frame generation | unknown | no setting for it in the menu or the ini |
| Frame generation in cutscenes | off at launch; current build unknown | public, PCGH 2026-07-10 |
| Cutscene frame rate | 30 fps lock on custom settings fixed in 1.0.4 and 1.0.6; now unknown | public, Ubisoft |
| Frame generation with HDR | unknown | |
| HUD at output resolution | ships | live: the HUD is put together after DLSS, at 1920x1080 (r5) |
| Reflex, XeLL | ships | static: `slReflexSetOptions`, `slReflexSleep`, `xellSleep`; live: library loaded, no Reflex choice in the video menu |
| Frame rate cap | ships | config |
| HDR | ships; under Proton unknown | config; public: the toggle reverted on SteamOS (2026-07-13), black screen on Deck fixed in 1.0.7 |
| HDR black level | reported raised | public, about the PS5 Pro version |
| Ray tracing | ships; changes in the world | config, live (r9 to r11), public; slower on Linux with NVIDIA (PCGH: about 71 fps against 110) |
| Ultrawide gameplay | ships; 5120x1440 stored | config, public |
| Ultrawide cutscenes | pillarboxed at 32:9 in July | public; current build unknown |
| HUD kept to 16:9 on wide displays | probably ships | config: `WideAspectStretchedHUDMode`; not seen |
| Tall displays (16:10, phones) | unknown | |
| Field of view | ships; range reported too narrow | config, public |
| Camera distance | missing | public: mods add it |
| Graphics settings live | partly | public; live: frame generation applies in the menu, Loading Distance needs a restart; the rest unknown |
| **Stereo 3D** | **missing** | no stereo names in the executable, no public mention |
| Head tracking, eye tracking | ships through Tobii only | static: `PlayerOptions_Win64_Tobii`, `EyeVsHeadTrackingRatio`; Proton unknown |
| Head window, OpenXR | missing | static |
| Crowd density, draw distance | draw distance has a setting; no crowd setting | config |
| Cloth at full rate | 30 fps cloth reported | public, July; mods change it |
| Skip intro videos | built, not checked live | `dist/ports/blackflag-skip-intros` ([PORTS.md](PORTS.md#skip-intro-videos)) |
| Touch controls, readable text on phones | missing | nothing found |

## Loading a mod, and what argues against it

- **Protection.** Denuvo is confirmed by the press. The executable has sections named `.vmp0` to `.vmp4`
  (static). We read the section table, imports and plain strings, and nothing more. No anti-cheat was found.
- **Proxies.** The executable imports `d3d12.dll`, `dxgi.dll`, `version.dll` and `winmm.dll` (static). Public
  mods load as `version.dll`, `winmm.dll` and `dinput8.dll`. One frame generation injector crashed the game at
  start until its author changed it, so loading works but isn't unconditional. Our logging `d3d12.dll` loads and runs (live, r4, r5).
- **Streamline is the best seam.** The game calls `slSetConstants`, `slSetTagForFrame` and `slEvaluateFeature`
  and has a `HUDLessColor` name (static). Those are documented NVIDIA interfaces through which a game hands over
  its camera, jitter, depth, motion vectors and HUD-less picture. They could be read there without touching game
  code, and give a reference for finding the camera in the game's own buffers. DLSS takes a viewport number, so
  each eye can have its own history. What the game passes in one frame is above (live, r5; with 2x, r11).
- **Online parts.** `helix.core` exports JSON and MessagePack serialisers; `helix.online_capture` exports
  commands, tasks, capabilities and an engine interface, and was built from a project called `VCAM`. By name it
  is a remotely commanded capture tool (inferred). Neither imports a network library directly, and the
  executable doesn't import either. `aegir_f.dll` ("AegirSDK", also in Shadows) imports WinHTTP and Winsock; its
  purpose is not established. Ubisoft says one online connection is needed for installation.
- A game update can move anything found by address: at least 1.0.4, 1.0.6, 1.0.7 and 1.0.8 since July.

## Gaps, by what a player gains

Effort is a judgement from our earlier ports, not a measurement.

1. **Stereo 3D** (large). Nothing exists. **Decided 2026-12-27: stereo is a really rendered second view, as in
   Origins.** The feasibility plan is shared with Shadows; what Resynced adds to it is below.
2. **Frame generation control** (small to medium): automatic multiplier, pacing to the display, cutscenes.
   The game's own menu offers DLSS to 6x under Proton (live), where Mirage's under the same Proton doesn't: first confirm it works.
3. **Wide displays** (small to medium): cutscene pillarbox, wider field of view, camera distance.
4. **HDR under Proton** (unknown until run): may need nothing, or only launch settings.
5. **Settings live in Sight** (medium): the names are plain in the ini; the apply path has to be found.
6. **Skip intros:** built, to be checked live. Cloth rate (small to medium).
7. **Head window** (medium, after stereo). Tobii's own support might be fed instead; not examined.

**First to build:** the D3D12 base shared with Shadows, aimed at the second view: loading, the shader bank
reader, and reading the camera. The skip-intros fix needs no code in the game and is built already.

## What a second view has to deal with here (static: names compared with ACShadows.exe)

Names show that something exists in the executable, not that it runs or how; one captured frame (above) shows which of it ran on the
opening ship. Shared with Shadows unless marked.

- **Geometry is chosen on the GPU.** 102 of 105 `MPH...` (micropolygon) names are shared: tables of visible and
  occluded instances and clusters, a visibility buffer, and the previous frame's depth pyramid
  (`MPHPrevFrameHZBTexture`). A second view needs its own culling, and its own previous pyramid.
  *Resynced only:* `MPHProgrammableRaster` with its visibility buffers. *Shadows only:* the software raster
  output tables and `...ShadowOnly...` tables.
- **Ray-traced GI keeps history.** Shared: temporal and spatial reservoirs, NRD, A-trous and MSD denoiser
  histories. *Resynced only:* `RTGIDiffUpscaleHistory0-2`, `RTGISpecUpscaleHistory0-2`,
  `RTGISpecularPrevLighting` and probe radiance caches (`RTGIProbeRadianceCache`). Histories made from the
  screen need one copy per eye; whether the probe caches can be shared is unknown.
- **Other histories.** Shared: TAA, ambient occlusion, screen-space reflections, depth of field. *Resynced only:*
  `AerialPerspectiveCloudViewHistory`, `AerialPerspectiveViewDepthHistory`, `ShadowVisibilityHZBPrevFrame`,
  `TAAPrevLumaBlur` and `TemporalAAMetaDataAccumulation`.
- **Passes** *Resynced only:* aerial perspective sky, far fog shadow, combined cloud shadow, screen-space shadow,
  TAA anti-flicker, water particles.
- **Camera.** Reading it is solved for the frame we captured (live, r5). Moving it per eye is untried; Bifrost does that in Mirage through the same
  `b0/space1` slot, but the rows differ. Moving the game's own camera is new work: 85 of 106 `...Handler` names are not in Shadows.
- **A simpler case to start from:** `raytracing_gi=0` / `gi_mode` should remove the ray-traced histories
  (inferred from the setting names).

## Shared and different

- Shared: the side-by-side presenter and the options with all three; one renderer base with Shadows, whose
  shader bank has the same layout and 235 source names in common (Shadows survey). Streamline is named in Shadows
  too; in Mirage it was not seen in use.
- Different: Streamline 2.11 with `slSetTagForFrame` here, 2.7 with `slSetTag` in Shadows; the camera system, every address,
  and the older renderer in Mirage.

## Not checked

Anything past the opening ship, by day or on land; performance beyond the four rounds above; whether frames are really generated; what the upscalers look like. Also HDR,
32:9 and tall displays, most settings during play and Tobii. PCGamingWiki
and DSOGaming refused automated reading, and the Nexus pages were not opened.

## Public sources

- Ubisoft: [launch article](https://news.ubisoft.com/en-us/article/3TjOFiv6BDHwziF06nW4O8/assassins-creed-black-flag-resynced-everything-you-need-to-know-for-launch) (2026-07-09); patch notes
  [1.0.4](https://www.ubisoft.com/en-us/game/assassins-creed/news/1hIM6iUW8BpcjMU2YP7Epi/ac-black-flag-resynced-title-update-104-patch-notes) (07-14),
  [1.0.6](https://www.ubisoft.com/en-us/game/assassins-creed/news/5c72WnN2ot90ii8d9Le1Wt/ac-black-flag-resynced-title-update-106-patch-notes) (08-03),
  [1.0.7](https://www.ubisoft.com/en-us/game/assassins-creed/news/24bBcwoOoYNZ2gt2yi3HdH/ac-black-flag-resynced-title-update-107-patch-notes) (08-31),
  [1.0.8](https://www.ubisoft.com/en-us/game/assassins-creed/news/5Z1RxwznM6CcrkSEVoibmh/ac-black-flag-resynced-title-update-108-patch-notes) (10-26, search summary only)
- PC Games Hardware: [Linux against Windows](https://www.pcgameshardware.de/Assassins-Creed-Black-Flag-Resynced-Spiel-77564/Specials/Linux-vs-Windows-AMD-and-Nvidia-Struggle-1547681/) (2026-07-08),
  [cutscenes and frame generation](https://www.pcgameshardware.de/Assassins-Creed-Black-Flag-Resynced-Spiel-77564/News/Mod-30-Fps-Cutscenes-Frame-Generation-1547905/) (2026-07-10)
- [Wccftech tuning guide](https://wccftech.com/how-to/assassins-creed-black-flag-resynced-pc-performance-analysis-tuning-guide-how-to-get-best-experience-on-pc/) (2026-07-08)
- [Proton issue 9958](https://github.com/ValveSoftware/Proton/issues/9958) (launch hangs, the HDR toggle; from 2026-07-09),
  [MFG-Unlocker issue 26](https://github.com/dashdogy/MFG-Unlocker/issues/26) (the injector crash; 2026-09-10)
- Mods: [Power Up Gaming](https://powerupgaming.co.uk/2026/07/22/best-assassins-creed-black-flag-resynced-mods/) (2026-07-22),
  [Mejoress](https://www.mejoress.com/?p=295286) (32:9 pillarbox; 2026-07-16)
- Denuvo: [Tom's Hardware](https://www.tomshardware.com/video-games/pc-gaming/cracked-version-of-assassins-creed-black-flag-resynced-leaked-days-prior-to-official-release-despite-denuvo-drm-protection-denuvo-unable-to-stop-crackers-with-some-finding-ways-to-completely-remove-it-from-other-titles) (headline only)
