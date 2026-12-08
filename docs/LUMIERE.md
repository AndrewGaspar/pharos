# Lumière: Assassin's Creed Unity

Lumière is the Pharos port for Assassin's Creed Unity (Ubisoft product 857, sold on Steam as app
289650, `ACU.exe`, AnvilNext 2.0, Direct3D 11 under DXVK). Unity is the AnvilNext game before
Syndicate, so Lumière shares Gaslight's proxy, options reader and frame recorder
(`src/ports/anvil11*.cpp`, docs/GASLIGHT.md) and has its own SR module.

Each claim says how it was established. **Static** means read from files in the install (never
from the protected code). **Live** means seen in a lab run. **Measured** means taken from a
capture, log or timed run, with the run number.

## Status (0.1.0-dev.1)

- `dist/ports/unity-skip-intros`: a Quiver fix that hides the startup movies.
- `src/ports/lumiere_sr.cpp`, `dist/ports/lumiere.toml`, `dist/ports/lumiere-options.toml`,
  `dist/lumiere.ini`: the port (`scripts/package-port unity`).

## The executable (static)

- `ACU.exe`, 37.5 MB, PE32+ GUI, linker timestamp 2026-02-17 (the Steam build installed on
  rayblaster).
- **Packed.** `.text`, `.rdata`, `.data`, `.pdata`, `.tls` and `_RDATA` have no file data; the
  file's contents are in `.UBX1` (792 bytes) and `.UBX2` (36.7 MB), and `.UBX0` is another empty
  code section. Every imported DLL lists a single function, as packed executables do. The packer
  was not identified, and nothing past the section table and import directory was read.
- **Graphics imports.** `d3d11.dll!D3D11CreateDevice`, `dxgi.dll!CreateDXGIFactory1`,
  `D3DCOMPILER_43.dll!D3DCompile`, `d3d9.dll!Direct3DCreate9`, `OPENGL32.dll!wglMakeCurrent`
  (the last two are probably feature probes), plus NVIDIA's `GFSDK_SSAO.win64.dll` (HBAO+),
  `GFSDK_ShadowLib.win64.dll` and `NvGsa.x64.dll`, and `bink2w64.dll` for the movies. So the
  device comes from `D3D11CreateDevice` (which the proxy forwards and hooks) and the swapchain
  from a DXGI factory (hooked through the device's adapter, as in Gaslight).
- **Store.** `uplay_r1_loader64.dll` is imported: the Steam copy still runs through Ubisoft
  Connect.

## Skip intro videos (`dist/ports/unity-skip-intros`)

The install's `videos` folder holds 107 `.bk2` files (static): the startup movies, the title
background (`ACU_TitleScreen.bk2`), loading screens (`ACU_Loading*.bk2`), story and co-op
cutscenes, the Helix rift movies and the skill tutorials. Per-language folders (br cz de du en fr
it jp ko mx pl ru sp tw, 14) hold only `pc_WarningSaving.bk2` and `warning_disclaimer.bk2`. There
is no epilepsy movie, unlike Syndicate.

The fix deletes 30 files: `videos/UbisoftLogo.bk2`, `videos/pc_TWIMTBP.bk2` and the two
per-language movies in each of the 14 folders. `2secACUlogo.bk2`, `AbstergoLogo.bk2`,
`OutroLogoLoop.bk2` and `Screen_AbstergoIndustries.bk2` are kept: they may be part of the
story or the title flow.

Startup sequence (live, run r5, screenshots about every 1.2 s from `quiver lab launch`, vanilla):
the Ubisoft logo (about +12 to +20 s), a short movie in between (probably NVIDIA's), the
"Inspired by historical events" disclaimer, the autosave notice (about 13 s), then the title
"PRESS ANY KEY". The fix has not been tried live yet: the lab was paused (below).

## Lab setup

- **Instance.** `lumiere` on rayblaster (RTX 5090), `ubisoft:857`, the Steam copy licensed through
  Quiver's Ubisoft bridge and its Steam barrier, `net=quiver-only`, 1920x1080@60, with
  `dll.d3d11=n,b`, `log_file=run:lumiere.log` and the file alias `acini` for
  `Documents/Assassin's Creed Unity/ACU.ini` (`[Graphics] AntiAliasingMode`, `DisplayWidth/Height`,
  `WindowMode=2`).
- **Launches** go through `tools/lumiere/launch`, which refuses to start when `quiver playing`
  reports a game on framework or rayblaster. `tools/lumiere/q` runs other quiver commands there,
  `tools/lumiere/deploy` copies the build.
- **Input.** At "PRESS ANY KEY" the lab's XTEST keys (Return, space) and a click do nothing, in a
  window and with `display.fullscreen=on`, although the game's window is the active one (live, r4,
  r5). The mod has a lab-only verb, `quiver lab call lumiere input key VK [hold_ms]`, that sends
  keys with `SendInput` from inside the game; not tried yet.
- **Pads.** With `pads=1` the game exits about 10 s after launch on a Steam assert
  (`pipes.cpp: fatal stalled cross-thread pipe`; live, r2, r3). The Quiver session confirmed it
  in other Steam games and is changing the barrier.
- **Steam pipe exits without a pad.** Runs r6 to r10 (mod and vanilla alike) also exited 9-10 s
  in, at the first fullscreen Present, on Steam's client pipe (`stalled cross-thread pipe`,
  `CClientPipe::BWriteAndReadResult: BWrite failed`), while r4 and r5 had reached the title. Lab
  work is paused until the Quiver session fixes the barrier.

## Start-up as the proxy sees it (live, run r8)

The game creates its device with `D3D11CreateDevice` (feature level 11_0) and **33 deferred
contexts**, as Syndicate does; then a 1280x720 windowed swapchain; it enumerates 31 display modes
(callers 0x23059ec, 0x2305b1f), and goes fullscreen at the desktop mode: `ResizeTarget(1920x1080)`,
`SetFullscreenState(1)`, a resize to 1920x1080, `ResizeTarget` again. Among its targets are a
1920x1080 RGBA8 2x MSAA colour target with a 2x depth target (fmt 19), shaped like Syndicate's UI
layer. So Lumière uses Gaslight's SR engine (`src/ports/anvil11_sr.cpp`) with a Unity profile
(`src/ports/lumiere_profile.cpp`) for the pass hashes and camera layout, still empty: the frame
recorder has not captured an in-game frame yet.
