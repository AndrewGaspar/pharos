# Assassin's Creed Shadows: survey for a port

Ubisoft product 1081, Steam app 3159330, `ACShadows.exe`, Anvil, Direct3D 12. Its mod will be called **Andon**; no port exists yet.

Each claim says how it was established. **Static**: read from the installed files on rayblaster on
2026-12-27 (executable built 2026-08-13). **Public**: from a named public source, not checked by us.
**Live**: seen in a lab run of ours, named with it (r3 and r4, 2026-12-29).

## Engine and its relatives (static)

Every record of the four games' shader banks (`ShaderDataDX12.bin`) was parsed for its name and format.

| | Valhalla | Mirage | Shadows | Black Flag Resynced |
|---|---|---|---|---|
| Shaders | 5,094 | 6,803 | 9,536 | 9,960 |
| Format | DXBC (SM5.1) | DXIL | DXIL | DXIL |
| Record: name length, name at | +24, +28 | +24, +28 | +32, +37 | +32, +37 |
| Source names | 208 | 211 | 256 | 258 |
| Shared with Valhalla | | 206 | 168 | 152 |
| Shared with Shadows | 168 | 168 | | 235 |
| Forge version byte | 0x1d | 0x1d | 0x2a | 0x32 |
| `main.psodb` | yes | yes | no | no |

Mirage is close to Valhalla. Shadows is close to Resynced: both also ship their own D3D12 Agility runtime,
DirectStorage, `aegir_f.dll` and Streamline in `NVStreamline/production`.

What Shadows' renderer has that Bifrost has never handled, from shader and resource names:

- **Virtual geometry** ("Micropolygon", `mph*.hlsl`): GPU culling in two passes against a depth pyramid,
  software and hardware rasterising into a visibility buffer, streaming driven by what was visible. It covers
  shadows too. Ubisoft says it runs at every preset (public, tech Q&A).
- **Ray-traced global illumination and reflections** (`rtgi*.hlsl`): world-space probes, screen rays, several
  denoisers with their own history. Three modes: Hideout only, diffuse, diffuse and specular (public, tech Q&A).
  A software path covers GPUs without hardware ray tracing.
- Mesh shaders (11), strand hair, GPU particle and water simulation, virtual textures.

## What it ships

| Library | Version (static) |
|---|---|
| DLSS Super Resolution / Frame Generation | 310.2.0 / 310.2.1 |
| Streamline, with Reflex and PC latency markers (`NVStreamline/production`) | 2.7.15 |
| FidelityFX (upscaling and frame generation) | 1.0.1, December 2024 (the FSR 3.1 generation) |
| XeSS / XeSS Frame Generation / XeLL | 2.0.2 / 1.2.0 / 1.2.0 |
| Tobii Game Integration | 6.2.0 |

- **Upscaling.** DLSS, FSR, XeSS and the game's own TAA, with dynamic resolution and a native-resolution
  anti-aliasing choice. The upscaler and the frame generator can be from different vendors (public, tech Q&A).
- **Frame generation.** DLSS, FSR and XeSS. Whether the game offers more than 2x itself is unknown. The
  shipped library is the multi-frame build (static); players report 4x through a driver override, on Linux
  too (public, ProtonDB).
- **Cutscenes.** The 30 fps cap was removed on PC in Title Update 1.1.1, September 2025 (public, Ubisoft's
  notes). `ACShadows.ini` has `framerate_limiter_cutscene` (static). Frame generation in cutscenes still
  needed a third-party patch in June 2026 (public, ACShadowsFix), as did removing cutscene bars.
- **Field of view** 85 to 115 % (public, tech Q&A). **HDR** is an option (`HDREnabled`, static).
- **Tobii.** The executable names the library, eye-tracking options and an eye-against-head ratio (static).
  What they do in play is unknown.
