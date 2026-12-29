# DLSS 5 (3D-Guided Neural Rendering) in Origins

Status, 2026-12-29: **research only. Nothing of DLSS 5 has run here, in a test program or in a game, and Pharos has no
code for it.** Technically Origins looks like a good fit. What stops a proof of concept is permission: NVIDIA says its
DLSS 5 SDK isn't public and offers no evaluation licence. The library itself is public, inside NVIDIA's RTX Remix.

How each point was established: **documented** (NVIDIA's pages, repositories or staff), **static** (files read here,
nothing run), **reported** (third parties, not checked here), **inferred** (our conclusion, untested).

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
| APIs | The library is called through NGX: Vulkan in Remix. A developer says it also exports Direct3D 11 functions, another used Direct3D 12 | Vulkan documented, the others reported |

## How it can be had

- **There is no public SDK.** NVIDIA's moderator, 2026-11-09: "The DLSS 5 SDK is not available for public access yet.
  There is no evaluation license or otherwise preview related release available. Current DLSS 5 solutions are in close
  cooperation with developer partners only"
  ([thread](https://forums.developer.nvidia.com/t/official-dlss-5-neural-rendering-plugin-access-for-unreal-engine-5-8-2/382731)).
  On 2026-11-20 the same person doubted "it will be another year of wait". Nothing newer was found up to 2026-12-29.
- **The public SDKs leave it out** (static): no NR file in the trees of Streamline 2.14.16 or DLSS 310.9.16, and no NR
  definition in the DLSS headers we fetch. Streamline's changelog and header name the feature.
- **RTX Remix has it** (documented, static). Remix 1.6.1 (2026-10-23) is a public NVIDIA release whose file list holds
  `runtime/nvngx_dlssnr.dll`, 266,424,944 bytes, SHA-256 `2bc19bc0…e28789f`. Remix's own code is MIT and shows every
  call. The headers it includes (`nvsdk_ngx_defs_dlssnr.h` and the helpers) are in a separate build package,
  `rtx-remix-ngx_sdk_dlnr` version 2. Its server answered 403 to plain requests, for that and every other package tried;
  NVIDIA's own package tool wasn't tried.
- **A game on rayblaster has it** (static): Hogwarts Legacy ships the same file (same SHA-256) with Streamline.
- **Licence.** Remix lists the NVIDIA RTX SDKs licence for its SDK parts, "if and when made available to you under this
  license". Whether that lets another program use the library taken out of Remix isn't said, and the moderator's answer
  came after that Remix release. The licence also forbids reverse engineering and getting round technical limits.
- **A possible lock** (reported): a developer who used the public SDK with the Remix definitions on Direct3D 12 got
  `PlatformError` before creation, from a branch "tied to the calling module's identity"
  ([thread](https://forums.developer.nvidia.com/t/dlss-neural-rendering-d3d12-requirements-succeed-scratch-returns-platformerror-with-the-public-sdk-and-an-own-custom-project/386937),
  no answer). If ours is refused like that, we stop there.
- The many community tools for DLSS 5 ask the user for the library; several name a leaked 310.8.0.0. We don't use them.

## Our machines (static)

Both have driver 620.85.02, above the minimum. Its NGX core for Proton (`_nvngx.dll`) already contains the names
`dlssnr` and `DLSSNR.Available`; the driver brings no NR library. The driver's NGX updater also names `dlssnr`, but it is
off by default and what it would fetch is unknown. GE-Proton11-12 has dxvk-nvapi 0.9.3, which knows the NR driver settings.

Under Proton, DLSS 5 is **reported** to run on RTX 50 cards, through community tools. A crash in the calls it needs on
vkd3d-proton was traced by its reporters to ReShade, not to Proton
([dxvk-nvapi 393](https://github.com/jp7677/dxvk-nvapi/issues/393)). Nobody has checked it here.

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

Three routes, none tried:

1. **NGX on Direct3D 11**, as Pharos calls super resolution. The simplest, if the reported exports work.
2. **NGX on Direct3D 12** beside the game, as our frame generation does. This border is solved; it costs copies.
3. **NGX on Vulkan** on DXVK's device, which is what Remix does on Windows. Our Vulkan route for frame generation never
   wrote its picture under Proton (FRAME_GENERATION.md, "Vulkan route"), so this is the riskiest.

## Next steps

1. Cheapest proof that card, driver and Proton can do it: Hogwarts Legacy, unmodified, with its "Neural Rendering"
   option on and off. No code of ours and no licence question. It says nothing about calling it from Pharos.
2. A decision: may we use the library from RTX Remix in a private test, ask NVIDIA first, or wait for the SDK?
3. After a yes: a stand-in program that asks NGX whether the feature is available, creates it and evaluates one synthetic
   frame, on route 1 and then 2. Stop at any refusal by identity, application or signature.
4. Then the lab-only switch in Pharos. A public release needs NVIDIA's SDK or its written consent.
