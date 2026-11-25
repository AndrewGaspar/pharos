# Touch: Odyssey's screens for the phone

Aegis tells Quiver which screen Odyssey shows, so a phone streaming the game shows the right
touch controls (Quiver `design/TOUCH-SDK.md` §4 and §9). The layout these contexts drive is
`dist/touch/5059/discovery-tour.json`. Its README covers the gestures and buttons.

## Contexts

`src/core/screen.cpp` sends one context string with `quiver_touch_context` whenever the screen
changes. A new context must hold for three Presents (100 ms at 30 fps) before it is sent. The
log records each change (`screen: map (signals [...])`). The lab state follows: `in-world` for
explore, `menu` otherwise, plus a `context=` line. `quiver lab call <i> screen` returns the
context and the signals behind it. `quiver lab call <i> screen census` lists one frame's
UI-classed draws, and every other draw by shader pair, with counts. Detection runs only while a
Quiver SDK channel is connected or in the lab.

| Context | Screen | Decided by (first match wins) |
| --- | --- | --- |
| `photo,photo_compose` / `photo,photo_edit` | photo mode (F3): its camera; its settings list | the Preview / Take Photo legend box; the settings rows |
| `confirm` | Yes/No dialogs: Travel, Apply changed settings | key-glyph composite, over the map, a menu or the backdrop |
| `map` / `map,map_card` | the world map; `map_card` while a tour's hover card is up | map terrain or icon shader; card photo |
| `menu` | tour menu tabs (Tours, Characters, Timeline, Controls), title, pause, options | tab bar, or the title/pause backdrop picture |
| `ikaros` | flying Ikaros, the eagle (V) | Ikaros's flight shader |
| `tour_info` | a station's Learn More panel, in every form | Learn More's backdrop sprite, no compass |
| `explore` / `explore,tour_card` / `explore,info_card` | walking the world; `tour_card` while the guide's tour card is up; `info_card` while a station's in-world card is up | HUD compass; card art; the info card's panel |
| `dialog` | conversations, their choices, station narration, and any other view of the world without the HUD | conversation shader, or the 3D world with no compass |
| `loading` | loading screens, and anything else with no 3D world | the loading hint's key glyphs alone, or nothing |

No 3D artifact viewer turned up in the Discovery Tour, so there is no `artifact` context.

Two holds follow the table. From `photo…`, a `dialog` reading keeps the photo context: Preview
hides all of photo mode's UI, and Take Photo shows only a Saving spinner for about 3 s. From
`ikaros`, a `dialog` reading keeps `ikaros` while the eagle's camera returns to the player
(about 2 s without the HUD). Both modes end at the HUD's compass (`explore`). Neither name
contains `explore`, so `dt.walk_to` refuses taps there (`refused: not in the world`).

## Signatures

Hashes are the first 8 bytes of the DXBC checksum. Texture slots are pixel-shader t69/t70.
Formats are DXGI numbers: 77 BC3, 91 B8G8R8A8_SRGB, 98 BC7.

- **Map:** PS `30702a002fff28a4` (terrain) or `dc97f51365db9f1b` (icons).
- **Title/pause/options background:** the UI sprite with t70 2048×1024/98 (1 mip), the backdrop
  picture. The title, pause and Apply-settings censuses drew it and no other census did. Until
  dev.14 this signal was PS `ab63cf5b0fe8f038` (VS `40bba184360650d6`, t69 1024×1024/98 with 11
  mips, t70 256×256/98), a smoke layer. A station's title banner ("Economic District" at the
  start of Piraeus station 3's narration, r12) draws that layer with the same VS and textures.
  So the context read `menu` for about 12 polls there, and in aegis-perf r25 while walking and
  for 9 s of a narration.
