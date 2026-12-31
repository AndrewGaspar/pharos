# Black Flag Resynced in 3D: performance research plan

*Written 30 December 2026. Nothing in the "To do" parts has been run.*

This is a playbook for somebody who knows nothing of the work so far. The mod is **Sternlight** (`d3d12.dll`), which draws the
game a second time for the right eye. The game then runs at 20 to 41 real frames a second at 3840x2160 on an RTX 5090. The person
who plays wants more. There are three ways to get it, and this plan covers all of them:

- **Track A, settings:** which graphics settings buy frames in 3D, and which don't.
- **Track B, duplicated work:** what the card does twice although both eyes could share one result. The person suspects that there is a lot
  of it. The measurements below point the same way, but nobody has timed the game's passes yet.

- **Track C, half-width eyes:** each eye is drawn 3840 pixels wide and then squeezed to 1920, because the display gives each eye half its columns. Half of the
  pixels drawn, upscaled and generated are thrown away.

Do them in this order: C1 (five minutes), A1 and B1 (one game start each), then decide. **Don't build anything for track B before B1 has numbers.**

Every number you write down says how it was got: *measured*, *calculated*, *estimated* or *inferred*. That is the rule in all of `docs/`.

## 1. Rules that stop you

Read `CLAUDE.md` first, then `quiver lab brief 66088`. In addition:

1. **Nobody may be playing** on the laptop (`framework`), the desktop (`rayblaster`) or the Steam Deck. Check right before each start:
   `~/.cache/ac-dlss-scratch/free-to-launch` must exit 0. If somebody starts to play, take the lab down at once.
2. **Only the lab copy.** The instance is `resynced` on rayblaster. `net=quiver-only` before every launch, never another network.
   Never start, change or read the memory of the person's own game, and don't touch its files, profiles or real saves. Never run a save sync, merge or restore.
3. **The game counts activations.** At the first refused activation, "ExceededActivations", sign-in page, store page or licence message: stop,
   no second try, no other Ubisoft game either, and tell the person. Never work around copy protection. Plan for at most **four starts a day**, though 13 to 14 in one day have gone through.
4. **The card can hang.** Stop everything at the first Xid in the kernel's log, "DX12 Error" box, lost device, or 20 s without a new line in the mod's
   log. Save the logs, start nothing else, and tell the person. Don't reboot the machine.
5. **Don't change** the Proton build (GE-Proton11-12), the prefix, `PROTON_NO_NTSYNC=1`, the CPU topology or the driver. Other settings would make a new activation likely and the numbers useless.
6. **A new DLL runs in the game only after** the offline tests: `tools/lab/eyes-test` whole in software, then `GPU=amd` on the laptop, then the
   load test on the RTX 5090 (`GPU=nvidia tools/lab/eyes-test load`). Tracks A and C1 need no new DLL; B1 does.
7. **Don't write the running `sternlight.ini` by hand.** The harness replaces it in one move (`push`).
8. **The repository is public.** No saves, account names, dumps, shader listings, captures or raw logs in it. Pictures of the game are fine if no account name shows.
9. Pass `--source agent:<your name>` to every `quiver` command. Another session may own an instance: look at `quiver lab list` before `down` or `kill`.
10. Results are proposals. **Don't change the person's settings** and don't install a mod version without asking.

The person has allowed lab starts and load tests in general (30 December 2026). Ask again if anything here is unclear, or after any stop under 3 or 4.

## 2. What is known

All on rayblaster: RTX 5090, driver 620.85, shown at 3840x2160 half side by side, each eye drawn at the full 3840x2160.
"Real" frames are drawn pairs, one picture for each eye.

### In the lab, standing still in Gibara's harbour (measured, r41, r42, r44)

DLSS Quality. r44 is today's DLL (40e70ba2, dev.15) with nothing shared between the eyes; r41 and r42 are dev.14 (4a3781b1).

| Case | Real a second | ms a pair | Card's load | The same spot without 3D |
|---|---|---|---|---|
| Ray tracing off (r44) | 42.1 | 23.8 | 85 % | 85.0 |
| Ray tracing Standard (r44) | 38.6 | 25.9 | 86 % | 73.4 |
| Ray tracing off, no frame generation, six readings (r41, r42) | 40.2 to 40.5 | 24.7 to 24.9 | 80 to 88 % | |
| The same with 2x (r41, r42) | 37.2 to 37.3 | 26.8 to 26.9 | 85 to 86 % | |

The busiest thread of the game took 37 to 40 % of a core, all threads together about four cores.

