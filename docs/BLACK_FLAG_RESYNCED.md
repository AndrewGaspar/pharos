# Assassin's Creed Black Flag Resynced: survey

Ubisoft product 66088, Steam app 3751950, `ACBlackFlag.exe`, Anvil, Direct3D 12. This is a survey for a
future port. Nothing is built, and **the game has not been run in the lab yet**.

How each claim is established: **static** (read from the installed files: names, versions, imports, plain
strings), **config** (the `ACBlackFlag.ini` in our lab clone of an installed copy that has been played),
**public** (a dated source, listed at the end; not reproduced by us) or **inferred**. Anything only a
running game can show is marked **unknown**.

## Build surveyed (static, 2026-12-27)

- Steam build 26885216, executable linked 2026-11-23. The newest patch notes found are for 1.0.8
  (2026-10-26), so this build is probably newer. Its version number was not read.
- About 72 GB, released 2026-07-09.
- Lab instance `resynced` on rayblaster: `quiver lab create` cloned the prefix and install on the same btrfs
  disk, and free space didn't change (57530 MiB before and after). `net=quiver-only`.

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
| DLSS Super Resolution | ships, 310.6 | static, config; not run |
| DLSS model preset choice | unknown | no setting for it in the ini |
| Native AA (DLAA or the game's TAA) | ships | public: DLAA (review), TAA (Wccftech) |
| FSR upscaling | ships, 4.0.3 library | static; which FSR runs on NVIDIA is unknown |
| XeSS upscaling | ships, 2.0.2 | static |
| Dynamic resolution | ships | config, public |
| DLSS Frame Generation | ships; 4x stored | static, config; under Proton one user report of it working |
| FSR / XeSS Frame Generation | ships | static, public |
| Automatic multiplier, rate-matched pacing | probably missing | no setting for it in the ini |
| Frame generation in cutscenes | off at launch; current build unknown | public, PCGH 2026-07-10 |
| Cutscene frame rate | 30 fps lock on custom settings fixed in 1.0.4 and 1.0.6; now unknown | public, Ubisoft |
| Frame generation with HDR | unknown | |
| Reflex, XeLL | ships | static: `slReflexSetOptions`, `slReflexSleep`, `xellSleep`; menu options unknown |
| Frame rate cap | ships | config |
| HDR | ships; under Proton unknown | config; public: the toggle reverted on SteamOS (2026-07-13), black screen on Deck fixed in 1.0.7 |
| HDR black level | reported raised | public, about the PS5 Pro version |
| Ray tracing | ships | config, public; slower on Linux with NVIDIA (PCGH: about 71 fps against 110) |
| Ultrawide gameplay | ships; 5120x1440 stored | config, public |
| Ultrawide cutscenes | pillarboxed at 32:9 in July | public; current build unknown |
| HUD kept to 16:9 on wide displays | probably ships | config: `WideAspectStretchedHUDMode`; not seen |
| Tall displays (16:10, phones) | unknown | |
| Field of view | ships; range reported too narrow | config, public |
| Camera distance | missing | public: mods add it |
| Graphics settings live | partly | public; which ones is unknown |
| **Stereo 3D** | **missing** | no stereo names in the executable, no public mention |
| Head tracking, eye tracking | ships through Tobii only | static: `PlayerOptions_Win64_Tobii`, `EyeVsHeadTrackingRatio`; Proton unknown |
| Head window, OpenXR | missing | static |
| Crowd density, draw distance | draw distance has a setting; no crowd setting | config |
| Cloth at full rate | 30 fps cloth reported | public, July; mods change it |
| Skip intro videos | missing | static: startup movies in `videos/`; mods do it |
| Touch controls, readable text on phones | missing | nothing found |

## Loading a mod, and what argues against it

- **Protection.** Denuvo is confirmed by the press. The executable has sections named `.vmp0` to `.vmp4`
  (static). We read the section table, imports and plain strings, and nothing more. No anti-cheat was found.
- **Proxies.** The executable imports `d3d12.dll`, `dxgi.dll`, `version.dll` and `winmm.dll` (static). Public
  mods load as `version.dll`, `winmm.dll` and `dinput8.dll`. One frame generation injector crashed the game at
  start until its author changed it, so loading works but isn't unconditional. We have loaded nothing.
- **Streamline is the best seam.** The game calls `slSetConstants`, `slSetTagForFrame` and `slEvaluateFeature`
  and has a `HUDLessColor` name (static). Those are documented NVIDIA interfaces through which a game hands over
  its camera, jitter, depth, motion vectors and HUD-less picture. They could be read there without touching game
  code. What the game really passes, and when, is unknown until it runs.
- **Online parts.** `helix.core` exports JSON and MessagePack serialisers; `helix.online_capture` exports
  commands, tasks, capabilities and an engine interface, and was built from a project called `VCAM`. By name it
  is a remotely commanded capture tool (inferred). Neither imports a network library directly, and the
  executable doesn't import either. `aegir_f.dll` ("AegirSDK", also in Shadows) imports WinHTTP and Winsock; its
  purpose is not established. Ubisoft says one online connection is needed for installation.
- A game update can move anything found by address: at least 1.0.4, 1.0.6, 1.0.7 and 1.0.8 since July.

## Gaps, by what a player gains

Effort is a judgement from our earlier ports, not a measurement.

1. **Stereo 3D** (large). Nothing exists. Two routes:
   - *Depth-based*: build two eyes from the finished picture and its depth, taken from Streamline. Medium
     effort, little engine knowledge, shareable by all three new games. Edges beside near objects are guessed,
     and transparent effects sit at the wrong depth.
   - *Second eye rendered by replay*, as in Bifrost: right, but large and uncertain here, because GPU-driven
     culling and ray-traced GI are not a plain list of draws.
2. **Frame generation control** (small to medium): automatic multiplier, pacing to the display, cutscenes.
3. **Wide displays** (small to medium): cutscene pillarbox, wider field of view, camera distance.
4. **HDR under Proton** (unknown until run): may need nothing, or only launch settings.
5. **Settings live in Sight** (medium): the names are plain in the ini; the apply path has to be found.
6. **Skip intros** (small): a file fix like our others. Cloth rate (small to medium).
7. **Head window** (medium, after stereo). Tobii's own support might be fed instead; not examined.

**First feature to build: a Streamline reader shared by Mirage, Shadows and Resynced, then depth-based
side-by-side 3D on it.** The reader is worth having whichever stereo route wins. Skip intros can ship beside it.

## Shared and different

- Shared by all three: Streamline with DLSS, Frame Generation and Reflex, so the reader, the side-by-side
  presenter and the options. Shadows and Resynced should share most renderer knowledge.
- Different: Streamline 2.11 here against 2.7 (check the structure versions), the camera system, every address,
  and the older renderer in Mirage.

## Not checked

Everything live: whether it starts in the lab without a sign-in, what upscalers and frame generation do under
Proton, HDR, 32:9 and tall displays, which settings apply live, Tobii, memory use and performance. PCGamingWiki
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