- **Conversation shader:** PS `b4a44393f70c4a98` (the `cinema` signal). It draws characters'
  materials (t69/t70 up to 1024×1024 BC1/BC7). It also runs in explore. Conversations don't
  always draw it: the Piraeus guide's whole conversation (r11, landscape and portrait) had no
  `cinema` at all, only the world. So `dialog` is also any 3D world without the compass.
- **The other screens** are drawn with the UI sprite pair (VS `76b57ce1598793e5`, PS
  `97091288f72ad57c`):
  - Tab bar: t69 4×4/91, t70 128×128/98 with 8 mips.
  - Learn More photograph: t69 4×4/91, t70 1920×1080/98 immutable, 1 mip. Reported as `photo`
    but no longer decides anything: a station's in-world info card draws the same photograph,
    and the tour menu draws its own.
  - Info card panel: t69 256×256/98 (9 mips), t70 16×16/71. Only the in-world card drew it.
  - Map tour card photo: t69 4×4/91, t70 512×512/98.
  - Guide's tour card: t69 128×128/77 with 8 mips, t70 256×256/98.
- **Learn More backdrop:** the UI sprite PS with VS `071ebcc4dbc6e377` (t69 4×4/91, t70
  16×16/71), one draw a frame. It is drawn behind every Learn More: text shown or hidden
  (Space), transcript (F), audio playing (E), opened from narration or from the info card.
  It also drew behind the tour menu's Yes/No and its tour detail panel (menu and confirm take
  priority there), and in the world with the compass up as a tour started (r11, ~13 polls).
  So `tour_info` needs it without the compass.
- **Compass:** PS `4a6d099e4d40262b`, t69 512×16/77.
- **Ikaros:** PS `f5ac1d04b0c879b8` (VS `2b61e5b109a280a8`), one draw a frame while the eagle is
  flown. Classed as a screen signature like the map's shaders. The HUD compass stays up in
  Ikaros, so before dev.16 it read `explore` and a tap walked the player.
- **Photo mode:** the UI sprite pair with t69 32×32/71 over t70 32×32/77, one draw: the box
  behind the Preview / Take Photo legend, in composition and edit mode. Edit mode adds the
  settings rows: t69 512×512/71 (10 mips) over t70 64×64/77 (7 mips). Photo mode also draws
  the Learn More backdrop as it opens and leaves a key glyph topmost, so before dev.16 it read
  `confirm`, then `dialog`. It is decided before `confirm`.
- **Confirm:** the UI composite (VS `fb7fdd4f6320831f`, PS `5317c567aa422b99`) still has the last
  UI sprite's textures bound, i.e. the topmost element's. In a Yes/No dialog that is a key glyph
  (t69 4×4/91, t70 64×64/77 with 7 mips). The loading screen's Q/E hint leaves the same state.
  So the signal counts as `confirm` only with a map or menu signal, or with the Learn More
  backdrop and no compass. Until dev.14 the photo counted too, and an info card coming up after
  narration read `confirm` for a moment (r9, Agora station 1). The world's key prompts can leave
  the glyph too, so a dialog in the world would read as `explore`; none was seen there. Alone it
  means `loading`.
- **3D world:** depth linearisation ran (the `LinearZ` pass). It runs on loading screens too
  (the Animus vortex).

How they were found: frame traces of each screen in the rayblaster lab (instance `touch-dt`,
runs r4–r6, Odyssey 1.5.6, 1280×720). A signature had to be present on its screen and absent
from all the others. Screens traced: explore twice, map with and without a card, three Yes/No
dialogs (map, Timeline, options), all four menu tabs, pause, options, the guide's tour card, a
conversation's choices and its spoken lines, and the loading screen.

Live check of the built detector (runs r5–r7). The reported context matched the screen on:
title menu, options, the Apply settings dialog, map, map with a hovered card, Travel from the
map, loading, explore, the guide's card, the conversation, station narration and Learn More.
`quiver touch status --lab touch-dt` showed each context in the lab's touch hub.

Before the check, the loading screen read as `confirm`, because of the same composite state.
Requiring a host screen fixed it (r6).