### While the person played (measured, 30 December, from the mod's log; places differ, so compare with care)

| Output, DLSS | Ray tracing | Frame generation | Real a second | ms |
|---|---|---|---|---|
| 1600x900, Quality | off | 4x | 40.9 | held back by the display's 165 Hz limit |
| 1600x900, Quality | Extended | 4x | 28 | |
| 3840x2160, Quality | on | 6x | 21.2 | 47.2 |
| 3840x2160, lowest step | on | 6x | 25.7 | 38.7 |
| 3840x2160, Quality | off | 6x | 23.3 | 42.8 |
| 3840x2160, Quality | off | 3x | 27.5 | 36.2 |

Frame generation itself takes about 4.6 ms on the card at 4x and 7.0 to 7.3 ms at 6x.

### What follows

- **The place matters as much as any setting.** The lab's settings and the person's are the same in all 22 quality values (compared), yet the lab spot runs at 42 and play often
  at 20 to 30. In one evening's play at 4x, the rate went from 20 to 41 as the person moved about. Frame generation explains only 4 to 7 ms of that. So **a result from the light harbour spot alone is worth little.**
- **Render resolution matters little in a light scene.** About 8.7 of 10.0 ms in 2D don't depend on it (calculated from two DLSS steps, photo mode). In play, with ray tracing and 6x, the step from Quality to the lowest
  saved 8.5 of 47.2 ms (one reading each), so it matters more there.
- **3D costs a whole second frame:** a pair takes 1.93 to 1.96 times as long as one picture in photo mode (measured, r20 and r22), 1.9 with ray tracing and 2.0 without in the harbour (r44).
- **Ray tracing cost about 10 %** in both comparisons at 4K Quality. The 1600x900 pair above suggests more at Extended, but it isn't the same place.
- **The card is the main limit, with gaps.** At 1080p it was busy 84 % of the time. Filling every gap would have given 74 pairs instead of 62 (calculated, r23).
  Its power is low (240 to 350 of 575 W) at full clock. That fits culling, geometry and many small passes waiting for each other, not pixel shading (inferred).

### Mistakes already made here

- Comparing two rates from different places, and calling the difference the setting's.
- Reading a rate that the display limit held down. The log line says so: "the game was held for N ms a frame". Only 0.00 counts.
- Reading "pictures a second" as real frames. Use the number "of them drawn".
- Forgetting that the lowest DLSS step also lowers DLSS's **output** to 2688x1512 (70 %; Balanced 80 %). It is softer for two reasons.
- Guessing. "Ray tracing halves the frame rate" was said before it was measured, and it was wrong.

## 3. Tools

The lab harness is **not in the repository**, because it holds private notes and pictures. It is on the laptop in `~/.cache/ac-dlss-scratch/newgames/`:

| Path | What |
|---|---|
| `NOTES.md`, `eyes/PLAN.md`, `p7/ORDER.txt` | history and the harness's own instructions |
| `p7/self/here` | on the laptop: `check`, `pack`, `put`, `go`, `read`, `fetch` for a run named by `START=` |
| `p7/self/run`, `p7/self/seq/*` | what runs on rayblaster by itself, and the sequences |
| `p7/self/seq/costs` | **track A nearly ready:** base, 2x, 4x, DLSS Performance, then each quality setting down and measured |
| `p7/p7.sh` | the single steps. Important here: `gauge`, `level`, `rtset`, `mode`, `flatrate`, `gen`, `pair` |
| `p7/fake/self29` | a rehearsal against a stand-in for the game, without the card |
| `eyes/rNN/` | one folder per start: orders in, results out (`costs.tsv`, `levels/`, `steps.txt`, `gpu.csv`) |
| `slot/guard-here`, `slot/guard-there` | take the game down at an Xid, low memory, or if somebody plays |

If the folder is missing, stop and ask. Don't rebuild it from this text.

What the steps give you:

- `gauge NAME SECONDS`: one line in `costs.tsv` with pairs a second, ms, the card's load, clock, power and memory, and the game's threads.
- `level NAME ROW:-2 …`: lowers rows on the game's Scalability page, applies, and reads **from the game's own ini** which key changed and whether it needs a restart. Known rows: 4 character, 5 hair, 6 post effects,
  7 particles, 8 water, 10 loading distance, 12 micropolygons, 13 screen space, 14 lights, 15 shadows, 16 clouds, 17 fog. Row 11 is probably drawing distance; the ini will say.
  Allowed today are 4 to 8 and 11 to 20. A value **wraps round** at its end, so a step too many shows as a jump up.
