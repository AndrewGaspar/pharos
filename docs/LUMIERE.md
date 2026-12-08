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