### Learn More, info cards, conversations and banners (dev.14, runs r8–r13)

Three misreads were reported live from the person's phone on 2026-11-25:

- A Learn More ("South Stoa") read `dialog`, so the phone had no Close.
- A station's in-world info card ("Mint", "Trials") read `tour_info` or `explore`. With
  `tour_info` the phone refused taps and turned drags into scrolling.
- A conversation with Aspasia read `explore`, so a tap walked.
- Location and station-title banners read `menu` (the framing agent's aegis-perf r25).

The causes, from the lab (touch-dt, 1280×720, real clock, 30 fps cap):

- **The photo was the Learn More signature, but it isn't unique to Learn More.** The in-world
  info card that follows a station's narration shows the same 1920×1080 photograph as a
  thumbnail. It read `tour_info` in r8–r11 at Epidauros stations 1–2, Agora station 1 and
  Piraeus stations 1–2. `walk_to` then refused taps (`refused: not in the world`).
- **When a Learn More has no matching photo, it fell through to `dialog`.** The world keeps
  rendering under Learn More, and the conversation shader with it. No Learn More without the
  photo turned up in the lab, so the person's exact case was not reproduced. The backdrop
  signature doesn't depend on the photo. It was present in every Learn More (6 of 6 censuses:
  shown, hidden, transcript, audio, opened from narration, from the card) and absent from
  explore, the info card, narration, conversation, the map, the map's Travel dialog, the title
  and pause menus and the Apply dialog.
- **Conversations and narration read `explore` between shots.** Shots without a character in
  the conversation shader leave only the world, with no compass. The old fallback for that was
  `explore`. In r9 the Agora guide's conversation read `explore` for a moment after a choice. In
  r11 the Piraeus guide's whole conversation (25 s and 45 s of polling, landscape and the faked
  portrait viewport) had no `cinema` signal. Piraeus station 1's narration had 52 polls without it
  in a row. Under dev.14 all of these read `dialog`.
- **The menu background's PS is also a banner's smoke layer.** See Signatures. In r12 the
  station title "Economic District" (Piraeus station 3) read `menu` for 12 polls; its census had
  the smoke layer and none of the menus' 2048×1024 backdrop picture.

The info card ("TITLE", photo, caption, "E LEARN MORE", "(mouse) HIDE") is dismissed only by a
right click, which toggles it. Q, left and middle clicks don't hide it (r9, Agora station 1).
E opens Learn More. A right click inside Learn More does nothing. The world stays live behind
the card, so it is `explore,info_card`.

Portrait: since layout revision 6 (`"rotation": "fit"`) the game isn't resized for a portrait
phone. `quiver touch viewport portrait --lab touch-dt` held the 1280×720 frame, with the video at
393×221 inside 393×852. Detection sees the same frame as in landscape.

Live check of dev.14's detector (r13, one launch, 1280×720, real clock, 30 fps cap). Each
screen read as follows, by `quiver lab call touch-dt screen` and a poll every ~0.3 s:

| Screen | Context |
| --- | --- |
| title menu, pause | `menu` |
| Options → Apply changed settings, the map's Travel, the tour menu's Travel | `confirm` |
| tour menu (Tours, Famous Cities) | `menu` |
| map; a tour icon hovered | `map`; `map,map_card` |
| loading (Discovery Tour entry, travel) | `loading`, with `dialog` for 1–3 polls on either side |
| walking | `explore` |
| Piraeus station 4: narration (161 polls), then the info card | `dialog`, then `explore,info_card` |
| its Learn More: shown, text hidden, shown, transcript, audio, a right click | `tour_info` each time |
| Q from Learn More; a right click on the card; another | `explore,info_card`; `explore`; `explore,info_card` |
| a tap with the card up | walked 9 m and arrived (`walk_to`) |
| Mycenae's guide: tour card; conversation and a spoken answer, with a portrait viewport faked | `explore,tour_card`; `dialog` for all 156 polls |