- `flatrate NAME SECONDS`: the rate at the same spot with 3D off, then 3D on again.

### Before the first start

`costs` was written for r32 and an older DLL, was never run in the game, and no rehearsal of it was found. Use a **new name, r46**, and:

1. Read `p7.sh`, `run`, `here` and `seq/costs` whole. They are dense, and they act on names: the lists of runs in `here pack` and in `p7.sh` (line 85) end at r45, so add r46.
   `GROUPS_OK` gives dev.15's groups only to names that match `r4[05]`, so add r46 there too, or `solids`, `blur` and `clusters` are missing.
2. Make `eyes/r46/` after the model of `eyes/r44/` (inputs only): `build` (the folder `sternlight-0.1.0-dev.15/files`), `size` (3840x2160), `person-save-ok`, `quit-ok`, `after-*-ok` as `check` asks for them, `start-keys`.
   In `start-keys`: `report=64 tracing=1`. **Leave `share=` out**, so that the shipped `streaming,plants` applies; r44 had it empty on purpose. Compare the resulting ini with the shipped one, and explain every difference.
3. The files named `go`, `…-ok` and `distance-ok` were a coordinator's approvals. You write them now, each only when its condition is true, with the date and your name. They are a checklist, not a formality.
4. Keep a copy of every harness file before you change it (`p7.sh.before-r46`).
5. Rehearse with `p7/fake/self29 plain costs` until it ends clean; it needs a case for r46. Then `START=r46 p7/self/here check costs` until nothing is missing. Then `pack`, `put`, `go`, `read`, `fetch`.

A start ends by itself after 18 minutes, and it turns home at minute 13. Plan the parts so that the important ones come first.

## 4. Track A: settings

### Places

| | Place | How | Why |
|---|---|---|---|
| P1 | Gibara's harbour, `ManualSave02` | a copy of the person's save is already in the lab | light scene; ties in with r41 to r44 |
| P2 | a heavy place: town or jungle, under 28 real frames | from P1, walk or turn the camera and `gauge` a few views; or a newer copy of the person's save | where the frames are missing |
| P3 | the ship at sea, sails up | the lab's own save | water, weather, rigging |

Find P2 first. **P2 decides, P1 and P3 only confirm.** Copies of saves are allowed (read-only, after the game has quit, checksums before and after, never into the repository).

### How to measure

- Stand still in the same view: the pause menu keeps the world drawn behind it. Check with P1 once that the rate there equals that of the open world (within 2 %); if not, measure in the world.
- Frame generation off, 3D on, ray tracing off, DLSS Quality, unless the row says otherwise.
- After each change wait 10 s, then measure 20 s.
- **Base, change, base again** for each setting. If the two bases differ by more than 1.5 %, throw the reading away. If time is short, chain the changes as `costs` does, but measure the base at the start, in the middle and at the end.
- A difference under 2 % is "nothing measurable". Repeat the best five settings in a second start before you recommend them.
- One pair of pictures per setting, so that the loss can be judged, and `gauge`'s own picture to prove that the view is the same.
- Note the card's clock. A reading with a clock more than 2 % lower doesn't count.

### A1: one setting at a time (one start, at P2)

Current values are in brackets; the names are those of `[Scalability_Custom]` in `ACBlackFlag.ini`. Go two levels down, and for the winners also to the lowest.

| Order | Key | Guess, to be tested |
|---|---|---|
| 1 | `lighting_shadowquality` (6) | large: shadow maps are about a third of the draws, and are drawn for both eyes |
| 2 | `terrain_scatterdensity` (6) | large in jungle |
| 3 | `geometry_drawingdistance` (6) | large in town |
| 4 | `geometry_micropolygon` (3) | large: culling and geometry |
| 5 | `lighting_lightquality` (4), `lighting_screenspaceeffects` (4) | medium |
| 6 | `volumetriceffects_fogquality` (4), `volumetriceffects_cloudquality` (4) | medium |
| 7 | `character_hairstrands` (6), `character_quality` (6) | medium near people |
| 8 | `effects_waterquality` (5), `effects_particlequality` (6), `effects_posteffects` (2) | P3 rather than P2 |
| 9 | `terrain_quality` (6), `terrain_deformation` (2), `terrain_virtualtexture` (3), `geometry_loadingdistance` (6) | small |
| – | `textures_texturequality` (6) | memory, not time; skip |

### A2: the big switches (another start, P2, then P1)

