# Aegis and Bifrost

Aegis is the Odyssey D3D11 port. Bifrost is the Valhalla D3D12 port. Both have installable Quiver development builds and have been tested in disposable instances. Pharos remains the Origins release.

## Build and run

Use the Pharos build prerequisites and pass the directory containing the installed game's shader bank. The packager reads that bank and writes a signature table beside the proxy. Regenerate the table after a game update. The package contains no game shader bytecode.

```sh
scripts/package-port odyssey "/path/to/Assassin's Creed Odyssey"
scripts/package-port valhalla "/path/to/Assassin's Creed Valhalla"

quiver lab edit aegis dll.d3d11=n,b env.PROTON_ENABLE_NVAPI=1 env.DXVK_ENABLE_NVAPI=1
quiver lab edit bifrost dll.d3d12=n,b env.PROTON_ENABLE_NVAPI=1 env.VKD3D_CONFIG=descriptor_heap
quiver lab up aegis
quiver lab launch aegis --mod build/ports/aegis/mod --wait frame
quiver lab up bifrost
quiver lab launch bifrost --mod build/ports/bifrost/mod --wait frame
```

For Quiver’s normal launcher, the packager also writes `build/ports/aegis/package` and `build/ports/bifrost/package`. Install the desired folder with `quiver mods 5059 install build/ports/aegis/package` or `quiver mods 13504 install build/ports/bifrost/package`. Each package declares its Wine DLL overrides, NVAPI settings and Options page. Select the mod in a profile to play with it.

These commands assume Odyssey and Valhalla instances named `aegis` and `bifrost`. Each run writes `aegis.log` or `bifrost.log` in the Quiver run directory. Use separate launches for frame generation and stereo, as with Pharos.

Installed profiles use the port name for SR and frame generation and append `Stereo` for SR and stereo. For example, launch with `quiver play 5059 --profile "Aegis Stereo"` or `quiver play 13504 --profile "Bifrost Stereo"`.

### Startup artwork

Aegis 0.1.0-dev.5 and Bifrost 0.1.0-dev.4 use the **Stereo rendering** setting
for the startup artwork as well as the game. **Off** shows the game's original
image. **Detect stereo display** checks the artwork window's own display.
**On** packs the two views into the original window, with **Swap left and right
eyes** applied. The splash uses half-width side by side with either gameplay
packing. Quiver's **Skip intro videos** fix controls the movies independently.

Odyssey places the warrior and carried weapons in front of the ships and the
distant landscape. Valhalla places the double axe in front of the carved medallion
and preserves the soft transparency around the original artwork.

On a private HypXRland stereo output, both eye orders matched the expected
Odyssey pixels in the native window. Valhalla's partially transparent edge
pixels also matched in the native window, and the stereo image remained
correct after the compositor resized it.
In the retail Valhalla launch, both the packed and original splash matched the
expected artwork, including translucent edges. The title accepted input in both modes.

### Skip intro videos

Each game has a separate Quiver fix for its startup logos and localized notices. Install it from the repository root with `quiver mods 5059 install dist/ports/odyssey-skip-intros` or `quiver mods 13504 install dist/ports/valhalla-skip-intros`. Add **Skip intro videos** to the profiles where you want it. Quiver hides the listed movies for that launch. Remove the fix from a profile to play the intros again.

In English-language lab launches, Odyssey reached the first visible “Press any key” prompt in 58 seconds with the five startup movies and 22 seconds with them hidden (r27–28). Valhalla reached its prompt in 59 and 18 seconds respectively (r47–48, six movies). Both recipes cover the 17 installed localizations.

## Aegis • Odyssey

Aegis 0.1.0-dev.6 supplies HDR10 input to DLSS Frame Generation when Odyssey outputs HDR. When Odyssey switches to a linear FP16 scRGB backbuffer, Aegis converts the scene to PQ before interpolation and converts each generated frame back to scRGB for presentation. The game’s real frames retain their original color. In an RTX 5090 lab capture of Odyssey’s main menu at 1280×720, the same highlights peaked at 399 nits in the real frame on both builds. The generated peak was 80 nits on dev.5 and 398 nits on dev.6. Among pixels above 100 nits in the real image, median generated brightness rose from 47% to 99.7% of the corresponding real pixel.

