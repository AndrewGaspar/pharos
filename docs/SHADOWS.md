# Assassin's Creed Shadows: survey for a port

Ubisoft product 1081, Steam app 3159330, `ACShadows.exe`, Anvil, Direct3D 12. No port exists yet.

Each claim says how it was established. **Static**: read from the installed files on rayblaster on
2026-12-27 (executable built 2026-08-13). **Public**: from a named public source, not checked by us.
**Live**: seen in a lab run. The game has not been run for this survey yet, so nothing here is live.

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

Mirage is close to Valhalla. Shadows is close to Resynced: both also ship D3D12 Agility 1.606,
DirectStorage, `aegir_f.dll` and Streamline in `NVStreamline/production`. The names match; that the
shaders' inputs match was not checked.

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
| Streamline, with Reflex and PC latency markers | 2.7.15 |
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
- Whether it starts without a sign-in is the first thing to check live. A 2025 report says it could not be
  played offline on Linux (public, GamingOnLinux).

## Gaps, ranked by what a player gains

Size is relative: S is a setting or a small fix, M one self-contained feature, L a new renderer path.

| # | Gap | Size | Why |
|---|---|---|---|
| 1 | **Stereo 3D** | L | Nothing ships. The main reason to port at all |
| 2 | Head-tracked window | M after 1 | Nothing known ships beyond Tobii camera control; needs stereo's camera work |
| 3 | Frame generation 3x and up, automatic multiplier, even pacing | M | No key for it in the settings file |
| 4 | Frame generation and full width in cutscenes | S to M | Known third-party patches; needs code patches |
| 5 | Newer DLSS models (4.5) and a choice of preset | S | Shipped library is 310.2 |
| 6 | HUD held to a 16:9 centre on 32:9 | M | A stretched-HUD option exists; its behaviour is unknown |
| 7 | Every graphics setting live in Sight | M | The settings are the game's own; the apply path must be found |
| 8 | Cloth at the frame rate | S | Same method as the other ports |
| 9 | Skip intro videos | S | Files only: `UbisoftLogo`, `ANVIL_Logo`, `INTEL_Logo` and three notices per language |
| 10 | Crowd density, draw distance | L | New game-code work; the game already scales geometry far |

Upscaling itself, FSR for other GPUs, Reflex, native HDR and dynamic resolution are **not** gaps on paper.

### Stereo: two ways

1. **Render the second eye**, as Bifrost does by replaying the command lists. GPU culling would run again for the
   second eye, which is right for its geometry, but the depth pyramid, visibility history, geometry streaming,
   probe caches and denoisers all carry state between frames and each needs its own copy or must run once.
   Ray tracing makes the repeated part expensive. Best picture, very large job, and the frame cost is unmeasured.
2. **Build the second eye from depth.** The game hands Streamline its depth, motion, jitter and camera, and with
   frame generation on, the picture without the HUD. A mod can take them there without touching game code, shift
   the picture by depth and fill what was hidden. The cost doesn't depend on ray tracing or geometry. The picture
   is worse around near edges and through glass, water and hair. That the inputs can be taken is a reading of the
   Streamline interface, not tested here.

The second way can be judged early and shared with Resynced and probably Mirage, which also ship Streamline. Start
there, and measure the first way's cost before committing to it.

## Shared with other ports

- **With Resynced:** one mod base for both, with the same bank reader and very likely the same passes.
- **With Mirage:** the Streamline layer (stereo from depth, frame generation control, DLSS presets) and the DXIL
  bank reader. Mirage's shader roles come from Bifrost; Shadows' mostly don't.
- **Not shared:** Bifrost's register decoder (SM5.1 only), its replay, and its camera constant offsets.

## Lab

Instance `shadows` on rayblaster, 1920x1080@60, one pad, `net=quiver-only`, licensed through Quiver's bridge and
Steam barrier. Its copies are reflinks (free space on `/home` did not change at the resolution `df` shows).

## Not checked

Everything that needs the game running: starting without a sign-in, frame generation, Reflex and HDR under Proton,
multipliers, display shapes, which settings apply live, Tobii, memory use, frame cost, and whether any proxy loads.