1. Ray tracing off, Standard, Extended; with it on, `raytracing_giquality` and `raytracing_bvhquality` one level down each. These rows aren't allowed in `level` yet; `rtset` knows only off and Standard.
2. DLSS Quality, Balanced, Performance. Give the render size **and** DLSS's output size from the log.
3. 3D off against on (`flatrate`), at base and with the best settings from A1. This gives the second eye's cost in a heavy place, which nobody has measured.
4. Frame generation off, 2x, 3x, 4x, 6x: real rate, shown rate, "held" time. `gen` knows only up to 4 today. The rule in it stays: 2x first, clean kernel log, then more.

### A3: presets (another start)

Put together two sets and measure them as a whole, because gains don't add up:

- **Sharp:** only settings whose loss can't be seen in the pictures.
- **Fast:** at least 40 real frames at P2 without frame generation, with the smallest loss that reaches it. If it can't be reached, say how close it comes.

With 3x to 4x generation, 40 real frames fill the display's 165 Hz. Give the person both sets as a table: the menu's names, from, to, gain in ms, what one sees.

## 5. Track B: work done twice

**What the design does today.** Each of the game's command lists is recorded twice, and the right eye's copy writes to resources of its own. So everything is drawn and computed twice, except what is shared already:

| Shared already | State |
|---|---|
| The ray tracing's top acceleration structure (built once, both eyes trace it) | shipped |
| Streaming of fine geometry, layout of plants (`share=streaming,plants`) | shipped, for correct pictures, not for speed |
| Splash particles (`share=splashes`), automatic exposure (`share=exposure`) | built, not shipped. Read their history in STEREO_PLAN.md first |

**What could be shared** (design and evidence: [STEREO_PLAN.md](STEREO_PLAN.md), "Sharing work between the eyes"):

| | Work | Same for both eyes? | Could save | Basis |
|---|---|---|---|---|
| 1 | Shadow maps (sun, fog, lamps) | yes, exactly: the lights' own cameras | 0.8 to 1.0 ms | estimated from Mirage, where it was 10 % of a frame |
| 2 | Culling for those shadow views | yes, but it shares scratch buffers with the main view's culling | unknown | |
| 3 | Cube maps; sky tables, ocean waves, wind, terrain marks | yes, except four passes that read the eye's place | 0.2 to 0.7 ms | estimated from Mirage |
| 4 | Skinning | nearly; needs row 65 left alone in one shader | small | static |
| 5 | Culling of the main view | not exactly. One pass for a view that covers both eyes is an idea, not a design. Things hidden from the left eye only must still reach the right one | unknown, perhaps the largest | idea |
| 6 | Volumetric fog, clouds, light probes | nearly, for far things only | unknown | idea; clouds have hardly any difference between the eyes |
| 7 | Ray traced light, reused from the left eye by moving pixels across | nearly; edges and shiny things differ | at most the right eye's share of the 2 to 3 ms that ray tracing costs in all | STEREO_PLAN.md, "Sharing ray-traced lighting between the eyes" |
| – | Drawing the visible picture, its shading, DLSS | **no** | – | each eye needs its own; a rendered second eye is the person's fixed wish, not one made from depth |

Rows 1 to 4 add up to perhaps 1 to 1.7 ms of 19.7 (estimated). That is worth having, but it is no doubling. **If B1 shows large costs in rows 5 and 6, those become the interesting ones.**

### B1: time every pass (one start; a DLL to build, no new code expected)

The view build (`cmake --build build --target anvil12-view`) can write the card's time for each pass: `[times]`, [ANVIL12_VIEW.md](ANVIL12_VIEW.md), "GPU time per pass". It has only one eye, and that is enough: what one eye costs, the other costs again.
It was tested offline and on a stand-in, never in this game.

1. Build it and run `tools/lab/probe-test` (software, then a card). It is a DLL that hasn't run in this form, so rule 6 applies. Keep `[shift]` and `[steps]` off: the one start with the GPU marks of `[steps]` on lost its device (r13; whether the marks caused it isn't known).
2. Start at P2 with the same settings as A1's base, 3840x2160, DLSS Quality. Write `3` into `probe-times` with ray tracing off, then again with Standard. Do the same at P1 if time allows.
3. Read with `tools/lab/probe-report --times FILE --names NAMES.tsv`. The names come from the shader bank; how it was made is in [ANVIL12_PROBE.md](ANVIL12_PROBE.md).
4. **Check the table before you believe it.** Each cycle measures without stamps, with few and with all. If the frame time changes by more than 5 % between them, say so and use only the order, not the values. Stamps also hide overlap: work that ran side by side counts for the earlier pass.
5. Sum up by group: shadow drawing, shadow culling, main culling, visibility and G-buffer, lighting, ray tracing (trace, light, denoise), fog and clouds, water, hair, particles, sky and cubes, skinning, post effects, DLSS, the rest, idle.
6. Mark each group **same**, **nearly same** or **different** for the two eyes. Use the list of independent passes in STEREO_PLAN.md. A pass counts as "same" only if nothing it reads depends on the camera, directly or through another pass. When unsure: different.