Some fine moving edges still double on dev.6. A 3× HDR pan across a coastal scaffold showed faint copies of twigs against the sky and a smear where the character’s shield uncovered the background. The test used DLSS Quality (854×480 to 1280×720) and captured the two consecutive real frames, each generated frame, and the motion and depth submitted to DLSS-G. Of 6,312 tracked corner observations, 99.8% landed within 0.11 of their expected fraction of the interval. A 4× walking test found that 1.8% of 1,380 measured outlines widened by more than two output pixels. An experimental 3×3 nearest-depth selection gave more accurate input vectors along silhouettes, but increased the 90th-percentile normalized image error from 0.263 to 0.282 on 1,540 matched depth-boundary observations in a 4× pan. The released build supplies Odyssey’s undilated motion field.

The main Aegis build runs the Pharos D3D11 rendering path with Odyssey's texture slots, constant-buffer ranges, projection layout, config file and game settings path. Its default `aegis.ini` enables DLSS SR and 2× FG. To run stereo, set `[stereo] mode=sbs` before launch. The compositor and per-eye temporal histories use the same scene twice per simulation step. Aegis uses Odyssey’s icon controllers to read the world positions of tracked targets.

Aegis 0.1.0-dev.8 adds phone play in the Discovery Tour (live in the lab, rayblaster run r21 of `aegis-markers`, all checks passed): the screen is reported to the phone as touch contexts and the touch layout is sent at start (docs/TOUCH.md), the game follows the phone's shape ("Touch: full screen on a phone"; landscape only for now, portrait is banded), and a tap on the ground walks there ("Tap to walk (phone)").

Aegis 0.1.0-dev.7 carries the two fixes below: stereo at about half the mono frame rate, and Discovery Tour icons, aimed-marker brackets and distance labels at their targets' depth.

