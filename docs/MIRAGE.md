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

### DLSS for each eye (built, not run in the game)

Mirage calls NVIDIA's NGX library itself. Bifrost's pairing can't repeat that call, because DLSS's own work
doesn't go through the command list functions it hooks. `src/ports/bifrost_game_ngx.cpp` redirects three
exports of `_nvngx.dll` (create, evaluate, release). Each DLSS feature of the game gets a second one for the right
eye, evaluated on the right command list with that eye's textures, so each eye has its own history. The game's
DLSS version, preset and quality stay in use. The scene camera is read in `CS_GeneralUpscalePreprocess`,
which comes before DLSS, XeSS and FSR alike.

Checked without the game: a stand-in for NGX under Wine showed the redirect, the second feature, the right
textures and the game's parameters unchanged afterwards. In the lab, `mirage.log` also says what NGX answers when the game
asks about frame generation.

### What each eye keeps from frame to frame

*Static, from `bifrost_dual.cpp` and `bifrost_lists.cpp`; not checked against the game's calls.*

- Its own: every texture and buffer the GPU can write (render target, depth or unordered access) that is made
  with `CreateCommittedResource` or `CreatePlacedResource`. That should cover TAA's colour history, its R8 masks,
  the tile lists and their indirect arguments.
- Shared: upload and readback memory, textures the GPU only reads, GPU queries, and everything made through a call that
  isn't hooked: `CreateCommittedResource1` to `3`, `CreatePlacedResource1` and `2`, `CreateReservedResource`.
  A shared resource is written once for the left eye and possibly again for the right, unless it's a copy target,
  which only the left eye writes.
- Missing for the right eye: commands from newer command list interfaces that aren't hooked, such as render
  passes, `Barrier`, `DispatchMesh` and `WriteBufferImmediate`.

The probe (docs/ANVIL12_PROBE.md) will show which of these Mirage uses.

### Checking the two eyes against each other

`tools/lab/eyecheck shot.png ...` takes side-by-side 3D screenshots and counts the 16 px blocks of each eye that have
no match in the other eye at any shift up to 16 px. On the pictures from r7 it marks both coloured patches after the
fast turn (8 blocks in the left eye) and finds nothing in two other pictures taken while moving. Edges of objects
right beside the camera are counted too (50 blocks in the left eye, 57 in the right, in a picture without a fault),
so compare a count with the same view in a good run. It also shows how much each eye changed since the last picture,
which gives away an eye that has stopped updating.

Limits and faults:

- It has only run with the game's own TAA (`UpsampleType=0`).
- After a fast turn, r7 showed blocky coloured patches at the edge of the sky, in the left eye only. Cause
  unknown; whether the game does this without the mod isn't checked.
- The interaction marker on the door sits about 4 px too near: it shows at the character's depth, not at the door's.
- Only a street by day was seen. Not checked: night, water, interiors, menus and map, cutscenes, frame rate,
  full width per eye, HDR.

## What the game ships

*Main menu, r1:* TAA, DLSS, XeSS and FSR 3 with five quality levels; frame generation with only AMD FSR 3 and
Disabled in the list; field of view; a frame limit; HDR. *Static:* DLSS 310.1.0, DLSS frame generation 310.2.1, XeSS 2.0.1,
FidelityFX, and Tobii's game library, which wasn't loaded at the menu (r1). Why DLSS frame
generation isn't in the list is open. It isn't GPU scheduling: GE-Proton11-12 reports that as enabled on an NVIDIA card
without any setting (live, a small test program on another machine with an RTX 5070).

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