- **Cloth** steps at 60 Hz in play and 30 Hz in cutscenes (public, comments in ACShadowsFix's source).

### Settings file (static)

`Documents/Assassin's Creed Shadows/ACShadows.ini`: `[Feature]` has `upscaler_type`, `upscaler_mode`,
`sharpness_factor`, `dynamic_resolution_min`/`max`, `frame_generation_type`, `framerate_limiter`,
`framerate_limiter_cutscene` and `framerate_target`. `[Display]` has the window, `HDREnabled`, `VSyncMode` and
`KeepStandardAspect`. `[Options]` has `FOVScale`, `AutoFOV` and `WideAspectStretchedHUDMode`.
`[Scalability_Custom]` has 24 keys, including `geometry_micropolygon` and four `raytracing_*` keys.
There is no multiplier for frame generation and no DLSS preset. Which keys apply without a restart is unknown.

### Linux

ProtonDB rates it gold from 177 reports. NVIDIA logged a driver hang at one temple on
595.45.04 (public); rayblaster runs 620.85.02. Quiver's own Tweaks don't reach this Steam copy yet
(`quiver tweaks plan 1081`), so a DLSS model or multiplier override can't come from there today.

## The first lab run in the world (live, r4, 2026-12-29)

The unmodified game 1.1.13 at 1920x1080 on the RTX 5090, NVAPI on, network closed: 23 minutes, a new game, two loads, a normal quit, no Xid.
r3 was ended after five minutes by a drop of our own network, not by the game.

- **Start:** no sign-in and no activation message. Two one-button notices about online services (ANIMUS-6-00003 in r3, ANIMUS-5-00117 in r4), after which it goes on offline.
- **The menu offers** NVIDIA DLSS for upscaling, and Off, NVIDIA DLSS and AMD FSR for frame generation. DLSS Quality was set; frame generation stayed off, so whether it generates frames is
  not shown. Loaded: Streamline 2.7.15, `nvngx_dlss` 310.2.0 and `nvngx_dlssg` 310.2.1 from the game, `nvngx_dlssd` 310.9.0 from the driver.
- **Loads** took about 19 and 25 s from the last question to the world. The loading screen moves, so a moving picture alone doesn't prove the world.
- **Memory:** the game 12.6 GB, the card 13.6 GB.

**Frame times (measured):**

| Scene | fps | Median | p99 | Worth |
|---|---|---|---|---|
| Close-up in a hall; the conversation waits for an answer | 58.5 | 17.1 ms | 18.9 ms | 3 rounds, spread 0.1 % |
| Walk through a street of Kyoto, running over into a cutscene | 49 | 19.9 ms | 34 ms | mixed scenes: a rough idea only |

**These are not a verdict on a second eye.** They stand for one heavy combination:

- **Ray tracing everywhere:** "Raytraced Global Illumination" was at Diffuse + Specular Everywhere, with ray tracing and BVH quality Very High and most other details Ultra High. Lower ray
  tracing or fewer rays can change the cost of both eyes a lot; not measured.
- **Render resolution:** DLSS Quality normally means 1280x720 for 1920x1080, as Resynced does. That is the usual ratio, not a reading from Shadows: "Use Dynamic Resolution" was on, its limits greyed
  out in the menu (33 and 100 %) and 0.25 and 0.5 in the settings file. The probe has to read the real size.
- The card reported 85 to 87 % busy, and no processor thread was near its limit (ten at 40 to 50 %). What holds the frame at 17 ms wasn't taken apart.

## Loading a mod, and what argues against it

- The executable imports `d3d12.dll` by ordinals 101 and 102 plus `D3D12SerializeRootSignature` (static).
  Bifrost's proxy exports all three. `dxgi`, `winmm` and `xinput9_1_0` are imported too, and ACShadowsFix loads
  as `winmm` under Proton (public). None of this has been tried by us.
- **Denuvo is present**: the executable exports `DenuvoSecurityCodeMarker` (static). It was not examined. A port
  should stay on the graphics API, Streamline's interface and the settings file, and patch code only if a
  feature can't be had otherwise.
- **Online parts**: Ubisoft Connect, Vivox voice, Ubisoft's Aegir and Harbour service libraries, a store and
  telemetry (static). No anti-cheat was found (`quiver lab brief`). The game is single-player, but has online
  rewards, so a mod must leave progression, currency and networking alone.
- **It starts through Quiver** (*live*, 2026-12-28, rayblaster, unmodified, Quiver r2700): past its licence check, played
  and saved in by the person, reported by the Quiver project. Before Quiver's fix it asked for its token, got an answer
  and exited by itself with code 0 about 0.04 s later (two lab runs and one normal start), while a start through Ubisoft
  Connect worked. Quiver now passes on the ownership list Ubisoft issues. Not yet started in the lab with the fix.
- Whether it starts without a sign-in is the first thing to check live. A 2025 report says it could not be
  played offline on Linux (public, GamingOnLinux).

## Gaps, ranked by what a player gains

Size is relative: S is a setting or a small fix, M one self-contained feature, L a new renderer path.

| # | Gap | Size | Why |
|---|---|---|---|
| 1 | **Stereo 3D, both eyes rendered** | L | Nothing ships. The main reason to port at all |
| 2 | Head-tracked window | M after 1 | Nothing known ships beyond Tobii camera control; needs stereo's camera work |
| 3 | Frame generation 3x and up, automatic multiplier, even pacing | M | No key for it in the settings file |
| 4 | Frame generation and full width in cutscenes | S to M | Known third-party patches; needs code patches |
| 5 | Newer DLSS models (4.5) and a choice of preset | S | Shipped library is 310.2 |
| 6 | HUD held to a 16:9 centre on 32:9 | M | A stretched-HUD option exists; its behaviour is unknown |
| 7 | Every graphics setting live in Sight | M | The settings are the game's own; the apply path must be found |
| 8 | Cloth at the frame rate | S | Same method as the other ports |
| 9 | Skip intro videos | S | Built, not checked live: `dist/ports/shadows-skip-intros` ([PORTS.md](PORTS.md#skip-intro-videos)) |
| 10 | Crowd density, draw distance | L | New game-code work; the game already scales geometry far |

Upscaling itself, FSR for other GPUs, Reflex, native HDR and dynamic resolution are **not** gaps on paper.

### Stereo

Stereo is a really rendered second view, as in Origins (decided 2026-12-27). The plan for Shadows and Resynced is in
[STEREO_PLAN.md](STEREO_PLAN.md): record each command list once per eye, as Bifrost does, starting with ray tracing
limited to the Hideout and zero separation. It replaces this survey's first suggestion of a second eye built from depth.

**First step:** the passive Direct3D 12 probe, which is built (it runs in Resynced); the unmodified lab start before it is done. The skip-intros fix is built and waits for a live check.

## The second eye: what carries over from Resynced (static, 2026-12-29)

Read from both games' shaders and executables. Shadows has no capture yet, so its list (`tools/probe/view-rows/shadows.txt`, 343 rules) is a set
of candidates.

**The same method and mostly the same places.** The main block's rows up to 91, the lamps' tiles, hair shadow masks, `MPHPrecomputeInstanceMVP`, the depth
pyramid, terrain patches, rain, volumetric fog, `LightCullmask`, `MPHCullBVH` and the watch on motion blur. Each eye needs its own history for the
same reason: `CS_Skinning` never binds the main block. DLSS goes through Streamline here too.

**Probably the same torn geometry.** In Resynced the right eye can lose pieces of geometry, because a table on the card that says what is loaded exists once
per eye, while the CPU reads the left eye's requests only (STEREO_PLAN.md, "Torn geometry in the right eye only"; the cause isn't proven yet). Shadows
has all five `MPHStream*` passes: `Database_TableFlush` is the same shader, `MPHStreamBuildLoadRequests` has the same code instruction by instruction under another
digest, and `MPHCullClusters` tests the state the same way (static). So a second-eye build here should start with the same cure, if it proves right in Resynced: `MPHStreamBuildLoadRequests` once for both
eyes. How often it runs in a frame, on which queue, and how large the table is, only a capture can tell.

**The same thing at another place.**

| What | Shadows |
|---|---|
| Hair lighting | 1,876 bytes: rows 23 to 86 |
| Instance culling | 928 bytes: rows 36 and 44 |
| Local skylight | 3,984 bytes: rows 3 and 61 |
| Clouds | 512 bytes: row 23 |
| Light tiling (`DeferredLightingTilingClassifier*`) | 3,208 bytes: row 1 |
| Micropolygon arrays | 28 rows later than in Resynced |

**Different.**

- **Splashes:** four bytes at `b0/space3`, so the fault that shows Resynced's splashes in one eye should not appear (inferred).
- **Micropolygon culling** reads no main block; the group `mphdepth` matters more.
- **Water:** none of Resynced's `Cbt` shaders.
- **Hair block** `b0/space4`, 35,244 bytes: its rows are not resolved.
- **Ray tracing:** there is no "off", only three modes: Diffuse Hideout Only, Diffuse Everywhere, Diffuse + Specular Everywhere (Ubisoft's technical Q&A). In the game's ini `raytracing_gi` was 3 and
  `raytracing_mode` 1 while the menu showed the third (live, r4). So `raytracing_gi` is probably the menu entry's key and 1 its lowest number (inferred, not tried). The key names don't stand in plain
  text in the program or the start-up archives (static), and no published settings file was found. The menu entry says nothing of a restart, though "Post Effects" on the same page does (live, r4): the next
  start can choose the lowest mode in the menu and read the number from the ini.
- **Streamline:** Shadows names `slSetTag`, not `slSetTagForFrame` or `slDLSSGGetState`. The squeezed eye for frame generation was shown only with NVIDIA's
  library 310.9.16; Shadows ships 310.2.1.
- **How the picture reaches the window:** with frame generation set, Resynced draws into a buffer of Streamline's, and the generator's own queue copies it into the window. A build that doesn't
  repeat that queue leaves the right eye standing still (Resynced, live, r24). Shadows has the same generator, so expect it here; not checked.
- **FSR:** its `amd_fidelityfx_dx12.dll` isn't known to `framegen::maker()`.

**What a second-eye build for Shadows needs:** the game's name in `allowed()` (`anvil12_eyes.cpp`) and `read_games()` (`anvil12_eyes_switch.cpp`), the FSR library's name, and
its own row list and package name (Andon).

**Its next lab start.** The unmodified one is done (r4). The next chooses the lowest ray tracing mode in the menu, adds only the passive probe and captures single frames, which have to settle: the main block's size and rows; camera blocks
without a name; hair, and what row 254 is; GPU addresses in indirect arguments; the memory that second copies need; queues, predication, render passes and resolves; Streamline's
viewport and tags, and which queue writes the window's buffers; acceleration structures at the lowest mode.

## Shared with other ports

- **With Resynced:** one mod base for both. Of the 5,801 shaders with the same full name in both games, 4,809 use the
  same constant buffer slots and 2,781 all the same slots (static), so the tables stay per game.
- **With Valhalla and Mirage:** Bifrost's second-eye design: a second command list, second descriptor heaps and a
  copy of each resource the GPU writes. Mirage's shader roles come from Bifrost too; Shadows' mostly don't.
- **Not shared:** Bifrost's camera layout and its shader table. It also lacks the newer Direct3D 12 calls this
  renderer probably uses.
- Streamline is named by Shadows and Resynced. Mirage had not loaded it at its main menu (its port's notes).

## Lab

Instance `shadows` on rayblaster, 1920x1080@60, one pad, `net=quiver-only`, licensed through Quiver's bridge and
Steam barrier. Its copies are reflinks (free space on `/home` did not change at the resolution `df` shows).
The saves the tool copied in were moved aside inside the clone on 2026-12-27 (`drive_c/survey-aside`), after checking
that the path and the files' inodes are the clone's, and out of its prefix on 2026-12-28.
Since 2026-12-29 it sets `DXVK_ENABLE_NVAPI=1` and `PROTON_ENABLE_NVAPI=1`, as Resynced's instance does, so that the game can offer DLSS; r1 and r2 ran without them. A reflink snapshot is in the instance's `survey-snapshot`.

## Not checked

What r4 doesn't show: whether frame generation generates, Reflex and HDR under Proton,
multipliers, display shapes, which settings apply live, Tobii, frame cost in an open scene or with less ray tracing, and whether any proxy loads.