Stereo in Aegis dev.6 ran at about a fifth of the mono frame rate (26 against 133 fps in the user's laptop benchmark). The depth cursor checked every indirect draw under a contended lock, and the immediate context's per-eye camera constants were GPU copies between draws. Both are fixed in the shared renderer. On an RTX 5090 at 1280×720, stereo now reaches 0.45 of the mono frame rate, up from 0.25. docs/STEREO.md (Performance) has the measurements.

Odyssey's temporal pass binds color at t85, packed motion at t86, linear depth at t87, the responsive mask at t88, and history at t89–90. The depth converter's second R32F target carries device depth. The CPU upload mirror reads the original b6 jitter during command recording. The motion shader uses the current camera in b2 and previous object projection in b4. The full-frame DLSS evaluation runs once at the geometry draw and the game still writes its own geometry, sky and dither histories. The UI compositor then samples the DLSS reconstruction underneath the HUD.

On the RTX 5070 Laptop, the 66.7% benchmark rendered at 854×480 and presented at 1280×720. Run r10 saw eight jitter positions and one SR evaluation and compositor substitution per rendered frame. The engine camera moved through the benchmark and 2× FG sustained about 30 rendered plus 30 generated frames per second. In verification sample 45, moving pixels differed by 14.16/255 between the real neighbors and the generated image differed from each by 9.71 and 9.70. The 4× benchmark in r13 sustained 15 rendered plus 45 generated frames per second at 60 Hz. Its moving-scene verification sample 75 measured differences of 22.03 and 21.79/255 from the neighboring real images. Run r23 sustained 10 rendered plus 50 generated frames per second at 6×, with zero failed or dropped frames in the measured interval. Its generated sample 89 differed from the adjacent real frames by 15.32 and 15.69/255 while the real frames differed by 20.35/255. Stereo run r11 reconstructed each eye independently. On the market approach, 275 of 300 presents used a fresh stereo pair and 25 held the preceding pair. The foreground floor and distant hill differed in horizontal disparity. In r12, preserving the flat HUD camera reduced the measured binocular offset of the main-menu controls and the benchmark hint text to zero pixels.

With `[stereo] cursor=depth`, the mouse follows Odyssey’s Windows client pointer. The left stick uses the position of its separately drawn map ring. Run r17 placed the mouse at x=783 on the map and the reconstructed eye centres at 776.7 and 789.3. Main-menu controls and their cursor had zero disparity. In r18, both projected positions of the gamepad sprite were captured before substitution. Their midpoint was (640,360), and the cursor landed at x=633.7 and 646.3 over terrain approximately 4.93 km from the map camera.

Ikaros’s scanning ring samples the centre ray from the game depth buffer. With marker correction disabled its centre was x=319.75 in both 640-pixel half images. With the correction enabled over a distant ridge, the centres were x=314.5 and x=325.5. The compass and button hints use their original projections. The green tracked-location icon is a separate draw. Run r19 measured an unobstructed target at 182.5 m with terrain at 187.2 m. The icon chose the target. A different target was at 200.0 m behind geometry 2.19 m away and the icon chose 2.18 m. Their native billboard depths were 5.8–5.9 m.

#### Discovery Tour icons, the aimed marker and its label

Odyssey draws tracked icons with two cameras. Frame traces in the rayblaster lab (instance `aegis-markers`, runs r1, r4 and r7) identified the draws by the camera bound to each one. Hiding draws in the right eye only (r3 and r4) identified what each draw shows.

- **The scene camera** draws the tour-station banners (128×128 BC7 atlas), the tracked location icons (64×64 BC7 atlas with a 128×128 BC1 mask), the set marker and the brackets around the aimed icon (64×64 BC3). Their distance labels use a separate font shader pair (VS `ec4421bb`, PS `397fb1a1`). Each label is drawn directly after its icon batch. Odyssey places these billboards about 2.2–2.4 m from the camera (the marker shader's readback of native depth in r6 and r7). Before this change only the location-icon atlas was corrected. The banners, brackets, set marker and labels kept their native depth.
- **The flat HUD camera** draws icons of some nearby tracked things, such as the Discovery Tour horse (sprite VS `c2d0ef4d`), off-screen pointers, their distance labels (font VS `09703824` and `d0a1f529`, PS `6c582fcd`), the compass, the tour panel and the control hints. All of these were at zero disparity.

All scene-camera icons now use the shared target matching (`MarkerRole::Ordinary`, `Bracket` or `Logo`). Labels take the depth chosen for the icon batch before them (`Label`). On the HUD camera, an icon or label moves only when it lines up with a visible tracked target (marker shader modes 4 and 5). It takes that target's depth, or the depth of the first surface in front of the target. The compass band, the top-left tour panel and the bottom control hints are excluded. Odyssey's icons float about 2.2 m above a tour station's position. Its allowance for the height of an icon above its target is therefore 3 m, compared with 2 m for Origins. In busy areas, the icon controllers report more than the shader's 192 positions (r6). The marker pass keeps the nearest 192.

Measurements used side-by-side output at 1280×720 (640-pixel eye images), 32.5 mm per eye and 4 m convergence. Disparities are right-eye minus left-eye positions in half-image pixels, from block matching of the same patch. The before runs used the previous marker code.

| Discovery Tour (rayblaster, RTX 5090) | Before (r8) | After (r9) | Scene at the target |
| --- | --- | --- | --- |
| Tour-station banner, 10 m away on foot | −4.80 | +4.07 | +4.19 (r8), +4.07 (r9) |
| Horse icon on screen | — | +3.96 and +3.80 | +4.09 and +3.73 |
| Ikaros: brackets around the aimed marker | +6 | +11 | +10.8 |
| Ikaros: aimed marker's distance label | +6 | +11 | +10.8 |
| Compass, tour panel text, compass distance | 0 | 0 | — |

In r4, before the change, the label of an aimed location icon 373 m away measured +6 pixels. Its icon measured +10.85 and the terrain +10.84. Setting separation to zero reduced every difference to zero. In r9 the station's golden ground ring measured +3.82, between the adjacent ground at +3.55 and +4.12. It is scene geometry and the marker shader does not draw it.

Off-screen pointers stay on the HUD plane. In r6 and r7, matching pointers by their bearing from the screen centre paired the horse's pointer with an unrelated target 1.4 km away. The horse was 6–8 m from the camera. Where Odyssey places pointers for targets behind the camera is unknown. A pointer needs its own target before it can be placed in depth.

Odyssey’s story bow renders its two spread bars and centre dot separately. In r21, hiding the three draws individually removed the right bar, left bar and dot. In r22 Kassandra aimed at the coastal rocks with the Atlantis shortcut loadout. The centre moved from x=320 in both eyes to x=317.5 and x=322.5, and both bars acquired the same five-pixel disparity. The sight keeps the spread authored by the game as the bow is drawn.

Run r24 rendered the Akropolis Discovery Tour with 1280×720 eyes in a 2560×720 swapchain. Three successive 300-frame samples during gameplay contained 300 fresh eye pairs apiece. The first station’s *Learn More* screen uses an immutable 1920×1080 BC7 photograph followed by the caption and button legend on the same UI camera. In r24 all were at screen depth. In r25 the heading, body and controls measured four pixels of crossed disparity between half-images. The photograph measured zero, including its upper-right edge. The viewer preserves the photograph’s full frame and the native vertical bounds of the scrolling text.

#### Tap to walk (phone)

`[touch] walk_to = on` (the default; Options page **Odyssey**, *Tap to walk*) answers the phone's `{"action": "dt.walk_to", "at": "point"}` (and the layout's older `dt.walk_here`) in the Discovery Tour world, as Quiver design/TOUCH-SDK.md §9.3 asks. `src/world/walk_to.cpp` has the code. Runs r10–r14 used the rayblaster instance `aegis-markers` at 1280×720 with DLSS Quality (854×480 render), a real clock and a 30 fps cap.

- **The ground under the tap.** The tap's point of the video is a point of the engine's render-size depth. An 11×11 patch is copied to a staging texture and read back a frame or two later, and unprojected with the camera that the TAA pass's constants held for that depth (PassParams.viewToWorld and ClipXYZToViewPos). Each sample takes the farthest depth of its 3×3 pixels. Odyssey fades geometry near the camera with a dither pattern that is in the depth buffer. In r13 a tap through the tour's guide column hit it 1.56 m from the camera. A cross of samples 4 (else 2) pixels out gives the surface's slope (live, r11: 1.4° on the flat street, 76–89° on bodies and walls). The sky, taps more than 150 m away and hits within 2 m of the camera are refused.
- **Steep hits interact.** A surface steeper than 45° within 12 m (a person, an object, a door) is walked up to, and E is pressed on arrival (1.6 m). One closer than 2.1 m to the player is refused. In r12, taps on the eagle on Kassandra's arm and on the horse beside her mounted the horse. Beyond 12 m, a surface steeper than 70° is refused as a wall. Less steep hits are walked to: the 2–4 pixel cross is coarse at a distance, and stairs measured 48° at 29 m in r19. In r20 a tap on a potter 8.3 m away walked to 0.95 m from the hit and pressed E. Ordinary Discovery Tour NPCs have no interaction, so nothing happened.
- **Icons.** A tap matches a tracked icon when it is within 5% of the frame's height of the icon's screen segment, from its place up to 3 m above it. The match reuses stereo's icon controllers, now collected in mono too (`marker_targets_also`). Controllers report the place on the ground, a tour station's at its ring, and the game draws the diamond about 2.5 m higher (r17). The match walks to the place and interacts. In r18 a tap on the next station's diamond walked 12.4 m to it in 2.5 s. Odyssey starts a station itself when the player steps into its ring. In r18 an E sent at that moment would land on the narration's Learn More, so E now waits 0.6 s and is sent only if the camera is still with the player.
- **The player.** Odyssey 1.5.6's Entity has the Origins layout (vtable `0x417ab98` at +0, world matrix rows from +0x20, position at +0x50). A memory search in r11 found the player's transform. It searched the world-matrix copies near the camera and kept the one inside an Entity. A two-level reverse pointer scan then gave five static chains. `[[base + 0x59ea880] + 0x8]` resolved the player in r12–r14 (three launches). The code tries all five and checks the vtable, an upright up row and w = 1.
- **Driving.** Odyssey loads `xinput1_4` and `xinput9_1_0` (live, r10). Aegis patches their `XInputGetState` and ordinal 100 with a jump to a filter. The filter takes the real pad state from a separately loaded `xinput1_3`. While walking, it reports the left stick toward the target in the camera's frame each frame (full deflection, falling to 0.45 inside 4 m). In r11 an injected 1.5 s forward stick moved the camera 6.2 m along its heading. The game polled 45 times in those 1.5 s. A window of 1.5 s with less than 0.3 m of progress presses A (jump/climb). Three such windows stop the walk.
- **The marker.** A gold beam 3.5 m tall with a pulsing 0.8 m ring is drawn on the target over the finished frame (after the HUD) with the frame's unjittered camera, until arrival. The beam is at least 4 pixels wide. It is not depth-tested, and it is not drawn in stereo.
- **Stopping.** Arrival is within 1 m on the ground plane (1.6 m for an interaction). Each of these stops a walk: a new tap retargets, WASD or arrow keys (GetAsyncKeyState), the pad's real left stick beyond 12000 counts, the camera more than 12 m from the player, no upscaler job in the last two frames, the player's position bit-identical for 10 frames and 0.5 s, 180 s, or the option turned off. The third-person camera stays about 4 m away. On the map it was 4977 m above her (r12), and a station's narration camera was 26 m away (r16). In r17 a walk down the yard's steps stopped this way when she entered a station's ring. The pause menu is drawn over a world that keeps rendering. In r19 a walk started under it stopped after 0.5 s as `the game is paused`. In that time the stick moved the menu's pad cursor to another item, but nothing was pressed. Taps are refused while any of these hold. When a touch layout reports its contexts, they must include `explore`.
- **Interacting.** E is sent with SendInput (scan code, 150 ms). The game reads the keyboard through DirectInput. In r11 an E sent this way opened the starting guide's dialogue.

Measured walks (r12–r20, rest position from `where` after the stick was released):

| Walk | Distance | Time to arrival | Rest distance from the target |
| --- | --- | --- | --- |
| Flat street | 4.1 m | 1.1 s | 0.51 m |
| Flat street | 19.3 m | 3.4 s | 0.73 m (ran 0.7 m past) |
| Behind the statue platform (stuck at 23.95 m, jumped onto it and went over) | 27.1 m | 7.6 s | 0.50 m |
| Mounted | 6.1 m | 1.5 s | 1.60 m (the horse ran past) |
| Through the tour's dithered guide column (r17) | 12.7 m | 2.4 s | 0.36 m |
| Next station, tapped on its diamond (r18) | 12.4 m | 2.5 s | 0.83 m at arrival |
| Up a flight of stairs, 2.8 m of climb (r19) | 25.4 m | 4.7 s | 1.55 m at arrival (interaction radius) |

In r12 a D key 0.6 s into a walk stopped it (`cancelled: keys`). So did the lab pad's left stick at 0.8 (`cancelled: stick`). Building entrances, water and cliffs are untested. A tap on an upper level seen from below at eye height reads as a wall. In r19 the street above the stairs, 44 m away, measured 89° and was refused. Steering is straight-line and has no pathfinding. A wall or a fence between the player and the target ends the walk as `stuck` unless the jump clears it. After an injected stick, the game shows pad button glyphs until the next keyboard or mouse input. In r11 the tour card's prompts read A and B. The pick needs the DLSS path's depth and camera. It has not been tested with `[upscaler] enabled=0`.

Lab verbs: `walk_to <x> <y>` (fractions of the frame, as a tap), `walk`, `walk_cancel`, `pick <x> <y>` (the ground only), `where` (player and camera), `icons`, `stick <x> <y> <ms>`, and `mem <memtool command>`. In the lab Aegis reports `in-world` or `menu` for `quiver lab wait`. `quiver touch action dt.walk_to --at X,Y --lab <instance>` reached the handler in r12. Run it on the instance's machine, because `--machine` answers "no instance".

For the original single-frame diagnostic, package `odyssey-probe` and launch with `build/ports/aegis-probe/mod` and lab environment `AEGIS_SR_CAPTURE=1`. Touch `capture-sr` in the current run directory during the benchmark to save the input, the centered-jitter reset frame, and the paired raw device depth. The main renderer uses the game's per-frame jitter and decoded motion.

#### Touch: full screen on a phone

A phone streams Odyssey at its own shape, about 19.5:9 in landscape and 9:19.5 in portrait (Quiver's design/TOUCH-SDK.md §9). Quiver resizes the display under the running game when the phone turns. Aegis makes Odyssey follow (`src/core/display.cpp`). All runs below were in the rayblaster lab (instance `aegis-perf`, RTX 5090, real clock, 30 fps cap, Odyssey in borderless mode, `WindowMode=3`).

**Odyssey follows its window.** When something else resizes Odyssey's borderless window, the game receives WM_SIZE, calls ResizeBuffers at the new size and then moves the window back over the whole monitor (live, r12). A display resized under the game therefore needs no help. When the phone's shape differs from the display's, Aegis holds the window at the phone's shape, as large as the display allows, by rewriting the window's WM_WINDOWPOSCHANGING. This covers a host without live resize, or the moment before Quiver resizes the display. If the display changes while the window is held, the window is held at the new shape from the next move. Odyssey answers a window narrower than the monitor by switching the display mode to the nearest listed mode (332×720 on 1280×720 became 320×240 in r14). Aegis refuses these mode switches while the window is held and for two seconds afterwards. When the phone leaves, Aegis releases the window and restores the registry display mode if the game changed it.

The engine's render resolution, UI layout, DLSS SR and DLSS FG all follow the ResizeBuffers. In r15, live resizes in the world recreated the DLSS feature at 854×394 → 1280×590 and 222×480 → 332×720. 2× FG continued at 30 real plus 30 generated frames per second with no failures. Fake full-screen viewports (`quiver touch viewport --lab aegis-perf --file …` with `video` equal to `screen`) held the window at 1280×590 and 332×720. `quiver touch viewport none` released it to 1280×720 (r15). Stereo was not tested after a resize. Its ResizeBuffers path is unchanged.

`[touch] follow=1` (the default for Aegis) enables this. It does nothing without a touch viewport. The lab verb `quiver lab call <i> display [target W H | target off | reset]` reports the window, monitor and swapchain sizes, forces a held size and resets the display mode.

**Field of view.** Odyssey is Hor+ at both shapes and keeps the vertical field of view (live, r15). At 1280×590 the world shows more on both sides than at 16:9. At 332×720 it shows a narrow vertical slice of the same height. This is the behaviour the person asked for, so Aegis has no FOV option.

**Portrait on a portrait display boxes everything.** At a real 590×1280 display (`quiver lab edit aegis-perf display=590x1280@60`, r16), Odyssey draws the title, main menu, loading screen and world in a 590×332 16:9 band. The rest of the screen is black. The world renders at 360×640, and DLSS upscales it to 590×1280. A 332×720 window on a 1280×720 display fills its whole height (r15). So the band depends on the display, not on the window. `[touch] portrait=full` (experimental, default `box`) shows the game a 16:9 display of the same height: the current mode, the matching mode-list entry, GetMonitorInfo, GetSystemMetrics and GetDeviceCaps. In r19–r20 Odyssey created its window at the shown 2276×1280 size, but the title and main menu were still banded. In r24, the reverse spoof showed a 332×720 display to the game while its window was held at 332×720 on a real 1280×720 display. The main menu stayed unbanded and cropped. The game therefore reads the display's shape through something these hooks do not cover. The cause remains open. The band is not caused by the X window. With windows forced to the display's size, as in a Quiver stream (`display=590x1280@60+fs`, r22), the X window was 590×1280 and the title was still banded. A 590×272 landscape window held on the portrait display drew an even smaller 16:9 box (r23). In r16, the same hold left the render at 360×640, and the DLSS feature failed (360×640 → 590×272). Forced fullscreen also fights a held window: gamescope resized it back 325 times in r23. That does not affect Quiver's live resize, because there the display already has the phone's shape. Live rotation from landscape to portrait under Quiver's resize has not been tried with Odyssey.

**The UI at 19.5:9 and 9:19.5** (live r15, 1280×720 display, window held at 1280×590 and 332×720):

| Screen | 1280×590 (19.5:9) | 332×720 (9:19.5), window on a 16:9 display |
| --- | --- | --- |
| World HUD (tour panel, compass, prompts) | Fills: anchored to the frame's edges | Fills: top-left panel and compass fit; the right-hand objectives panel is off screen |
| Tour card (station: title, region, Start Tour) | Fills: left panel at the left edge | Fits: the left panel covers about 90% of the width |
| Station panel after narration (artifact, Learn More) | Fills: bottom-left | Fits, nearly full width |
| Map | Fills; tabs and hints at the edges | Map fills; the tab bar is cropped and the bottom-left hints overlap |
| Tour menu (Tab: categories) and tour list | 16:9 box, pillarboxed | Broken: laid out by height, centred and cropped (only one column of tiles) |
| Confirm dialog (Travel) | 16:9 box | Barely fits; its sides are cropped |
| Cinematics: dialogue, station narration and subtitles | 16:9 box (pillarboxed) | Tiny 16:9 band across the middle; subtitles and dialogue choices unreadable |
| Learn More | 16:9 box | Tiny 16:9 band; text unreadable |
| Main menu | 16:9 box | Broken (cropped) on a 16:9 display; tiny band on a portrait display (r16) |

Landscape works without changes. In portrait, the in-world HUD and station panels are usable. The tour menu, tour list, dialogs, Learn More and cinematics need phone-native screens or a 16:9 view. The game settings `WideAspectStretchedHUDMode=1` (in use here) and `KeepStandardAspect=0` offer no portrait layout.

## Bifrost • Valhalla

Bifrost matches named permutations in the SBIN bank against D3D12 PSOs. It decodes SM5.1 register declarations and root-signature ranges and follows CPU descriptor writes and copies into the active graphics descriptor tables. In the tested bank, 956 matching entries reduced to 586 distinct shader signatures.

In the tiled TAA geometry draw, space 2 holds six inputs at t0–t5 (RGBA8, RGBA8, R32F, R8, RGBA8, R8) and three render targets (RGBA8, RGBA8, R8). The resource bound as t2 was the linear-depth pass's RT0. That pass also writes an R32F device-depth copy to RT1. The geometry draw's RT0 reappeared at t1/space4 in the UI composite. These identifications come from matching the resource objects at actual draws in run r6.

The active camera CBV is b0/space1, and the temporal CBV is b0/space2. Touch `capture-camera` in a Bifrost run directory to write their current contents to `bifrost-camera.tsv`. Run r7 found current/previous eye positions at float4 rows 2/3, current camera-to-world rows 6–9, projection 26–29, view-projection 30–33, previous view-projection 38–41 and inverse projection 69–72. Temporal rows 1/2 held display/render sizes and their reciprocals. Row 3.xy held jitter in pixels. The sampled jitter (−0.125, −0.388889) agreed with the projection's offsets at 1280×720.

Bifrost's native frame generation uses the presenting D3D12 graphics queue. A fullscreen pass at the geometry TAA draw copies scene color, decodes packed motion to previous-minus-current UV coordinates, reprojects sky motion, and inverts the engine's linear depth conversion. The original draw's state and all three game TAA outputs are preserved. DLSS-G consumes those motion and depth images, the engine camera and the finished backbuffer. The swapchain presents the interpolated image followed by the untouched real image. The display's refresh rate sets the cadence. Use `[fg] enabled=0` to disable generation or `verify=1` for GPU pixel readback in SDR.

Bifrost splits the native graphics submission after the tiled TAA list. NGX reads the pre-TAA color, decoded motion, device depth and game jitter. It reconstructs at display resolution. The following UI draw combines the original overlay with that result. To fit the game's descriptor heap, the replacement pixel shader reads the reconstructed RGBA8 image through a root buffer. A GPU validity flag selects the game image whenever that frame has no usable reconstruction. Capture textures live with the game's reusable TAA target. Use `[upscaler] enabled=0` for the native scene. With `compare=1`, the left quarter shows native, the next quarter shows four times the absolute RGB difference, and the right half shows SR. All three keep the original HUD. Run r19 showed scene differences on Eivor and the longhouse wall inside the comparison strip while the HUD continued across it.

Set `[fg] count` to the desired display multiplier. Bifrost clamps the value to the driver's reported limit. Run r16 loaded the Grantebridgescire save and sustained about 30 real and 30 generated frames per second at 60 Hz. While walking, 40.5% of sampled color channels changed by more than 8/255 between real frames. The generated frame differed from those neighbors by 8.18 and 8.07/255. In r18, SR ran at 854×480 to 1280×720 during 4× generation. While moving in the same save, the game delivered 300 rendered and 900 generated frames in 20 seconds. In one sample the midpoint frame differed from its real neighbors by 6.22 and 6.28/255. Run r42 delivered 300 rendered and 1,500 generated frames in 30.0 seconds at 6× in the same region. During movement, the intermediate image differed by 6.91/255 from its preceding real frame and 13.36/255 from its following real frame. These runs used SDR on an RTX 5070 Laptop.

Use `count=auto` with `count_min` and `count_max` to let the multiplier respond to sustained frame times. `target_hz=0` uses the display refresh. F9 toggles FG and F10 toggles SR during play. In r30 both started disabled. Enabling them in Grantebridgescire produced reset histories and enabled the HUD-less input. With a deliberately high 240 Hz target, FG advanced from 2× through 3× to 4×. One walking sample at 4× differed by 7.23 and 7.34/255 from its two real neighbors. Toggling SR off and back on switched the FG HUD-less input off and back on while FG kept running.

The DLSS preset can also change during play. Run r43 recreated both stereo histories independently when switching from K to M. When SR is active at the backbuffer format, Bifrost also supplies its display-resolution scene as the HUD-less input to DLSS-G. Set `[fg] hudless=0` to disable this input.

Set `[stereo] mode=sbs` before launch for synchronized half-side-by-side output. Bifrost records the engine's draws and dispatches for both eyes from each simulation step. The right eye owns its render targets, mutable buffers, descriptor heaps, command lists and camera uploads. Its placed resources preserve the game's heap offsets and aliasing. Each eye has its own DLSS history. The presenter checks that the two temporal draws and the right-eye UI composite belong to this flip. Flat screens are duplicated. The earlier alternating-frame experiment remains available through `preview_pair=1` with `mode=off`.

`separation` sets millimetres per eye from the camera centre (default 32.5). `convergence` sets the zero-parallax distance in metres (default 4). Both settings update during play. At zero separation in run r27, the mean absolute difference between the eyes was 0.34/255 at rest and 0.55/255 while Eivor ran through Ravensthorpe. At the default 65 mm total separation in r28, distant foliage shifted 7–8 pixels between the 640-pixel-wide eye images, part of Eivor shifted one pixel in the opposite direction, and the quest heading and compass stayed aligned. Changing separation back to zero in the same session reduced the difference to 0.38/255. Each eye reconstructed 854×480 to 1280×720 before packing.

Use `mode=auto` for stereo-display detection at startup. `output=sbs` requests a swapchain twice the logical game width. Run r34 presented 1280×720 eyes in a 2560×720 swapchain, advertised full SBS through the Quiver SDK and reached Grantebridgescire. The compositor can scale that image to its display. `swap=1` exchanges the packed eyes. `show=left`, `right` or `diff` selects a diagnostic view.

Bifrost reads projected tracked locations from Valhalla’s UI icon controllers. Its world-diamond shader chooses the closer of the tracked position and the first visible surface from the primary eye. It keeps three frames of reversed depth with decreasing weights to damp movement at silhouette edges. The location-diamond draw was identified in r39 by removing just its 160×80 atlas. In r40 Synin’s scanning ring moved from x=320 in both half images to x=314.5 and x=325.5 over the distant landscape. Both eyes use the same centre ray.

The depth cursor tracks the actual Windows pointer in menus and on the world map. It compares small patches from the two finished eye images to find the disparity of the hovered control or terrain. The left stick drives Valhalla’s own map ring and dot. In r40 the mouse was at x=426.25 and x=432.25 over map terrain. The controller ring moved from x=319.75 in both eyes to x=316.5 and x=323.0. Removing the 256×256 ring and 64×64 dot individually identified their separate draws. In r43 the corrected centre dot was at x=316.0 and x=322.6, in line with the ring. The same run captured 85 world targets. One lay 880.82 m along the camera axis behind terrain at 224.27 m. Applying the shader’s foreground margin selected 223.16 m.

Valhalla’s hunter bow uses a 16×16 dot and two 32×16 spread bars. Run r43 isolated the dot and bars by removing their respective draws. In r44 all three moved together by about two half-image pixels across the eyes at the shop wall.

For a first-person Predator Bow, `[stereo] aim_eye=left` places the native camera at the left eye and puts the full binocular separation on the opposite eye. Choose `right` or `center` in the live Quiver options. The matching eye supplies the target depth. The observed Needler camera had an 18° vertical field of view and a 0.10 m near plane. Synin’s scanning camera had a 30° field of view and a 0.80 m near plane. The renderer checks the projection and the presence of the aiming-dot draw before shifting the pair. In r44 the two sight rings at centred aim were 23 and 25 half-image pixels to either side of the zero-separation reference. With left-eye aiming the left ring returned to its native horizontal position and the opposite ring moved 48 pixels. With right-eye aiming the right ring was within two pixels of its reference and the opposite ring moved 46 pixels.

The lab has also seen an intermittent game exit while checking add-ons or loading a save in FG and stereo runs, including stereo with SR disabled. The fault was a write to address 0x2 at ACValhalla.exe+0x65218d. Stereo runs r27, r28, r34, r38–40 and r43–44 reached gameplay. Clean controls r22, r32 and r33 passed the add-on check. Two subsequent unmodified controls, r45 and r46, loaded the same Fornburg save used in r44. The cause remains open.

For a command inventory, set `[stereo] trace=1` before launch and create `capture-stereo` in the run directory. The next captured frame logs its queue submissions, camera ranges, query operations, aliasing barriers and resource-state changes. The renderer consumes the trigger after one capture.
