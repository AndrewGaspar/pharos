# Assassin's Creed Mirage

A Direct3D 12 port in progress for `ACMirage.exe` and `ACMirage_plus.exe` (ubisoft:6100, patch 1.1.1), working
id `mirage`. It builds from Bifrost's sources (`ANVIL12_SOURCES` in CMakeLists.txt) and adds
`src/ports/mirage.cpp`. **Everything is off by default and no option is offered in Quiver yet.** Runs named rN
are runs of the lab instance `mirage` on rayblaster (RTX 5090, GE-Proton11-12, 1280×720@60, no network but
Quiver's own).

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
frame` in `mirage.log`, and measure the halves.

Limits and faults:

- It needs the game's own TAA (`UpsampleType=0`). It doesn't work with DLSS yet.
- After a fast turn, r7 showed blocky coloured patches at the edge of the sky, in the left eye only. Cause
  unknown; whether the game does this without the mod isn't checked.
- The interaction marker on the door sits about 4 px too near: it shows at the character's depth, not at the door's.
- Only a street by day was seen. Not checked: night, water, interiors, menus and map, cutscenes, frame rate,
  full width per eye, HDR.

## What the game ships

*Main menu, r1:* TAA, DLSS, XeSS and FSR 3 with five quality levels; frame generation with only AMD FSR 3 and
Disabled in the list; field of view; a frame limit; HDR. *Static:* DLSS 310.1.0, DLSS frame generation 310.2.1, XeSS 2.0.1,
FidelityFX, and Tobii's game library, which wasn't loaded at the menu (r1). `WINE_ENABLE_HARDWARE_SCHEDULING=1`
didn't add DLSS frame generation to the list (r3); whether the variable took effect isn't checked.

## Lab

`net=quiver-only` before the first launch: Mirage has its own cloud saves. With it, Continue and Load Game are
greyed out until the instance has its own save (r3). Fixture `mirage-harbiyah-day`: the Valley of Memory start,
in Harbiyah by day (saved in r3, loaded in r4). To get in: Space at "Press any key", Space at "Online Service Error", wait for the
add-on check, then Load Game.

```sh
scripts/package-port mirage "/path/to/Assassin's Creed Mirage"
quiver lab edit mirage dll.d3d12=n,b env.VKD3D_CONFIG=descriptor_heap
quiver lab fixture install mirage mirage-harbiyah-day
quiver lab launch mirage --mod build/ports/mirage/mod --wait frame
```
