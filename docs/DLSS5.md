# DLSS 5 (3D-Guided Neural Rendering) in Origins

Status, 2026-12-30: **DLSS 5 runs in Origins in the lab, on an RTX 5090 under Proton: 2.2 ms per picture at 2560x1440, and a mild
change of the look** ("In the game"). It runs through NVIDIA's own driver core on Direct3D 12; on Direct3D 11, which Origins uses, it is
refused, so Pharos hands the picture over and back ("The bridge"). Only a special build for the lab contains it. The person who owns
this project decided on 2026-12-29 that the library from NVIDIA's RTX Remix may be used for a private test with Origins, although the
licence doesn't clearly allow it, and that our own code and notes may be published. NVIDIA's libraries never go into this repository, a
release or a package. A check that refuses us is reported, not got round.

How each point was established: **documented** (NVIDIA's pages, repositories or staff), **static** (files read here,
nothing run), **reported** (third parties, not checked here), **inferred** (our conclusion, untested), **measured** (our test program or the game on the card).

## What it is

| Point | Finding | Established |
| --- | --- | --- |
| What it does | Repaints a finished frame with a neural network: light, materials, skin, hair. One frame in, one frame out. It is separate from super resolution, ray reconstruction and frame generation, and can be combined with them | documented ([launch article](https://www.nvidia.com/en-us/geforce/news/dlss-5-3d-guided-neural-rendering/)) |
| Names | "DLSS NR" in the interfaces: Streamline feature 1004 `kFeatureDLSS_NR`, plugin `sl.dlss_nr`, library `nvngx_dlssnr.dll` | documented (Streamline 2.14.16 header and changelog) |
| Place in the frame | "The final rendering stage". RTX Remix gives it the tone-mapped picture and speaks of its "LDR-domain processing" | documented (article; [Remix source](https://github.com/NVIDIAGameWorks/dxvk-remix/blob/main/src/dxvk/rtx_render/rtx_dlss_neural_rendering.h)) |
| Inputs | Article: colour and motion vectors. Remix passes colour, motion, depth, a control mask, jitter and a history reset. Which of them are compulsory isn't stated | documented |
| Output | A picture. Remix creates the feature with one size, the display size, and gives the size of each buffer separately | documented (Remix source) |
| Controls | Intensity, structure, tone, three models (A, B, C), automatic character mask with its own strength, a mask per pixel. Remix's defaults: 1.0, 0.7, 0.3, A, on, 0.5 | documented (Remix source) |
| Cards | GeForce RTX 50 and RTX Spark; RTX 40 is promised | documented for RTX 50, reported for RTX 40 |
| Driver | 616.64 (Windows) for the first game, 616.92 for RTX Remix 1.6 | documented |
| Time | At 4K, first model: 7.9 ms on an RTX 5090, 22.1 ms on a 5070. Newer model: 3.8 and 12.0 ms. NVIDIA gives no milliseconds | reported (TechSpot, read in search results only) |
| Memory | NVIDIA says its October model needs 20 % less at 4K, without an absolute figure | documented; the amount is unknown |
| APIs | The library is called through NGX: Vulkan in Remix. It exports a full set of functions for Direct3D 11, Direct3D 12, Vulkan and CUDA. That an export exists doesn't prove that it works | Vulkan documented, the exports static |

## How it can be had

- **There is no public SDK.** NVIDIA's moderator, 2026-11-09: "The DLSS 5 SDK is not available for public access yet.
  There is no evaluation license or otherwise preview related release available. Current DLSS 5 solutions are in close
  cooperation with developer partners only"
  ([thread](https://forums.developer.nvidia.com/t/official-dlss-5-neural-rendering-plugin-access-for-unreal-engine-5-8-2/382731)).
  On 2026-11-20 the same person doubted "it will be another year of wait". Nothing newer was found up to 2026-12-29.
- **The public SDKs leave it out** (static): no NR file in the trees of Streamline 2.14.16 or DLSS 310.9.16, and no NR
  definition in the DLSS headers we fetch. Streamline's changelog and header name the feature.
- **RTX Remix has it** (documented, static). Remix 1.6.1 (2026-10-23) is a public NVIDIA release. We downloaded it from
  NVIDIA's GitHub page, checked it against the checksum there, kept `nvngx_dlssnr.dll` and the licences outside the
  repository and deleted the rest. The library: 266,424,944 bytes, SHA-256
  `2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f`. Its embedded signature names NVIDIA Corporation
  (DigiCert), and the file's Authenticode hash is the one in that signature; the certificate chain wasn't checked.
- **The headers are not to be had.** Remix's own code is MIT and shows every call, but the headers it includes
  (`nvsdk_ngx_defs_dlssnr.h` and the helpers) are in a separate build package, `rtx-remix-ngx_sdk_dlnr` version 2. Its
  server answered 403 "Request blocked", for that and every other package tried. We count that as a refusal and left it.
- **A game on rayblaster has it** (static): Hogwarts Legacy ships the same file (same SHA-256) with Streamline.
- **Licence.** Remix lists the NVIDIA RTX SDKs licence for its SDK parts, "if and when made available to you under this
  license". Whether that lets another program use the library taken out of Remix isn't said, and the moderator's answer
  came after that Remix release. The licence also forbids reverse engineering and getting round technical limits.

## The check on the caller

Reported by several of the projects below; NVIDIA documents nothing about it. The library accepts calls only from a
module whose path contains `nvngx.dll`, which is the driver's NGX core (`_nvngx.dll`). Anyone else gets `PlatformError`,
0xBAD00002. So there are two ways in:

- **Through the driver's core**, as RTX Remix does and as Pharos does for super resolution and frame generation. The
  program gives the core its own identity and the library's folder; the core checks the signature and calls the library.
  Nothing is got round. **This is the only way we use**, under Pharos's own application number, never Remix's.
- **Past the core**, straight into the library. That works only with a helper named to look like the core, or by faking
  the module's name in memory. We don't do that.

Two things could still stop the clean way:

**It was refused once on Windows** (reported,
[thread](https://forums.developer.nvidia.com/t/dlss-neural-rendering-d3d12-requirements-succeed-scratch-returns-platformerror-with-the-public-sdk-and-an-own-custom-project/386937),
unanswered): public SDK, own project ID, Direct3D 12, the same 310.9.16, driver 621.01, RTX 5060 Ti. The question for the
requirements succeeded, the one for the scratch buffer's size returned `PlatformError`, and the developer stopped there
without trying to create the feature. The two projects below that go this way report success; in the files we read they
don't ask for that size.

**Proton.** addon-dlssnr-linux reports that on Proton the way through the core fails with `OutOfDate` (0xBAD0000C), and blames the NGX updater, which doesn't run there; a second Linux project repeats it. They
used an older library (310.8) and, for the first, driver 610.57.04. We have 310.9.16 and 620.85.02. We found no report of
310.9.16 through the core under Proton, good or bad.

Neither happened to us on Direct3D 12 (measured, "On the card"). We never ask for the scratch buffer's size.

## Prior art

Many open projects exist, and most of them take the way past the core. Read on 2026-12-29, source or README; nothing of
theirs was run. "Ours to follow" means only that its way in is clean; code is copied only where the licence allows it.

| Project | Licence | API | Way in | For us |
| --- | --- | --- | --- | --- |
| [RTX Remix](https://github.com/NVIDIAGameWorks/dxvk-remix) | MIT | Vulkan | the core, as Remix | the reference |
| [Q2RTX-MOD](https://github.com/mstewart248/Q2RTX-MOD) | unclear (mixed) | Vulkan, Direct3D 12 | the core, with its own project ID and the signed 310.9.16. Until November it used a helper; its author then changed it to Remix's way | **ours to follow.** Vulkan reported working on Windows; its Direct3D 12 code says "not yet confirmed on hardware" |
| [d2r-engine](https://github.com/5andr0/d2r-engine) | AGPL-3.0 | Direct3D 12, Vulkan | the core, through NVIDIA's own loader, with its own project ID and the signed library | **ours to follow** (Windows only; its author calls the path working, no figures) |
| [addon-dlssnr-linux](https://github.com/NapXDD/addon-dlssnr-linux) | GPL-3.0 | Direct3D 12 | helper named like the core | left out. Useful: runs under Proton on an RTX 5070 |
| [dlss5-linux](https://github.com/pantsoftime/dlss5-linux) | unclear | several | installer for others' tools and "a leaked NVIDIA runtime", in its own words | left out. Useful: 4.9 to 6.3 ms at 3840x1440 under Proton |
| [DLSS5VKLayer](https://github.com/bmitch87/DLSS5VKLayer), [OpenRemix](https://github.com/OpenRenderCollective/OpenRemix), [UnityDLSSNR](https://github.com/Kuan-Mi/UnityDLSSNR) | AGPL-3.0, Apache-2.0, MIT | Vulkan, Vulkan, Direct3D 12 | fake the module's name in memory | left out |
| [DLSS5ForUE5](https://github.com/praveenkumarappu/DLSS5ForUE5) | MIT | Direct3D 12 | straight into the library, from a folder with `nvngx` in its name | left out |
| [neural-upstream](https://github.com/matiasLombo/neural-upstream), [video2dlssnr](https://github.com/DaniilSokolyuk/video2dlssnr), [DLSS5-Reshade-AIO](https://github.com/kibblerz/DLSS5-Reshade-AIO), [ComfyUI-DLSS5-NR-Linux](https://github.com/kos94ok/ComfyUI-DLSS5-NR-Linux) | MIT, MIT, Apache-2.0, MIT | several | helper or file named like the core; the first also rebuilds the library for RTX 40 | left out |
| [dlss5-bridge](https://github.com/NIGos/dlss5-bridge) | MIT | Direct3D 11 to 12 | none of its own: copies a Direct3D 11 game's DLSS inputs to a private Direct3D 12 device for a closed add-on | the bridge idea is the one our frame generation has; it can also change the driver's loader in memory, which we leave out |

Also left out, unread: patchers, signature repairers, one-click installers of the leaked library, and ports of the
extracted network to AMD, Intel or Apple.

**Nobody we found calls it through the core on Direct3D 11.** Our own try was refused (measured, "On the card").

What they add to the call (reported, and consistent between Q2RTX-MOD, d2r-engine and Remix):

- NGX feature 18. The parameter block must be the core's *capability* block; a freshly allocated one fails with
  `UnableToInitializeFeature` (addon-dlssnr-linux). Pharos allocates a fresh one for super resolution.
- Parameters start with `DLSSNR.`: `Width`, `Height`, `Hint.Render.Preset` at creation; `Color`, `Output`, `Depth`,
  `MVec`, `ControlMask`, a `…SubrectBaseX/BaseY/Width/Height` for each, `MVecScaleX/Y`, `DepthInverted`, `Reset`,
  `Enabled`, `Intensity`, `LocalStructureStrength`, `LocalToneStrength`, `Style`, `UseAutoMask`, `MaskBlendMode`,
  `SkinStructureStrength` and `UICorrection` per frame.
- Preset 2 is the light, fast network, which Remix always uses; 1 is the full one; 0 is the library's choice.
- The picture should be sRGB-encoded, as in an SDR game. Fed linear colour, it swung between red and washed-out blue.
  Remix gives it a tone-mapped picture between 0 and 1 in that code, in 16-bit floats, with motion in pixels and jitter.
- For a still picture d2r-engine resets the history on every frame.
- The library itself states the card it needs: architecture 0x1B0, RTX 50. NGX can be asked for that before anything is
  created, which makes a good first question for the test.

## Our machines (static)

Both have driver 620.85.02, above the minimum. Its NGX core for Proton (`_nvngx.dll`) already contains the names
`dlssnr` and `DLSSNR.Available`; the driver brings no NR library. The driver's NGX updater also names `dlssnr`, but it is
off by default and what it would fetch is unknown. GE-Proton11-12 has dxvk-nvapi 0.9.3, which knows the NR driver settings.

Under Proton, DLSS 5 is **reported** to run on RTX 50 cards, through community tools. A crash in the calls it needs on
vkd3d-proton was traced by its reporters to ReShade, not to Proton
([dxvk-nvapi 393](https://github.com/jp7677/dxvk-nvapi/issues/393)). Our test program ran without a fault (measured).

## Fit with Origins

| Input | In Pharos today |
| --- | --- |
| Tone-mapped picture without the HUD | yes: Origins tone-maps before its TAA, so the output of DLSS super resolution is already that, at display size |
| Motion vectors | yes, render size, in parts of the screen; the scale turns them into pixels, as for DLSS |
| Depth | yes, render size, reversed; the call has a switch for that |
| Jitter, reset | yes |
| Mask per pixel | no. The automatic mask may do for a first test |

The place would be between super resolution and the HUD, so the HUD stays untouched (inferred). Stereo would need one
history and the full cost per eye. Our HDR output would need a second look, because Remix handles bright areas specially.

Three routes:

1. **NGX on Direct3D 11**, as Pharos calls super resolution. Refused (measured).
2. **NGX on Direct3D 12** beside the game, as our frame generation does. **The way to go**: the call works in the test program
   (measured), and frame generation has solved the border. The copies and the ways cost 0.6 to 0.9 ms (measured, "The bridge").
3. **NGX on Vulkan** on DXVK's device, which is what Remix does on Windows. Our Vulkan route for frame generation never
   wrote its picture under Proton (FRAME_GENERATION.md, "Vulkan route"), so this is the riskiest.

## The test program and the switch

`tools/lab/neural-test` (`tools/probe/neural_test.cpp`) needs no game. It takes a picture from Origins, on Direct3D 11 or
12, always through the NGX core and under Pharos's application number:

1. asks what the feature needs, and stops if NGX says the card can't;
2. starts NGX, reads whether DLSS 5 is available, creates the feature;
3. runs the still picture for 32 frames, the two other models for 12 each, and the picture moving sideways for 24;
4. saves every result, checks that all pixels were written and that something changed, and gives times and memory;
5. releases the feature.

The first refusal ends that Direct3D's run, with the step, the code and NGX's own log lines. After a crash, a timeout or a
fault of the card nothing else runs. The depth is made up (flat ground, sky above), so how the picture looks is only judged
in the game.

**In software** (2026-12-29, lavapipe, GE-Proton11-12): both Direct3D versions passed and gave the same pictures, and four
staged refusals were recognised. There, `tools/probe/neural_ngx_standin.cpp` stands in for the driver's core. It checks that
each value is there with its type, and copies a part of the picture. That proves our side of the call as we understand it,
nothing about NVIDIA's. The stand-in and NVIDIA's library never meet: the program ends if both are there.

### On the card

Measured on 2026-12-29 with the test program: RTX 5090, driver 620.85.02, GE-Proton11-12, library 310.9.16, through the
driver's core under Pharos's application number. No fault in the kernel's log.

**Direct3D 11: refused at "available".** The question for the requirements succeeds and says "supported", and NGX starts.
Then the core reports `DLSSNR.Available` = 0 with `FeatureNotSupported` (0xBAD00001), and no newer driver needed. NGX gives no
reason. Whether that is so on Windows too, or comes from Proton, is unknown. We didn't try to create the feature after that.

**Direct3D 12: works.** Every step answers `Success`; creation takes about a quarter of a second.

| Picture | Network | GPU time per frame | Memory, as the library says |
| --- | --- | --- | --- |
| 1280x720 | light (preset 2) | 1.3 ms | 291 MB |
| 2560x1440 | light | 2.2 to 2.3 ms | 482 MB |
| 3840x2160 | light | 4.0 to 4.2 ms | 807 MB |
| 3840x2160 | full (preset 1) | 7.0 to 7.4 ms | 874 MB |

Each time is the middle of 8 to 24 frames, without other load; the ranges are over the three models and the moving picture.
Depth and motion had two thirds of the picture's size. The 4K times are near those TechSpot reported for the two networks.

**The picture** (by eye, on one 1280x720 picture from Origins, enlarged for the bigger sizes): all pixels are written, nothing
is broken, and the change is mild. It is mostly colour and contrast, and it isn't the same at every size: the first model made
the sand paler at 1280x720 and yellower at 2560x1440. We see no new detail in face, cloth or stone. The mean change is 3 to 7
of 255. The game's floating marker is changed too, so the HUD has to be drawn after it. At 2560x1440 the still picture went on
getting darker after its first frame (mean brightness -2.0, then -4.3 of 255), so flicker needs a look in the game.

**This is no verdict on the look**: the depth was made up, the picture was small and enlarged, and nothing moved as in a game.

**What the network wants to be given** (measured 2026-12-30, `neural-test input`, the same picture at 2560x1440 for 120 frames in ten ways). The
darkening comes from the network's own history: it is over after 8 frames and doesn't go on to frame 119. With a reset on every frame it
stays at the first frame's -2.0.

| Fed with | Mean change of 255 | Brightness |
| --- | --- | --- |
| the game's 8 bits, sRGB code; twice, the same | 5.8 | -4.3 |
| the same as 16-bit floats | 5.8 | -4.3 |
| linear light | 5.6, colours shift more (9.4 at 1280x720) | -4.7 |
| half the exposure | 3.9 | not compared |
| everything far away instead of the made-up depth | 5.8, the same picture | -4.3 |
| tone at 0 | 3.2 | -1.5 |
| structure at 0 | 4.2 | +1.8 |
| intensity at 0 | 0, nothing changed | 0 |

So Pharos keeps `feed=bytes`, `history=1`, `depth=1`. For a still picture the depth made no difference; whether it does in motion isn't known.

### The bridge

**In Pharos**, `src/neural/pass.cpp` puts DLSS 5 behind super resolution, before the HUD. It is only in builds with
`-DPHAROS_NEURAL=ON`, which `scripts/package` refuses, and only with `[neural] enabled=1` or after its key (F7).

**The test version** is a package of its own: `scripts/package-dlss5 FOLDER [NVIDIA's library]` builds it with the release defaults, DLSS 5
on, and a page of options (`dist/options/test/dlss5.toml`) that no other package has. The library is neither fetched nor committed: the
script takes a copy you have, checks its hash and refuses a folder inside the repository. Without the library DLSS 5 stays off.

Tried in the lab as packaged (measured 2026-12-30, RTX 5090, 4K, Quality, `[fg] mode=off`, model B, strengths 1, full network; rates are frames
per real second on the virtual clock, 4 to 6 s each):

| | Without | With | DLSS 5 on the GPU |
| --- | --- | --- | --- |
| 3D, half side by side, a street in Alexandria, standing | 73.6 fps | 45 fps | 4.2 ms for each eye |
| Flat, the tavern's cutscene | 101 fps | 67.5 fps | 7.4 ms |

- **In motion** (the same 80 frames of one eye without and with it, walking and turning in the street, strengths 1 and 2): the brightness it adds
  never jumped by more than 0.6 of 255 from one frame to the next, and flicker relative to the picture's detail was no higher than the game's
  own. No trails in the stills looked at. In a cutscene the first frame after a cut can differ by about 2 of 255 from the next ones. It was
  judged from single frames and numbers, not watched as a film; a night scene hasn't been tried.
- **The key and every option** worked live. At intensity 0 the picture was the game's, bit for bit.
- **Without the library** the game ran on normally: `refused at available: FeatureNotFound`, once, and the key changes nothing after that.

`src/neural/bridge.cpp` copies picture, depth and motion into textures shared with the Direct3D 12 device of frame generation
(on an NVIDIA card; with `[fg] mode=off` the pass starts that device itself, and nothing is generated), runs DLSS 5 on a queue of its own, and
Direct3D 11 waits on the GPU for the result, which it needs in the same frame.

- **3D**: each eye has its own feature, and so its own history, and pays the full time.
- **A refusal** switches it off until the game ends and leaves the game's picture as it was. If Direct3D 12 doesn't finish within
  3 seconds (30 at the start), a watching thread lets the game go on without it.
- **Times**: the log gives the copies, the way there, DLSS 5 and the way back separately (`perf: neural gpu ms`).
- `feed=bytes|code|light`, `history` and `depth` change what the network is given, for what `input` shows on the card.

**In software** (measured 2026-12-29 with the stand-in, 1280x720 and 2560x1440, lavapipe): every moving frame came back as this frame's,
bit for bit (within 1 of 255 for linear light); the two eyes kept a history each; a staged refusal left the picture unchanged.
**The two fences between Direct3D 11 and 12 were not part of that run**: the software driver can't share fences ("Shared fences
not supported by Vulkan host"), so the test (`neural-test bridge-nofence`) waits on the processor instead, and says so in its log.

**On an AMD card with the real fences** (measured the same evening: Radeon 890M, RADV, GE-Proton11-12, the stand-in, once at 1280x720
and once at 2560x1440): the same checks passed, without a word from the kernel about the card. At 2560x1440 a whole frame took
3.4 ms with the bridge and 1.5 ms without, and 0.6 ms of the difference was the stand-in's own copying. The two ways took 0.16
and 0.85 ms, the copies there 0.7 ms; the copy back shows 0.000 ms, so Direct3D 11 seems to do it outside the two time stamps, and
only the whole frame is to be trusted for it. These are an integrated card's times.

**On the RTX 5090 with NVIDIA's library** (measured 2026-12-30, driver 620.85.02, GE-Proton11-12, no fault in the kernel's log): every check passed.

| Picture | Whole frame without / with | DLSS 5 | Way there, way back | Memory, one eye / two |
| --- | --- | --- | --- | --- |
| 1280x720 | 0.41 / 2.10 ms | 1.3 ms | 0.33, 0.29 ms | 291 / 472 MB |
| 2560x1440 | 0.95 / 3.27 ms | 2.2 ms | 0.29, 0.26 ms | 482 / 855 MB |
| 3840x2160 | 1.67 / 5.90 ms | 4.05 ms | 0.46, 0.31 ms | 807 / 1505 MB |

Two eyes take twice the time.

### In the game

Origins in the lab on the same machine (measured 2026-12-30, 2560x1440, DLSS Quality, Discovery Tour at the Sphinx, no frame rate cap, nine
minutes in two starts; no refusal, no fault in the kernel's log). The network got the game's real picture, depth and motion.

| | Off | On |
| --- | --- | --- |
| Flat | 153 to 155 fps | 124 to 127 fps |
| 3D, side by side | 87 to 90 fps | 59.4 fps |
| Flat with frame generation 2x | not measured | 82.5 drawn and 82.5 generated |

- **Time**: DLSS 5 2.2 ms on the card, the ways 0.6 to 0.9 ms. Switched on for the first time, the picture stands still for 0.28 s, in 3D for 0.9 s.
- **The look**, the medians of six stills four seconds apart: 1 of 255 darker, 12 % less saturated, 5 % less contrast over the whole picture and 12 %
  more from pixel to pixel; red loses 7.5 of 255, blue gains 5.5. By eye: a little paler and flatter, no new detail in cloth or stone. Both eyes look alike.
- **Over time**: no drift over the six stills, and single pixels waver as much as without it (5.3 of 255). Three consecutive pictures of a turning
  camera show no trail (by eye). The turns with and without it had different views, so this doesn't compare them.
- The HUD's marker stays sharp, because the HUD is drawn after it.
- Not looked at: night, water.

**Faces, with the full network** (measured 2026-12-30, `preset=1`, 3840x2160, DLSS Quality, flat, a story cutscene by day in a tavern, two people; six pairs, each
the network's input and output of the same frame): DLSS 5 takes 7.1 to 7.2 ms at this size. In six crops around faces (three frames, 0.7 to 0.9 thousand pixels
wide) the contrast is 3 to 9 % lower and the saturation 1 to 8 % lower; the brightness stays within 1 of 100. The measure of fine detail goes from 7 % less to 14 %
more, so it shows no gain. By eye the change is small: skin is less red and a little more even in its light, hair is slightly lifted in the dark, eyes and features
stay the same. The light network wasn't tried on the same frames.

**The three models and the strengths** (measured 2026-12-30, full network, 3840x2160, flat, photo mode, close-ups of two faces, twelve passes each). Photo mode keeps
the picture still while the game goes on drawing, with real depth and motion. For each variant DLSS 5 was switched off and on, so its history began afresh, and
ran about 130 frames. The pictures going in differed by at most 0.3 of 255 from the first; model A repeated at the end came within 0.35 of itself. The log gives the values that
reached the network.

| | Mean change of the picture, 0 to 255, face 1 / 2 | By eye |
| --- | --- | --- |
| Model A, defaults (intensity 1, structure 0.7, tone 0.3) | 3.2 / 3.1 | less red, a little cooler |
| Model B, defaults | 2.7 / 2.7 | keeps the game's colours, slightly firmer shadows |
| Model C, defaults | 2.7 / 2.7 | between the two |
| B, all three at 1 | 6.6 / 6.4 | a clear change that still suits the scene |
| A, B, C, all three at 2 | 11.9, 8.5, 9.8 / 10.2, 8.4, 8.6 | A turns skin grey-blue and takes the warm light out of the picture; B keeps it warm and shows skin, eye and braids best; C is brightest, with colour patches on the hood |
| A, B, structure 2 and tone 0 | 4.2, 4.1 / 4.0, 3.3 | skin and cloth a little crisper, light and colour stay |
| B, automatic mask off; B, skin strength 2 | 2.9, 3.0 / 2.8, 2.9 | hardly different from B |

The strengths matter far more than the model. All models take the same time, 7.2 to 7.4 ms. NVIDIA doesn't document a range for the strengths; other projects name 0 to 2, and 2 does change more than 1.

## Next steps

1. Pictures for the person who owns this project, who decides whether the look is worth 3 ms.
2. If so: night, the strengths at 1 in motion, and the light network with them.
3. A public release with DLSS 5 in it would need NVIDIA's SDK or its consent, or a user who brings the library; that is a
   separate decision.