**The result that is wanted** is one table: group, ms for one eye, same / nearly / different, ms that sharing could save at most.

### B2: decide

| If B1 says | Then |
|---|---|
| shadow maps with their culling take 1 ms or more | build `share=shadows` as designed: right list leaves the drawing out, the finished map is copied (0.1 to 0.3 ms, calculated) |
| main culling takes 2 ms or more | write a design for one culling for both eyes, and have it reviewed before any code |
| ray tracing's `RTGI_Worldspace` takes 1.5 ms or more for one eye | write down whether the left eye's rays can answer the right one's. Below that, close the question |
| all "same" groups together take less than 1 ms | say so and stop here. The frames are then in the settings |
| the card is idle more than 15 % of the frame | look at the waiting first: which queue waits for which. Less work on the card doesn't fill gaps |

### B3: build (only after B2, one step at a time)

- A branch, never master. Each step has its own word in `[eyes] share=`, live, **off by default**.
- First only compare: `share_check=1` (designed, not built) draws both and counts the texels that differ. A map with a difference is never shared. The first game start uses nothing else.
- Anything unexpected while running turns that share off for the rest of the run, with one line in the log.
- Tests in `tools/lab/eyes-test`, with cases that **must fail**: a map drawn with the main camera, a missing copy, copies in the wrong order.
- It is kept if both eyes look as before, there is no Xid, and a pair is **at least 2 % faster at P2**. Otherwise write down the number and take it out again.

## 6. Track C: half-width eyes

The person has decided this for all games: on a display that shows half side by side at 4K, each eye is drawn at **1920x2160**. Origins does it already (`[stereo] eye_size=auto`, [STEREO.md](STEREO.md), "Half width for each eye"). Sternlight doesn't.

What it could save: at Quality the game would draw 1280x1440 instead of 2560x1440 for each eye, and DLSS and frame generation would handle half the pixels. If time followed the drawn pixels
as in the two readings from play, that would be about **6 of 47 ms** (calculated from one reading each, so a rough guess), and frame generation should get cheaper on top. Sharpness across the picture must not suffer visibly, since the display shows no more columns anyway.

- **C1, one short start** (nothing to build): does the game's view keep its shape when its picture is 1920x2160 in a window of 3840x2160? Or does it show a tall, narrow slice of the world? The sequence `shape` was written for this (r34, prepared, never run). It takes 3D and frame generation off,
  goes through menu, world and pause, and writes down every size. The same steps as for r46 apply to its name and its DLL.
- **If the view follows the window** (wide view, squeezed picture): the game can do it by its own setting. Then try it with 3D on, and compare rate and pictures with today's at P1 and P2.
- **If it follows the picture** (narrow view): the mod has to correct the projection. Write down what was seen and stop; Origins's way (`src/stereo/eye_width.cpp`) is for Direct3D 11 and can't be copied over as it is.
- Look at the menus, the map and text in both cases: they are drawn into the same picture and may come out squeezed or blurred.
- `features/matrix.toml` has a line for this ("does its view follow the window when the picture is 1920x2160?"). Update it with the answer.

## 7. What to hand in

1. A section "Results" at the end of this file: date, place, DLL (first eight digits of its SHA-256), game version, driver, and the tables. Failed and discarded readings go in too, with the reason.

   | Place | Setting, from → to | ms base | ms changed | ms base again | Gain ms | Gain % | What one sees |
   |---|---|---|---|---|---|---|---|

2. The two presets from A3, B1's table by group, and one paragraph: which three things gain the most, and for what loss.
3. Corrections of section 2 where your numbers disagree. Don't leave both standing.
4. If a feature or an option changes: `features/matrix.toml`, `scripts/features --check` and `scripts/options --check`.
5. A commit on a branch. Before you push, search the change for account names, home folders of others, tokens and raw logs.
6. The lab as you found it: 3D off, game down, `quiver lab down resynced`, the clone's ini and saves back (`finish` does it; check that it says so).

If you run out of time: C1, A1 at P2, and B1 are worth more than everything else together.