The Mycenae conversation drew the conversation shader throughout. The shots without it
were checked under r11's build, which had the same fallback.

Limits: the signatures are tied to Odyssey 1.5.6's shaders and UI textures. A new screen that
none of them match falls back to `dialog` while the 3D world renders without the compass (taps
then click instead of walking) and to `loading` when the world isn't rendered.

### Ikaros and photo mode (dev.16, runs r14–r17)

Bindings, from Options → Controls → Customize Controls (Odyssey 1.5.6, keyboard defaults) and
live in the Discovery Tour (Mycenae, touch-dt r14–r17, 1280×720, real clock, 30 fps cap):

- **Ikaros** (the Eagle section): Call Ikaros V; Accelerate Space; Mark left button; Hover right
  button; Harass F; Interact E; Hide Icons Shift. In the tour its legend shows Set Marker
  (left), Stationary Mode (right, while held), Boost (Space) and Back (Esc), and Esc returns to
  the player. The mouse looks and steers. W dives and S climbs (`where` over 2 s: z −15.9 and
  +14.7, against 0.1 with no key); A and D turn. A left click set a custom marker (138 m) on
  what the reticle was on.
- **Photo mode:** F3 (Menu Shortcuts), Esc leaves. Composition: the mouse rotates, WASD move,
  the wheel zooms, Alt + mouse tilts, left + mouse offsets, right + mouse orbits, R resets, G
  cycles grids, Space takes a photo (a Saving spinner, then back), the middle button is Preview
  (every UI element hidden; Esc or the middle button again brings it back; twice in r15–r16 Esc
  from a Preview opened in edit mode left photo mode instead). A left click switches to edit
  mode.
- **Photo mode, edit:** Depth of Field, Exposure, Contrast, Temperature, Tint, Saturation, Noise,
  Vignette, Bloom, Fog. The list doesn't take the pointer: a click on a row moves the focus ring
  there instead, and the arrow keys do nothing. Ctrl + wheel selects a row (wheel down = the
  next) and the wheel changes its value (down = less); Q/E cycle presets (a strip of filters
  opens), Z/C frames, R resets every setting, H toggles headgear, the right button goes back to
  composition, and Esc leaves photo mode.

Contexts, polled every ~0.5 s through the whole cycle under the released detector (r17):

| Step | Context |
| --- | --- |
| V; Hover held; Boost, W/S/A, look, Mark | `ikaros` (16 polls) |
| Esc | `ikaros` for 4 polls (the return shot, signals `cinema,scene`), then `explore` |
| F3; WASD, turn | `photo,photo_compose` |
| middle (Preview); middle again | `photo,photo_compose` (signals `cinema,scene` only), then with the UI |
| left (edit); Ctrl+wheel, wheel, a click (focus moved) | `photo,photo_edit` |
| middle (Preview from edit); Esc | `photo,photo_compose`; `photo,photo_edit` |
| Space (take photo) | `photo,photo_compose` for 6 polls (Saving), then `photo,photo_edit` |
| right (composition); Esc | `photo,photo_compose`; `explore` |

r15, before the two holds, read `dialog` there: Ikaros's return for 2 polls, Saving for 6.
`quiver touch action dt.walk_to` answered `refused: not in the world` in Ikaros (r15) and in
photo mode (r16); in explore the same action walked 1.4 m and arrived (r17). `quiver touch
status --lab touch-dt` showed layout revision 10 from Aegis and the contexts `ikaros` and
`photo, photo_compose`. The other screens still read as before in r16–r17: the title menu,
options and a tour menu (`menu`), Apply changed settings (`confirm`), loading, explore, the map
and a hovered tour (`map`, `map,map_card`), pause, Mycenae station 1's narration (`dialog`) and
its Learn More (`tour_info`).

