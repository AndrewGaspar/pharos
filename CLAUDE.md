# Pharos

DLSS 4.5 / Reflex / DLSS Frame Generation / stereo / crowd mod for **Assassin's Creed Origins**
(Ubisoft, `ubisoft:3539`, `ACOrigins.exe`, AnvilNext, **Direct3D 11** under DXVK), packaged as a
Quiver mod with an options surface (`dist/options/`, surface `aco-dlss`).

## Layout

- `src/proxy.cpp`: the `d3d11.dll` proxy (needs `WINEDLLOVERRIDES=d3d11=n,b`); forwards to DXVK's
  d3d11 and hooks devices, factories, swapchains (Present runs every feature's per-frame hook).
- `src/core/`: log (`pharos.log` and debug outputs in `out_dir()`: `ACO_DLSS_OUT`, else the lab run
  folder `QUIVER_LAB_RUN_DIR`, else the game folder), config (`pharos.ini`, re-read every 64
  presents), lab channel (`lab.cpp`: `lab_state`, `lab_verb`, `on_present`), hooks, Quiver SDK.
- `src/dlss/`, `src/fsr/` (AMD FSR 3.1 upscaler + frame interpolation on D3D11), `src/fg/`, `src/reflex/`, `src/stereo/`, `src/head/` (head-tracked window), `src/xr/` (viewer positions: eye page, OpenXR), `src/world/` (NPCs, LOD, teleport), `src/cloth/`.
- `dist/`: `pharos.ini` (shipped defaults) and `options/`, from which `scripts/options PORT` makes each
  port's `quiver-options.toml`. **Change them together** and lint: `quiver mods origins options lint build/mod`.
- `features/matrix.toml`: which feature works in which game, and the inputs of the backlog. `scripts/features`
  checks it and writes docs/FEATURES.md; `scripts/package` and `scripts/package-port` run `--check` first.
- `docs/`: ENGINE_NOTES.md (engine RE and the Tools section), STEREO.md, FRAME_GENERATION.md, FSR.md
  (FSR backends, Steam Deck preset and lab recipe), HEAD_WINDOW.md (head tracking), OPENXR.md.
- `tools/lab/`: the lab harness (setup, launch, dt, screen, teleport, profiles).

## Build and run (Quiver lab)

Prerequisites: CMake, Ninja, MinGW-w64, **Wine** (`/usr/bin/wine`) and `scripts/fetch-deps`. The
build runs Microsoft's `d3dcompiler_47.dll` (Windows SDK NuGet package, fetched into third_party,
never committed or packaged) under Wine in its own prefix `build/wine-fxc` to precompile the D3D11
FSR 3.1 shaders (docs/FSR.md, "Precompiled shaders"); `-DFSR_PRECOMPILE=OFF` builds without Wine.

```sh
tools/npc-re/userplaying.sh && echo STOP   # exit 0 = the user is playing Origins: launch nothing
scripts/package                            # mingw-w64 -> build/mod/{d3d11.dll,nvngx_*.dll,pharos.ini,...}
tools/lab/launch --dt giza-sphinx [section.key=value ...]   # launch build/mod + ini overrides, menus -> Discovery Tour, teleport
quiver lab wait origins in-world           # Pharos's lab state: menu | in-world
quiver lab where origins                   # player and camera
quiver lab teleport origins <location>     # moves the player and turns the camera (list: ... teleport origins list); quiver lab turn origins <yaw> [pitch]
quiver lab set origins 'pharos:[stereo]mode=sbs' --wait     # live config change (waits for the reload line)
quiver lab call origins cfg section.key [value]             # read / set one key through the mod
quiver lab shot origins out.png --settle 2
quiver lab logs origins                    # run folder: pharos.log is there
quiver lab kill origins && quiver lab down origins          # when done
```

Rules: pass `--source agent:<name>` to quiver commands (the tools/lab scripts use
`$QUIVER_SOURCE`, default `agent:pharos-lab`). Follow `quiver lab brief 3539`: no pkill/pgrep -f,
poll real signals (`quiver lab wait`, `--wait`), `--settle` before screenshots, never touch the
user's real prefix or install, never sign in to stores or read credential files, never run Ubisoft
Connect. Don't change the user's lab limits, Quiver settings, profiles or mods, or other sessions'
instances (Alan Wake agents use the lab too: check `quiver lab host` before heavy runs).

The instance `origins` runs **1280x720@60**; with a real clock it has a 30 fps cap (Pharos
`[reflex] fps_limit=30` from the `lab` graphics profile; the game's own MaxFPS doesn't hold).
`tools/lab/launch` defaults to the virtual clock (`virtual:62.5`, verified live with Pharos's
hooks: DLSS/stereo run, pause/step stills are exact) and lifts the cap under it; use
`--clock real` for performance work, and `display=1920x1080@60 graphics=measure` (see
ENGINE_NOTES, Tools) under `quiver lab gpu` for stereo/performance numbers. `tools/lab/setup`
re-applies the instance config. Story saves are lab fixtures (`quiver lab fixture list origins`).

## Conventions

- Addresses in notes and code are RVAs of ACOrigins.exe v1.62; code checks vtables / signatures
  before using them and disables the feature on a mismatch.
- Every claim in `docs/` says how it was established (static, live, measured).
- Features are inert when their config is off; lab code is inert outside the lab.
- A change that adds, ships or breaks a feature, or renames an option, updates `features/matrix.toml` in the
  same merge (then run `scripts/features`). Idle time takes the top item of `scripts/features --next`: the
  backlog's best item that needs nobody. The coordinator marks it `doing` on master when handing it out.
  For a game without a mod, what files or public sources say is `paper`; `native` needs the lab run that showed it.
- A Quiver option that two ports have is described once, in `dist/options/catalogue.toml` (key, name, help,
  range, page, level); a port's file lists it in `has` and may differ only with a `why`. Run
  `scripts/options --check`. Never rename a key or value people saved without `renamed_from` or an alias.