The two signatures were checked against the 25 censuses of r8–r13 (every screen in the table
above) and the censuses of r14 (explore four times, Ikaros five times, photo mode four times, the
map, pause and the tour menu). Neither appears anywhere but its own mode. Ikaros's reticle dot
(the UI sprite with t70 32×32/98) was not used: it is gone in stationary mode, and the pause and
title menus draw it too.

## Pointer input (live, touch-dt lab, 30 fps)

Odyssey samples mouse buttons once per frame.

- A click lands only if the pointer has rested on the target for at least one frame before the
  press, and the button stays down for at least one frame.
  - Failed: instant move+click, a second instant click on a hovered item, press in the same
    frame as the move, and 20 ms rest + 20 ms hold.
  - Worked: 40/80 ms, 60/70 ms and 100/100 ms rest/hold.
  - The phone now sends a 60 ms rest and a 70 ms press.
- No item needs a double click or a release-over.
- Wheel notches always register.

| Screen | Pointer | Otherwise |
| --- | --- | --- |
| Title menu, pause, options rows and tabs, tour menu tabs, Tours tiles and rows, Characters rows (Select), Timeline entries | click works; the wheel scrolls lists | Q/E change tabs |
| Map | hovering a tour icon opens its card, which stays while the pointer rests; left drag pans; the wheel zooms; right click on the icon is Go to Tour | a left click sets or clears a marker, and a marker on the icon hides the card |
| Map card "GO TO TOUR" | a legend, not a button (a click there set a marker) | right click on the icon |
| Travel / Apply settings dialogs | clicks on YES/NO are ignored, even held 100 ms | Space = Yes, Esc = No |
| Guide's tour card (Start Tour, Close) | not clickable; the pointer move turns the camera | E starts, Q closes |
| Dialogue choices | a click on the line selects it | number keys 1–N select line N; Up/Down move the highlight |
| Station narration legends (Learn More, Hide, Skip) | a left click anywhere toggles the subtitles (Hide) | E Learn More, Space skip |
| Learn More legends | not clickable; a right click does nothing | F transcript, E audio, Space hide text, Q close |
| Station info card (in the world after narration) | a right click hides it and another shows it again; left and middle clicks don't | E Learn More; Q does nothing |

There is no text entry anywhere in the Discovery Tour. Customize Controls asks for key presses
only.

The game has no general UI scale. Its options offer only Screen Display Area (Display) and
Dialog Text Size (Language, "Smaller Subtitles" by default).

## Reading the game's UI items (feasibility, not built)

- **How the UI is drawn.** Odyssey's UI sprites, panels and text use the engine's instanced
  pipeline. Each element is a `DrawIndexedInstancedIndirect`. Its quad comes from a structured
  vertex buffer (t81, `ClusterVertexDataStatic`) and a per-instance float4 buffer (t80,
  `InstanceParams_instancing_instanceData`). Its texture is at t69/t70. So no item rectangle
  reaches the CPU as draw arguments.
- **Rectangles.** They could be captured on the GPU the way the stereo cursor already captures
  the map ring:
  - re-run the item's draw through a geometry shader with stream output;
  - read the screen-space bounds back a frame later.

  The work is picking the right draws per screen: dialogue rows, tour rows, tabs, the map card,
  the dialog frame. The highlight is a separately drawn frame sprite, so the selected row could
  be found the same way. Estimate: a few hours per screen. Feasible in a day, not by tomorrow.
- **Text.** Glyph quads index a 4096×4096 A8 font atlas. Turning them back into strings needs
  the font's glyph table. There is no known route tonight.
  The CPU side has it instead: docs/DIALOGUE.md reads dialogue lines and choices as strings from
  the game's own view models, and picks a choice through the game's confirm call (live, r18–r20).
- **Select item N without the pointer.**
  - Dialogue: the number keys (live).
  - Lists: Up/Down move the highlight in dialogue choices.
  - Tabs: Q/E.
  - Dialogs: Space/Esc.
  - Map: right click on the icon.
