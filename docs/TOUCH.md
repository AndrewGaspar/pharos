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
| `meditate` | meditation started by the phone's Meditate button (`dt.meditate`) | Aegis held M: the world without the compass within 4 s of it (below, "Meditation") |
| `tour_info` | a station's Learn More panel, in every form | Learn More's backdrop sprite, no compass |
| `story_end` | a tour's end screen ("STORY CANCELLED" or completed: Rating, Tags, Esc EXIT STORY, F1 RESTART, F2 REPORT), since layout revision 21 | the top page is UGCQuestResultPage (`src/world/menus.cpp`; its backdrop alone reads `tour_info`). Static, and from the person's log; the end screen was not detected live |
| `learn_more` | Learn More while Aegis draws its own page for the phone ([touch] learn_more_cards) | `tour_info`, refined by `src/world/learnmore.cpp` (below, "The Learn More page") |
| `explore` / `explore,tour_card` / `explore,info_card` / `…,station` / `…,climb` | walking the world; `tour_card` while the guide's tour card is up; `info_card` while a station's in-world card is up; `station` while a world station's view holds the camera and the player until Q (layout revision 24); `climb` while the player climbs, hangs or perches (layout revision 29) | HUD compass; card art; the info card's panel; `station` from the game's DiscoveryModeManager +0x239 (`src/world/station.cpp`, below, "World stations: the station view"); `climb` from the player's locomotion mode (`src/world/climb.cpp`, below, "Climbing") |
| `dialog,dialog_cards` / `dialog,dialog_game` | conversations, their choices, station narration, and any other view of the world without the HUD; `dialog_cards` while Aegis's cards replace the game's dialogue UI, `dialog_game` while the game's own shows | conversation shader, or the 3D world with no compass; the second word from `src/world/dialogue.cpp` (below) |
| `loading` / `loading,startup` | the launch, from load until the first screen is recognised, and the world the game renders before its first page; loading screens, and anything else with no 3D world; `startup` while Aegis draws the startup screen for the phone | said by `screen_init` at load when Quiver offers an SDK channel (the SDK sends it on connect); then the loading hint's key glyphs alone, or nothing; before the first page, `dialog` becomes `loading`, and on PressStartPage `menu` becomes `loading,startup` (`src/world/loadscreen.cpp`, below, "The startup screen") |

No 3D artifact viewer turned up in the Discovery Tour, so there is no `artifact` context.

Every `explore…` context also carries `hud_game` while Aegis's own HUD isn't drawn, so the phone
shows its own tool buttons then (below, "The HUD").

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

Portrait: from layout revision 6 to 27 (`"rotation": "fit"`) the game wasn't resized for a portrait
phone. `quiver touch viewport portrait --lab touch-dt` held the 1280×720 frame, with the video at
393×221 inside 393×852. Detection sees the same frame as in landscape. Revision 28 (2026-11-28)
switches back to `"rotation": "resize"`: Quiver's NVENC recovery (its 48d0edf, on both machines) puts
the display back at its previous size if the turned size's encoder can't start, and the stream goes
on letterboxed (docs/PORTS.md, "Touch: full screen on a phone", Rotation).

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

### The torch (layout revision 15)

Odyssey 1.5.6 binds Torch to T in Options → Controls → Customize Controls → Interactions, with
the key icon it uses for held actions (Call Mount, Meditate, Revelation). Switch Melee is also T,
as a tap. Live in the Discovery Tour (Agora of Athens, by day, touch-dt r25, 1280×720, real
clock, 30 fps cap), with `quiver lab key touch-dt t --hold MS`: a tap and holds of 300 and 500 ms
left the torch as it was; holds of 800 and 1200 ms lit it and put it away again. The tour has no
weapons, so the tap does nothing visible there.

A phone button's press lasts as long as the finger, so a tap would not reach 800 ms. The explore
layer's quiet Torch button (`top_trailing`, 280 pt down, under Photo mode) is bound to the action
`dt.torch` instead. Aegis answers its Press by holding T for 1 s through the same SendInput path
as the walk's keys (`src/world/walk_to.cpp`, `hold_key`), and drops presses during a hold.
Not yet verified live: `dt.torch` has not been sent in the lab (`quiver touch action dt.torch
--lab <i>`) or pressed from a phone. `dt.meditate` goes through the same `hold_key`, and was
checked live (below).

### Meditation (layout revision 16)

**The binding.** Odyssey 1.5.6 binds Meditate to M in Options → Controls → Customize Controls →
Interactions, with the held-action key icon (touch-dt r30). M is also the map, as a tap. Live in
the Discovery Tour (Agora of Athens, touch-dt r30, 1280×720, real clock, 30 fps cap), with
`quiver lab key touch-dt m --hold MS`:

- A 500 ms hold opened the map.
- Holds of 650, 800 and 1000 ms, and of 1.5 and 6 s, all meditated.

So meditation exists in the Discovery Tour.

**What it is.** Meditation in 1.5.6 is not a time-of-day wheel:

- There's no screen to pick a time, confirm or cancel.
- The camera tilts up to the sky while time runs on, then returns to the player. With the HUD,
  that takes 7.5–8.5 s from the press (`dt.meditate` r31: 7.7 s and 7.6 s). How long M is held
  doesn't change the skip: the shot after a 6 s hold was no longer.
- Each meditation went on to the next morning or night. Four before/after screenshots in a row
  went night → morning → night → evening light (r30). In r31 one went night → sunrise and one
  morning → night.
- Nothing ends it early:
  - Space, Q, a left or right click, or W held for 600 ms, each 1.5 s in, left the remaining
    time unchanged (5.6–6.2 s after the key, against 6.1 s with a no-op key).
  - Esc opens the pause menu, and the meditation resumes when it closes.
  - A tap of M during it is kept and opens the map once the shot ends.

**Its signature.** It doesn't have one. The shot draws no UI at all. Its census (r30) had only the
UI composite, with no texture bound. The scene draws that were only there (cloud and distant
terrain shaders) depend on where the camera looks. The signatures alone read the shot as `dialog`
(`dialog,dialog_game`), whose taps click and whose portrait slice (`dialog_portrait=pan`) would
resize the game for a few seconds of sky.

Aegis knows when it held M for the phone. `screen_expect_meditation()` arms the detector for 4 s.
A `dialog` reading in that window becomes `meditate`, and it stays `meditate` until another screen
shows. The pause menu doesn't end it (`menu`, then `meditate` again). Meditation started with a
keyboard M still reads `dialog,dialog_game` (r31, 18 polls).

**The phone.** Explore has a quiet Meditate text button (`bottom_leading`, 96×48 pt). The phone's
glyph set has nothing for meditation, so it's a text label. The trailing column is full in
landscape: it ends at 328 pt of the 419 pt safe height, above Interact at 363 pt. Top leading 56 pt
down is where the tour card's Close and the info card's Hide go. Nothing else in explore uses the
bottom leading corner, in either orientation.

The button sends `dt.meditate`. Aegis holds M for 1 s and arms the detector. It refuses the press
outside explore, because M opens or closes the map there. The `meditate` layer shows a
"Meditating" label and takes no touches. There is nothing to choose and nothing ends it early.

Live (touch-dt r31, the same settings, fake phone actions with `quiver touch action dt.meditate
--lab touch-dt`, polled every ~0.45 s):

| Step | Result |
| --- | --- |
| `dt.meditate` in explore | `meditate` from 1.07 s after the press (log: `walk: meditate (M held 1000 ms)`, `screen: meditate`), 16 polls, then `explore` 7.7 s after the press |
| `dt.walk_to` at (0.5, 0.8), 2.5 s in | `refused: not in the world` |
| Esc during it, then Esc again | `menu`, then `meditate` again, then `explore` |
| `dt.meditate` on the map | `walk: meditate refused: not in the world (map)`; the map stayed |
| a portrait viewport (`quiver touch viewport portrait`) | `meditate`; the dialogue pan didn't engage (no `dialog pan: on`) |
| a viewport with `streams` | the hub showed revision 16 (1016 without) and `dt.meditate` read `meditate` for 16 polls |

Not checked: a real phone pressing the button, and where the phone places it.

## The startup screen (`[touch] loading_cards`, on)

**What the phone showed** (the person's phone, 2026-11-27, dev.30, portrait 1320×2868): the startup
screen's emblem and logo cropped at both sides ("SSASSIN'S", "DYSSE"), the status line "Checking for
additional content…" at the bottom, and the layout's "Turn sideways to read this".

**Why** (the person's aegis.log of that launch, and aegis-touch2 r15–r23):
- From the window's first frame until the game's first page (2.3 s on the phone, 37 s in the lab) the
  game renders a world with no UI, so the detector read `dialog,dialog_game`. That started the portrait
  dialogue slice (`dialog pan: on`, the game shown a 3670×2064 window) and put the rotate hint up.
- The page is PressStartPage (vtable 0x444e9b0). It reads `menu` (the title art's 2048×1024 picture,
  `menu_bg`), so the rotate hint stayed, with the menu layer's Back button. The slice, once started,
  stays on through `menu`, so the page was the centre of the 16:9 composition.
- Without the slice (`pan off`, r15) the game lays the page out for 16:9 scaled to the window's height
  and crops it the same way; its art covers the portrait frame.
- The page shows "PRESS ANY KEY" (string id 2020713) and waits for a key; after one, "Checking for
  additional content..." (2410574) until the title (36 s in the lab). On the phone the menu layer's tap
  (a click) was the key.

**What Aegis does** (`src/world/loadscreen.cpp`, `src/ui/loadscreen.cpp`), while PressStartPage is on
top of the page stacks, the window is portrait and the phone presses items:
- The context is `loading,startup`: the bare `loading` layer, no rotate hint, no Back.
- The emblem and the logo are copied from the game's own sprite draws (the screen detector's sprite
  sink) and drawn stacked: the logo at the safe width less 20 pt gutters, the emblem at 56% of the safe
  width above it, the pair a little above the middle. The status line is the page's own (view model
  +0x50, through `loc_text`), in the cards' type, centred 44 pt above the safe area's bottom.
- The game's emblem, logos and text on that page are left out of the frame while Aegis's are drawn
  (`screen_skip_set`, by t70 view and by the menus' text PS). The art stays: the game's own portrait crop,
  enlarged to the frame's edges (below, "The black bar along the bottom"). So does the game's spinner
  beside the status line while it checks.
- The whole screen is one TouchUi item, `ls.<n>.start`; its Release presses Space.
- Before the first page, `dialog` reads `loading` whether or not a phone is connected, so the launch no
  longer starts the dialogue slice.

**The page's pictures** (live, r16–r21, sprite sink and skipping each in turn, English):

| Picture (t70 over t69) | Draws a frame | What it is |
| --- | --- | --- |
| 512×512 BC7 over 512×512 BC7 | 1 | the emblem |
| 1024×512 BC7 over the 4×4 white, seen first | 1 | the Russian logo: dropping it changes nothing on screen |
| 1024×512 BC7 over the 4×4 white, seen second | 1 | the logo, with a faint Japanese line below the letters: dropping it removes the logo |
| 1024×512 BC7 over the 4×4 white | 2 | an effect over the logo's letters: dropping it changes nothing visible |
| 16×16 BC1 | 2–3 | nothing visible changes |

The two logos have the same material constants, scissor, viewport, blend factor and indirect
arguments (192 indices, one instance each), so which one shows isn't read from the draw. Aegis takes
the Russian one when the status line is Cyrillic and the other one otherwise. Only the English game
was checked. The logo is drawn from the part of its picture that holds the letters
(`kLogoCrop`: without the Japanese line, which the English screen doesn't show).

**Checked live** (aegis-touch2 r22–r26, 1280×720, real clock, 30 fps cap, viewport 440×956 pt
portrait with items; window 331×720):
- "PRESS ANY KEY", then "Checking for additional content..." after the tap, emblem and logo whole;
  context `loading,startup` and the single item in `quiver touch status`.
- `quiver touch action ls.1.start` (Press, Release) pressed Space; the title followed after the check
  (`menu_cards`).
- `loadscreen off` gave back the game's own page and `menu`; `auto` brought Aegis's back.
- r24: the world before the page read `loading` for 37 s and the slice stayed off until the title.

Not checked: a real phone, at its resolution (the emblem's picture is 512 texels wide and is drawn
about 740 px wide on a 1320-pixel-wide phone); another language; landscape, where the game's own page
fits and Aegis does nothing. Lab verb: `loadscreen [on|off|auto | show <i>|all|off | fit on|off | loc <id> | tap]`
(`show` draws the pictures seen over magenta; `fit off` leaves the art as the game lays it out).

**Checked again after dev.39** (the person's phone showed the game's page stretched and cropped,
2026-11-28; the cause was the swapchain, not this page: docs/PORTS.md, "Borderless while a phone
streams"). Live, aegis-touch2 r45 (dev.39) and r48 (with the present-rectangle fix), 1280×720 display,
faked 440×956 pt portrait phone set before launch, borderless as shipped, DLSS and FG as shipped,
real clock, 30 fps cap: Aegis's stacked emblem and logo with "TAP TO START", then "Checking for
additional content..." under DLSS 220×480 → 331×720 and FG 30 + 30, then the title as menu cards.
From `loadscreen: start tapped` to `menus: top page TitleScreenPage` in aegis.log: 38.4 s (r45) and
37.2 s (r48); the status line changed 2.1 s and 0.9 s after the tap. The check is the game's own: the person's 80 s at 4–8 fps (a GPU starved by another
process) fits a check that runs per frame (not measured).

**The black bar along the bottom (fixed after dev.40).** The person's phone showed the page with a
black strip along its bottom edge, 56 px of 2868 (1.95%); the title screen had none. Lab shots had it
too, 14 px of 720 (1.94%), with Aegis's drawing on and with the game's own page (`loadscreen off`).
- **Cause** (live, aegis-touch2 r49 and r51, faked 440×956 pt portrait phone, 331×720 window; a
  one-frame trace and the lab's `screen uv <w> <h> [n]`, which streams out where a UI picture's draw
  lands): the page draws its art (the 2048×1024 BC7) into the 331×720 UI layer over a 512×512 BC1 mask,
  after a dark plate (a 16×16 BC1 over the same mask). Once the page has settled, the art covers NDC
  y −0.961..0.961 (x ±3.686) and the plate y ±0.975: in portrait the game lays the page out at about
  0.96 of what covers the frame, centred. The UI layer is empty above and below, and the UI composite
  shows what's under it there: a dark grey band along the top (rows 0–13), black along the bottom
  (rows 706–719). In landscape (no phone, 1280×720, the game's own page) the art covers y ±0.9995 and
  the frame's last row is the art's own dark edge (mean 1.7, no black rows), so the strip is the game's
  portrait layout of this page. The same picture is also drawn over the 4×4 white into a small target
  (427×240 or 110×240), not the one on screen. The page's layout also changes over its first seconds
  and right after a resize: the first read gave y ±0.9995 x ±0.991, and after the window was held
  portrait again y ±0.9995 x ±3.834, both before it settled at ±0.961.
- **What Aegis does** (`src/world/loadscreen.cpp`, `src/core/screen.cpp`): while it draws the startup
  screen, the art and its mask are taken from the sprite sink, and where the art lands in the UI layer
  is read every 30 frames with the photo's stream-out capture (`screen_photo_uv_arm`, now matched on
  the mask at t69 too). The art and the plate, the draws over that mask, are drawn with their viewport
  scaled about its centre (`screen_stretch_set`) by the factor that takes the art to every edge, plus
  a pixel: 1.0468 at 331×720. They keep their place in the UI pass, so the game's spinner still draws
  over them. A factor above 1.25 or an off-centre picture is left alone. The art is about 4.7% larger
  than the game's portrait crop.
- **Checked live** (aegis-touch2 r52, 1280×720 display, faked portrait phone set before launch,
  borderless as shipped, DLSS and FG as shipped, real clock, 30 fps cap): with the fit, the startup
  screen had no black rows at the bottom (last row mean 3.9, max 14: the art's own dark edge), "TAP TO
  START", then "Checking for additional content..." with the spinner, then the title. `loadscreen fit
  off` in the same run gave rows 706–719 black again. The phone leaving (landscape, the game's page)
  and the portrait phone coming back gave the fit again, settled 0.4 s after the page came back (`loadscreen: the art
  lands on ...` in aegis.log). Not checked: a real phone at 1320×2868 (the factor is read for each frame
  size, so it doesn't assume 331×720).

## Loading hints (`[touch] loading_hint_cards`, on)

A loading screen (Discovery Tour entry, travel) draws the Animus vortex and the hint: a gold title, a
paragraph and "Q E CYCLE HINTS", laid out for 16:9, so the paragraph runs off a portrait window's
right edge. In portrait with a phone that presses items, Aegis draws the hint as a card in the lower
third with Previous and Next (`lh.<n>.prev|next`, pressing Q and E; `src/world/loading_hint.cpp`).

**Leaving the game's hint out.** Hiding the hint's widget didn't work: SetVisible (0x18fd580) left it
on screen (touch-dt r57), and the hidden flag (0x18f7c20) crashed the game at ACOdyssey.exe+0x18a04b0
on the UI thread (r60). A loading screen's UI is only the hint (`screen order`, aegis-touch2 r23):
three draws of the menus' text (PS 6c582fcd1f418a97) and two UI sprites with the Q and E glyphs
(64×64 BC3 over the 4×4 white). While the card is drawn, those are dropped after the detector has
seen them (`screen_skip_set("loading_hint", glyph views, text PS)`). The glyphs' views come from the
sprite sink during the loading screen. The context stays `loading`: the UI composite still has the
glyph bound. The set is emptied when the card goes (0.6 s after the loading screen).

**Checked live** (aegis-touch2 r24 and r26, same setup): the Discovery Tour's entry ("A Drink of Choice",
"Unusual Distance Markers", "The Athenian Golden Age") and a travel from the tour menu's suggested tour
("Gods Bless You"): the card alone, no game hint; `quiver touch action lh.2.next` pressed E and the next
hint ("The Art of Speech") came 70 ms later; in the world the skip set was empty and the HUD's text was
drawn. Not checked: a real phone, Previous, a long hint that fills the card.

## Key prompts (`[touch] key_prompts`, hide)

**What the phone showed** (the person's phone, 2026-11-28, portrait): the game's "E Interact" at a tour
station's beam, over the world, while the phone's own Interact button does the same. Their map
screenshot had the game's legends along the bottom (Esc Back, Zoom, Tours Only, All Photos F3).

**What Aegis does** (`src/world/key_prompts.cpp`, `screen_skip_lead` in `core/screen.cpp`). While a
phone's viewport is up (the same test as the station view) and the context Aegis sends has one of the
words below, the game's key glyphs and their labels are left out of the frame. They are dropped after
the screen detector has classified them, so every signal is unchanged. The UI composite still has the
last glyph bound, so `confirm` is unchanged too. Aegis calls nothing in the game and writes nothing. Tap
to walk is unaffected: its icons come from the game's marker controllers, not from draws. Desktop play
(no viewport) and `key_prompts=show` keep everything. Lab verb: `prompts` (on, why, and the glyphs
and texts dropped in each context); `prompts on|off|auto` for A/B; `prompts before|follow <n>`.

| Context word | The game's prompts there | The phone's buttons |
| --- | --- | --- |
| `explore` | E Interact at a beam, a place, a person | Interact (E), double tap |
| `climb` (with `explore`) | none: the game draws no prompt while climbing (r56) | Climb up (Left Shift), Climb down (C) (layout revision 29, "Climbing") |
| `info_card`, `station` | E Learn More, (mouse) Hide; the station view's (mouse) Look, Q Close | Learn more, Hide, Close; drag looks |
| `tour_card` | E Start Tour, Q Close | Start tour, Close |
| `dialog` | narration's E Learn More, (mouse) Hide, Space Skip | Learn More, a tap (Hide), Skip, Close |
| `tour_info` | Learn More's F, E, Space, Q (the game's page, for phones without items) | Transcript, Audio, Hide text, Close |
| `ikaros` | Set Marker, Stationary Mode, Boost, Back | Mark, Hover, Boost, Back |
| `photo` | every legend: Preview, Take Photo, Move, Rotate, Offset, Orbit, Tilt, Zoom, Reset, Cycle Grids, Back, Switch to Edit Mode, the edit mode's | Take photo, Hide UI, the stick, drag and pinch, Settings, Grid, Reset, Camera, ▲▼ +−, Preset, Reset, Back |
| `story_end` | Esc Exit Story, F1 Restart, F2 Report | Exit, Restart, Report |
| `map`, `map_card`, `map_cards` | Esc Back, Set Marker, Zoom, the icon filter (Tab), the photo filter (F3); Q/E beside the tab bar | Back, long press, pinch, Filter icons, Photos (layout revision 26) |

Kept: Yes/No dialogs (`confirm`: the glyphs are the answers), menus (`menu`: the tour menu's Q/E tab
hints; Aegis's own menus replace them on phones with items), and loading screens (`loading`: "Q E
CYCLE HINTS"; a portrait phone gets Aegis's hint card, a landscape phone has no Previous/Next).

**The signatures** (live, touch-dt r74–r80, `screen order`, Odyssey 1.5.6, 1280×720 and the portrait
331×720 window):
- **The glyph** is the UI sprite (VS 76b57ce1598793e5, PS 97091288f72ad57c) with a 64×64 BC3 at t70 (7
  mips; a few one-mip ones, such as the mouse wheel) over the 4×4 white at t69. At the beam: `4006 c7
  t69 4x4/91 t70 64x64/77/m7`. The censuses of r8–r17 agree (static reading): Ikaros drew four (its four
  legends), photo mode 17, the info card two. The map's 165 icons are 64×64 BC7, and the photo-mode
  settings rows put the same BC3 over a 512×512 atlas, not the white; neither matches.
- **The label comes before its glyph.** At the beam the UI pass drew text, text, then the E glyph.
  `screen drop 3` (the lab's: drop the k-th text after the UI composite) took "Interact" away; `drop 2`
  changed nothing visible. The narration, info card, Ikaros and map legends drew the same way: Aegis
  hid all of them with "one text before each glyph".
- **Not more than one.** On the info card, the caption and the date come right before the first legend's
  text (r79). Two texts before a glyph took the caption too.
- **Photo mode is different.** Some labels sit two texts before their glyph (TILT and ZOOM before the
  Alt), and a "+" (a 32×32 BC3 over the white) joins two glyphs (left + mouse OFFSET). There, up to four
  texts right before a glyph go, and a "+" goes with the glyphs around it. Photo mode shows nothing
  else but its settings rows, whose text isn't next to a glyph. Its legend box (a 32×32 BC1 over a
  32×32 BC3, the detector's `photo_mode` signal, classified first) is dropped with it.

**How the label is dropped.** A draw can't be taken back once it is issued, and the label comes before
the glyph. So Aegis remembers the label's place in the UI pass: its position, and a hash of every UI
sprite and text draw before it since the last UI composite (class, VS, and t69/t70 size and format). The
next pass drops the text drawn at the same place. A prompt's label therefore shows for one frame when it
first appears. The counts bear it out: at the beam, 281 glyphs and 279 labels were dropped over the
same frames. The hash leaves out the screen signatures (UiScreen): the conversation shader draws
characters in the world on other contexts, and with it the places never matched (r77).

**Map.** A clip of the bottom rows, like the map tab's, was not needed: the glyph leads took every
legend on the game's map in landscape and in portrait (r78–r79), and the map's own labels along the
bottom stay. The Q/E glyphs beside the tab bar go too; the tab names stay (the phone has no tab
buttons on the game's map). The tab bar itself stays in portrait: the portrait map is the game's own
(`menus.cpp`, `map_portrait`), see docs/MENUS.md.

**Checked live** (touch-dt r77–r80, real clock, 30 fps cap). The before/after screenshots compare
`prompts off` with a faked phone or `prompts on`:
- Landscape (`prompts on`): the beam's E Interact, narration (E Learn More, Hide, Skip), the info card
  (its legends gone, its caption kept), Ikaros, photo mode (all but ZOOM, OFFSET and ORBIT before the
  photo rules above), and the game's map (every legend, also without a clip). The map tab drawn by
  Aegis (`map_cards`, a landscape phone with items): the right column's HIDE COMPLETED gone.
- Portrait (a faked 440×956 pt phone with items, streams and groups; window 331×720): the beam's E
  Interact, the info card, the map, Ikaros and photo mode (r80: every legend gone). The context, the
  HUD's items (`hud.1.compass`, `hud.1.tour`, `hud.1.tools`), DLSS (166×360 → 331×720 in explore) and
  the dialogue pan (`dialog pan: on`, `off`, `on` over a narration) were as before.
- Desktop (no viewport, r80): `prompts` says `no phone`, and E Interact shows.

Not checked: a real phone; the station view's legends (no world station on the Wine tour) and the tour
card's (same glyphs, not shot); `tour_info` and `story_end` (the game's pages, shown only on phones
without items); the map's Filter icons and Photos buttons pressed from a phone (Tab and F3 were checked
with keys). Photo mode still shows a faint band where its legend row was.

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

## The map (dev.18, aegis-perf r27–r32)

The person asked for a map that feels like Apple Maps on the phone: the fingers drive the scale
directly, it zooms out further and reacts at once, and markers can be cleared. Until dev.16 a
pinch sent wheel notches and a drag a left drag. Odyssey's wheel has 11 zoom steps. The camera
jumps from one step to the next in a single frame (sampled every 4 ms from outside the process in
r27: 7596.149 → 6793.724 between two samples, no frames in between), so the zoom couldn't follow
the fingers. `src/world/map_touch.cpp` ([touch] map=direct) drives the map's camera itself. Layout
revision 11 sends it the fingers.

### The map's camera (Odyssey 1.5.6)

How each piece was found (rayblaster `aegis-perf`, 1280×720, real clock, 30 fps cap):

- **The camera.** In the map, the frame's camera (Aegis's `where`) looks straight down
  (pitch −90°, yaw 90°, vertical field of view 50°). Up on the screen is +Y. Each wheel notch
  changed its height by 802.43, from 1176.745 to 9201.0, and nothing else (live, r27).
- **WorldMapManager.** Static RE of an image dump of the running process found the TypeInfo
  `WorldMapManager` (size 0x230). Its constructor (0x2f4ed20, through the thunk 0x2f3cdf0)
  stores vtable 0x44534a0 and the floats 1100.0 at +0x88 and 9200.0 at +0x8c. One live instance
  matched (memtool `vt`). Writing 20000 to +0x8c let the wheel zoom out to a camera height of
  20001 (r27). Writing the same value to both fields moved the camera at once to that value plus
  a small offset at any wheel step (min = max = 5000 → 5008.574, 3000 → 3008.574). The model
  that fits every case measured is height = lerp(min + 76.745, max + 1, t), where t = step / 10:
  1176.745 at t = 0, 9201 at t = 1, and an offset of 8.574 at t = 0.9.
- **The static pointer.** A three-level reverse pointer scan (memtool `pp`/`pn`) from the
  camera's target, below, found `[base + 0x5b06428]` = the manager (r28; `[base + 0x5adfe60] +
  0x3f8` is a second root, not used).
- **The camera's target.** A scan for the camera's x (1290 candidates) was refined across a
  drag (662). Writing a test value to all of them moved the camera there, and bisection by
  writes found one float. It is the position (+0x50) of an Entity (vtable 0x417ab98, identity
  rotation, z = 210). The manager reaches it through its handle at +0x38: `**(manager + 0x38)`
  (r28). The camera sits straight above it: camera x, y = the entity's x, y.
- **What the game does to writes.** The entity's position, once written, holds while the camera
  height stays put, even at ±20000, far outside the map (r29). When the height changes, the game
  re-clamps the position to its own limits, for example to (−1, −20) at a height of 24600.
  Aegis therefore rewrites the centre for 8 frames after every change of height. The map plane
  is at the entity's z: a marker set by a click 128 px right of the centre at height 8398.6 lay
  1348.7 units to the right, which is 2 tan 25° × (8398.6 − 210) / 720 per pixel (0.6 % off;
  r28).
- **No smoothing to remove.** Neither the wheel zoom nor the centre is smoothed by the game: a
  write shows in the next frame. The old map felt slow because each pinch became whole wheel
  notches, each a 10 % jump of the zoom range.
- **The custom marker.** The TypeInfo `CustomMarkerModule` (size 0x120; constructor 0x2e73120;
  vtables 0x44312c8, 0x4431280 at +0x80 and 0x44312b0 at +0x98) has the player's marker at +0x100,
  as a float4 that holds 1e10 when there is none. Two instances live; one holds the marker (r28,
  `vt` scans before and after setting one). Aegis finds them by a vtable scan of private memory
  (249 ms, r30), caches them, and checks them on every use.

Each use checks the manager's and the entity's vtables, both constructors' bytes (at init),
finite positions and writable pages. On a mismatch the map stays the game's: the gesture stream
then drives Odyssey's pointer as revision 10 did (one finger: a left drag; a pinch: the wheel,
360 per doubling; live, r31: wheel −120 zoomed out a step, a 0.3-wide drag panned, a pinch ×2
zoomed in 3 steps). `[touch] map=off` does the same.

### The gesture stream

The phone (quiver-iphone, 9490dd8 on ios-sight-panel) and the host (quiver) agreed on this
stream on 2026-11-25. It is in Quiver's TOUCH-SDK §5, "Gesture streams". The map layer binds
`drag` and `pinch` to `{"action": "map.gesture", "at": "point"}`. One recognizer on the phone
handles one or two fingers, so a drag that becomes a pinch stays one gesture:

- **Press** at the fingers' centroid, value 0. It comes after UIPan's ~10 pt slop.
- **Value** on every touch event, up to 120 Hz: the centroid, and value = log2(span / span at
  Press) / 8, clamped to −1..1. One finger gives 0.
- **Release** with the last centroid and value. When the finger count changes, the phone sends
  a Release and then a new Press, so the jump of the centroid doesn't move the map.
- **No smoothing or momentum on the phone.** The host forwards every Value in order, exactly
  once. When the mod's outbox is full, Values are coalesced but a Release is never dropped
  (quiver ace3890). Aegis still ends a gesture after 250 ms without a Value. A Value that
  arrives later carries on from the same anchor (r31: a slow CLI stream of value 0.125 halved
  the camera's distance exactly, 3508.5 → 1859.2).

**Which phones get it.** A phone app from before gesture streams sends only Press and Release
for an action on a drag, and nothing for a pinch. A phone that streams says `"streams": true` in
its viewport (quiver adds it beside `"items"`). Aegis builds two layouts from `touch.json`. Phones
that stream get revision 11. Older phone apps get the same layout as revision 1011, whose map
binds a left drag and the wheel as revision 10 did. Each variant needs its own revision, because
the host drops actions from any revision but the current one. Long press, double tap and Clear
marker are actions in both: discrete gestures send Press and Release on every phone app. Aegis
sends 1011 at start and switches whenever the viewport changes, but never while fingers are on
the map; a pending switch waits for a later Present. When the phone leaves, the last layout stays.

### What Aegis does with it

- **Anchor.** At Press, Aegis finds the map point under the centroid. Each Value sets the
  camera's distance to the Press distance / 2^(8 × value) and puts the centre where that point
  lands under the current centroid. One finger therefore pans 1:1, and two pan and pinch about
  the point between them. Live checks (r29), with screenshots:
  - A pan of 0.4 of the width moved the labels MAKEDONIA and Thasos by 515 and 510 px. 0.4 of
    the width is 512 px.
  - A pinch ×2 about (0.3, 0.6) kept that point still. The bay's hook 176 px from it moved to
    352 px.
- **Height.** Aegis takes over at the first gesture. It keeps the game's limits, sets min = max
  every frame, and measures the lerp's offset from the frame's camera. The first guess comes
  from the wheel step the camera was at (r29: 38.873 at t = 0.5, which held). Closing the map
  hands back the game's limits. A Travel dialog over the map keeps the hold. In r31, after Esc
  and M, the map opened on the player at the game's own step.
- **Limits.** The phone can zoom from the game's closest view (camera at 1176.7) out to
  `[touch] map_zoom_out` (20000, which shows the whole map below the tab bar, r31). The game's
  wheel stops at 9201. The centre is held so that the map's edges stay at the screen's edges,
  below the tab bar (the top 10 % of the frame). When the whole map fits, it is centred.
  - **Rubber band.** Past a zoom limit the zoom gives way in log space (exponent 0.3). Past an
    edge it gives way like UIScrollView's band. On release both spring back (time constant
    0.09 s). In r30 a pinch to ×0.06 reached a camera height of 20151 and settled at 20001.
- **Momentum.** At Release, Aegis measures the velocity over the last 100 ms. It does so only
  if the fingers were still moving (a Value within 60 ms of the Release) and the speed is over
  15 % of the view per second. The map then coasts and slows with a 0.45 s time constant. At an
  edge the band brakes it within 0.06 s. In r30 a 120 ms fling of 0.3 of the width coasted at
  7945 units/s to the west edge and sprang back to it.
- **Double tap** (`map.zoom_in`) zooms in ×2 about the tap (time constant 0.08 s). In r30,
  10105 → 5158.
- **Long press** (`map.hold`). Aegis moves the pointer to the finger and waits up to 300 ms for
  a tour card (`map_card`):
  - with a card, it sends a right click (Go to Tour);
  - without one, a left click, which sets a marker or removes the one under the finger.

  It sends them with SendInput, which Odyssey takes like the phone's own clicks (r29: a click
  set a marker at the point). Live (r30): a long press on the sea set a marker there, and a long
  press on a tour icon opened Travel's Yes/No.
- **Clear marker** (`map.clear_marker`, an overlay button). Odyssey removes a marker when it is
  clicked again (r27). Neither Tab, the legends nor a key removes it. Aegis reads the marker's
  position. If the marker is off screen or under the tab bar or legends, Aegis first centres
  the map on it. It then clicks the marker and checks that the position went back to 1e10.
  Live (r30): it cleared a marker on screen (clicked at 0.121, 0.5) and one panned off screen
  (centred, then clicked at 0.5, 0.5).

### The tour menu's Map tab (layout revision 23)

On a phone with items and groups, Aegis draws its own tab bar, Close, Clear marker, a tour's card at
the side away from the thumb (M-C1; the game's card is dropped at the draw) and the card's Go to Tour
over the map tab (M opens the same tab). It reports `map_cards` instead of `map` or
`map,map_card`, and cuts the game's tab bar and key hints off the frame. The `map-cards` layer
carries the map's gestures without the map layer's widgets, and map_touch treats `map_cards` as
the map. docs/MENUS.md, "Map and Timeline", has the details and the live checks (aegis-touch2
r11–r14, touch-dt r62–r66).

Since layout revision 27 the same holds in portrait (docs/MENUS.md, "The map in portrait"; aegis-touch2
r40–r44): the game renders the map at the window's shape, Aegis's bar is at the bottom and a tour's
card is a bottom sheet above it, and the phone's Filter icons and Photos go down the top edge away
from the thumb (`map-cards-portrait`, `map-cards-portrait-left`; `map-cards-landscape` keeps them at
the bottom leading corner). map_touch moves a card's icon up out from under the sheet
(`map_touch_sheet`), puts back the view the person left when Travel's Yes/No closes, and brings a
pointer left outside the portrait window back to its middle (the game scrolled the map toward it).

### Latency

Aegis writes the camera on the SDK thread as each Value arrives. It times each write to the
first Present whose frame camera shows that centre. Over 350 writes in r31 (pans of 2 s at
120 Hz, lab limits on, 30 fps cap, 2× FG), the average was 100 ms and the maximum 131 ms. That
is three frames at 30 fps: the game's next simulation step, then its render, then the frame's
presentation. In r30, 20 shorter samples averaged 25–84 ms. The phone's own link and video
latency come on top and were not measured here: no phone streamed in these runs.

### Portrait

With the layout's `"rotation": "fit"`, a faked portrait viewport (`quiver touch viewport
portrait --lab aegis-perf`, r31) kept the 1280×720 frame and the camera's 16:9 aspect. The
phone letterboxes that frame, so the video's fractions are the frame's, as in landscape.
A full-screen portrait viewport (the window held at the phone's shape) renders the map in portrait,
and the same gestures hold there (live, aegis-touch2 r40–r43: a drag and a pinch moved the camera
exactly as the frame's fov and aspect 0.4611 predict; docs/MENUS.md, "The map in portrait").

## Dialogue cards (items, layout revision 13)

Since layout revision 13, a phone whose viewport says `"items": true` gets Aegis's own dialogue
UI: game-styled cards for the choices and a large subtitle, drawn into the frame, each card a
TouchUi `item` (Quiver TOUCH-SDK §9.6). docs/DIALOGUE.md section 6 covers the reading, drawing,
layouts and the live checks. This section covers the touch side.

- **Context, not a layout variant.** The dialog layer must not click when the cards take the
  taps, but must click on an older phone. Aegis says which, through the context rather than a
  second layout revision as for the map's gesture streams:
  - it sends `dialog,dialog_cards` while the cards are drawn instead of the game's UI;
  - it sends `dialog,dialog_game` otherwise;
  - while choices are drawn and the detector reads `explore` (the compass during a
    conversation), it sends `dialog,dialog_cards`.

  The layer `dialog-cards` (`when: dialog_cards`) comes after `dialog` and sets `tap` to null.
  Layers' gestures override per gesture (TOUCH-SDK §3.2), so only the cards take taps, and the
  dialog layer's Close (Q), Skip (Space) and Learn More (E) stay. `rotate-hint` now keys on
  `dialog_game`, so a portrait phone gets no "Turn sideways" over the cards. Live (touch-dt r21):
  `quiver touch status` showed `context dialog, dialog_cards` with an items viewport, and
  `dialog, dialog_game` after the viewport changed to one without items.
- **Regions.** One `item` per card: `id` `dlg.c<set>.<n>`, `value` n (from 1), `radius` the
  corner over the video's height. The line goes out as a `subtitle` region, so `avoid` widgets
  keep clear of it. The set number goes up whenever the offered choices change, and a tap from
  another set is dropped. An empty message clears them when nothing is drawn.
  `quiver_touch_ui_set(key, members)` (core/quiver.h) joins every module's regions into the one
  message that `quiver_touch_ui` takes.
- **Taps.** Aegis acts on the item's Release and picks through the game's Confirm on its UI
  thread. Live (r21–r22): landscape and portrait taps picked the choice, and a stale id was
  dropped.
- **Older phones** (no `items`): no cards, no items, the game's own UI, `dialog_game`, and taps
  click as before (r21).
- **A phone in landscape is wider than 16:9.** With `[display] cinematic_bars=fill` a
  conversation fills it with no pillarbox, and the game's subtitles stay in the centred 16:9
  box (docs/PORTS.md, "Cinematics and the HUD on a wide or tall screen"). The cards come from
  the game's dialogue items, not from the bars (static). A tap on the scene stays refused,
  because the walk guard counts the bars Aegis removed (live at 32:9 on a desktop display, r90).
  Fill has not been tried on a phone.
- **Drag pans portrait dialogue** (layout revision 14). The `dialog` layer binds `drag` to
  `{"action": "dlg.pan", "at": "point"}`, a gesture stream (see "The gesture stream"). While
  `[touch] dialog_portrait=pan` shows a slice of the 16:9 shot (docs/PORTS.md, "Dialogue in
  portrait"), the slice follows the centroid 1:1 from the Press. The layer `dialog-cards` sets
  only `tap`, so the drag stays there too. A drag that starts on a card is the phone's to handle.
  Phones without `"streams": true` get revision 1014, where the drag is unbound. A Press and a
  Release alone can't pan, and a left drag would only move the game's pointer. Map's variant
  scheme does this: `map_touch.cpp` builds both from `touch.json`. Live (aegis-perf r49–r51):
  `quiver touch status` showed revision 14 for a viewport with `streams` and 1014 without.
  `quiver touch action dlg.pan` (press, values, release) moved the slice 1:1.

## The Learn More page (items and a gesture stream, layout revision 17)

Since layout revision 17, a phone whose viewport says `"items": true` and `"streams": true` gets
Aegis's own Learn More page instead of the game's. docs/DIALOGUE.md section 7 covers the reading,
the photo, the layout and the live checks. This section covers the touch side.

- **Context.** While the page is drawn, Aegis sends `learn_more` instead of `tour_info` (a
  context filter). The `tour-info` layer's overlay buttons and the portrait `rotate-hint` key on
  `tour_info`, so neither shows over the page. Phones without items or streams keep `tour_info`
  and the game's page.
- **Items.** Transcript, Listen, Photo and Close, the photo (`view`) and the viewer's Close
  (`vclose`) go out as `item` regions `lm.p<page>.<name>`, with `.r` copies for the right eye in
  stereo. The page number goes up at every opening, and a tap from another page is dropped.
- **The `learn-more` layer.** `drag` and `pinch` are one gesture stream, `lm.gesture`
  (`"at": "point"`, as the map's); `tap` and `double_tap` are `lm.tap` and `lm.tap2` at the
  point; `long_press` and `two_drag` do nothing. A drag that starts on an item is the stream's, as
  on the dialogue cards. Revision 1017 (phones without streams) carries the same layer, but such a
  phone never sees `learn_more`.
- **What Aegis does with the stream.** In the reader, a drag scrolls the text 1:1 with a rubber
  band at the ends, and coasts after release from the last 100 ms of motion. In landscape a drag
  that starts on the photo pans its crop. A pinch that starts on the photo opens the viewer under
  the fingers. In the viewer the stream pans and zooms (1–6×) about the point it pressed, and at
  1× a downward pull closes it.

### The photo's orientation (fixed after dev.33: read from the game's vertex shader output)

**What was wrong.** Dev.30 to dev.33 sampled the copied photo mirrored as the draw's material
said (MaterialParams b3, the Layer0 UV rows at bytes 256 and 272). Those rows are the identity on
every page that was read, so the photo was drawn as stored. It was stored bottom row first, so it
showed upside down. In the person's dev.33 report, "Gods of the Household" showed its amphora foot
first. In touch-dt r58, "Greek House" showed the women's heads at the bottom. "Pottery in Athens"
was never right either. Its photo is a worn pinax (a clay plaque) on a plain ground, which looks
plausible either way up. Drawn as stored, its potter is upside down too (r69).

**Where the flip lives** (static: the sprite VS `76b57ce1598793e5`, from a disassembly of the
dumped bytecode). The Layer0 uv, which is TEXCOORD0.xy and where the PS samples t70, is
`UVLayer0 * (uv - c, 1) + c`. With the page's flags, `uv` is the vertex's own uv: a pair of int16
values / 2048, word 5 of its 7-dword record in t81. So the matrix is identity and the flip is in
the vertex data. The vertices are found through the instance stream (t80) and SV_VertexID. The
lab's `screen probe` read one instance record without the draw's instance offset, which was
probably the wrong one.

**What Aegis does now** (`core/screen.h`, `screen_photo_uv_*`). Once per picture, when Aegis
copies the photo, it arms a capture for that texture. The next sprite draw that binds it is issued
a second time on the same context (ctxhooks `draw_common`). That second draw has a geometry shader
that streams out each triangle's vertices (position / w, and TEXCOORD0.xy) and no rasterized
stream, so it writes nothing but a 12 KB buffer. The game's own draw is unchanged. Two Presents
later the buffer is copied and read without waiting. The largest triangle gives du/dx, du/dy, dv/dx
and dv/dy on screen (y down). When there is no turn, a negative du/dx means u is mirrored and a
negative dv/dy means v is (`screen: photo drawn as …` in the log; `photo_uv` and `photo_flip` in
`learnmore`). Only the sampling is mirrored. The layout's photo coordinates
(`LearnMorePlaced::photo_uv`, `cover_uv`, the viewer's zoom anchor `reader_photo_uv`) stay the
picture's own, upright. A turned mapping, nothing streamed out after five tries, or no draw within
300 frames is logged; the photo is then shown bottom row first, as every read so far found it.

**Live** (touch-dt r69 and r70, 1280×720, real clock, 30 fps cap; r70 is the committed build).
Every page streamed out a draw that covers the whole frame (NDC −1..1) and samples uv 0..0.9995 in
both axes, with `du/dx 0.4998 dv/dy -0.4998` and both cross terms 0, which reads "bottom row at the
top". The draw had 32 or more triangles in r69 (the buffer then held only 32) and 64 in r70, and
all of them agreed. Each page was compared with the game's own page (`learnmore off`):

| Page | Tour, station | Game's page | As stored (`learnmore flip none`) | Aegis (the draw's mapping) |
| --- | --- | --- | --- | --- |
| Greek House | The Urban Household 1/8 | upright | women upside down | upright: landscape pane, portrait, viewer, viewer zoomed 2.5× at a head |
| Gods of the Household | Perikles's Residence (a place, not a station) | upright | amphora foot first (the report) | upright: portrait, landscape pane (panned), viewer |
| Pottery Retrospective | Pottery in Athens 1/5 | upright | potter upside down | upright: viewer |
| Clay Extraction and Vase Shaping | Pottery in Athens 2/5 | upright | (not shot) | upright: portrait, landscape pane, viewer (r70) |

The portrait layout was forced with `learnmore orient portrait`, with a faked portrait phone in
the 1280×720 window, because the window wasn't held at a phone's width. A double tap in the
viewer at a head zoomed about that head. So the anchor maps upright coordinates as it should with
the flip. The menus' pictures are drawn the same way (docs/MENUS.md: stored bottom row first, r47).

### Stuck at Perikles's Residence (the person's log, 2026-11-26 19:28–19:36; explained below)

This was the world station's view, which only Q closes: see "World stations: the station view".
The original reading of the log follows.

From 19:28:50 to 19:36 the player didn't move. Every tap-to-walk switched to the stick fallback and
stopped with `cancelled: the game is paused`, which means the position didn't change for 10 frames
under a pushed stick. W/A/S/D from the phone's keyboard, Map (M) and Meditate (M held 1 s, 19:35:44)
did nothing either. Interact (E) and Esc still worked. E opened the place's Learn More five more
times, and Esc opened the pause (19:35:52). Read from the log:
- **The page stacks were empty** (`menus: top page ? (0)` after each Learn More closed). Aegis's screens
  weren't drawn (`cards on (on), not drawn none`), and nothing was hidden. Every page Aegis hid with the
  game's flag that day was popped by the game or shown again: the Travel Yes/No at 19:18:23 (answered
  Yes, popped) and the Options Yes/No at 19:19:51 (shown again at 19:19:54). The tour menu is covered,
  not hidden (method 2).
- **No key or stick of Aegis's was held.** The walk's E (19:27:01.02) is released 0.15 s later. The
  Learn More reader's Close is one Q, 90 ms down. Torch and Meditate are 1 s holds that end on their
  own. Each stopped walk clears the injected stick and buttons (`release_driver`). After the first
  stick walk, the XInput hook reports a connected, centred pad when no real pad is there
  (`g_synthetic`). That was already so from 19:14, through walks that moved.
- **What came before.** Walk #11 (19:26:58) went to "an icon" 9.8 m away and pressed E 0.6 s after
  arriving, which opened that place's Learn More (`station 0 of 0`, no tour id: a place, not a tour
  station). The person tapped audio (19:27:30), and closed the page through Aegis's reader at 19:28:43.
  From then on the player was frozen. Station 1's Learn More (19:23:58–19:26:55) had been closed the
  same way (audio also playing), and walk #11 moved normally right after it.

So the game was blocking movement, the map and meditation, but not interact or the pause. That
looks like a scripted or interaction state, not like anything Aegis held. What remains to try in the
lab: the same tour (Tours tab, item 0, the featured tour that evening; its station 1 was Learn More
tour id 100011982), the Perikles's Residence place near (643, 1234, 212). Tap its icon so the walk
presses E, play the audio, close the page with the reader, then try W, the stick and M.

## World stations: the station view (layout revision 24)

**The lock.** On the person's phone (2026-11-26, portrait), closing a place's Learn More twice left
the player stuck: at Perikles's Residence (above) and at the Greek house's "Gods of the Household"
(22:10–22:12, The Urban Household tour running). The camera stayed close on the place's subject, a
statue filling the portrait screen. The stick, tap to walk, M and Tab did nothing; Esc and E worked,
and E reopened the place's Learn More. Aegis's context read `explore`.

**The cause: the game's own station view, closed only by Q** (live, aegis-touch2 r29–r30, 1280×720,
real clock, 30 fps cap; the faked 440×956 pt portrait phone of the FOV runs, window 331×720).
- The Discovery Tour's *places* (a purple beam and "E Interact": Perikles's Residence at (643, 1234,
  212), Gods of the Household at (661, 1232, 213)) are world stations, not tour stations: their Learn
  More reads `station 0 of 0` with no tour id. E there turns the camera to the subject and holds it,
  with an info card whose legends are **E LEARN MORE · (mouse) HIDE · (mouse) LOOK · Q CLOSE**.
- In that view, W held 2 s left the player's position bit-identical; M and Tab didn't change the
  screen. E opened Learn More. Q on Learn More (the game's key, and what the reader's Close presses)
  closed the page and **returned to the station view**, not to the world. A right click (the
  info-card layer's Hide) hid the card: the context became plain `explore`, the camera still held
  (the person's `explore,info_card` → `explore` at 22:10:30). Q, with the card shown or hidden, ended
  the view, and W then moved her.
- In portrait the card's legend row is wider than the window: Q CLOSE is cut off at the right edge
  (only the Q key cap shows), and the phone's explore layer had no Q. So nothing on the phone could
  leave the view. The 16:9 window during the page's exit (`dialog,dialog_cards`, the dialogue pan's
  vswap) and the reader's Q were not the cause: the game's page (`learnmore off`, no phone, r29)
  closed into the same view.
- The person's later taps fit it: walk #3 (22:10:36) went to the statue "then interact" and the page
  opened 85 ms later (E in the view is Learn More; the explore layer's double tap is E too), and walk
  #4 saw `no movement from the keys`.

**Where the game keeps it** (static, ACOdyssey.exe 1.5.6; read live in r29–r30).
- DiscoveryModeManager (TypeInfo 0x5333a48, 0x490 bytes, vtable 0x431fd78; the instance at
  0x5afd758) byte **+0x239** is the view. The type DiscoveryModeIsWorldStationPlayingCondition tests
  it (0x26004a0: `cmp byte [manager+0x239], 0`; its neighbours test +0x23b, camera follow, and +0x23c,
  first person).
- The manager's delegate at +0x260 (0x25dfae0) begins a world station (the station's +0x77 set): it
  clears +0x23e and sets +0x239. The one at +0x280 (0x25dff10) ends a station: for a world station it
  clears +0x239, for a tour station it calls 0x258d3e0; then it sets +0x23e and +0x23a. Live, the
  bytes +0x238..+0x23f read `00 00 01 01 00 00 01 00` in the world and `00 01 01 01 00 00 00 00` in
  the view (the info card shown, hidden, or Learn More up), and went back at Q. A tour station's info
  card after its narration left +0x239 at 0 (r30, The Urban Household station 1).

**What Aegis does** (`src/world/station.cpp`, `walk_to.cpp`).
- **Context.** While +0x239 is set and the context is explore, Aegis adds `station`
  (`explore,station`, `explore,info_card,station`). Layout revision 24's `station` layer has a
  **Close** button (Q, primary, bottom centre above Learn more) and unbinds double tap, so a double
  tap can't reopen the view as it closes. Info card's Hide now shows an eye, not a cross.
- **Tap.** A tap to walk in the view presses Q (90 ms, as the reader's Close) and walks nowhere: the
  point was seen through the station's camera. The log says `walk: tap #n closes the station view
  (Q) instead of walking`. The next tap walks.
- **Move stick.** W/A/S/D (or arrows) held 0.25 s in the view, 0.5 s or more after it began, press Q
  once (`station: closing the station view (Q) for the move stick`). The game ignores them there
  anyway. This applies only while a phone's viewport is up (or in the lab): a desk player has Q.
- At most one Q per 1.5 s, only while the view is up and the context's first word is `explore`
  (not over Learn More, a conversation or a menu). Pressing Q is the game's own Close; Aegis calls
  nothing in the game and writes nothing.
- **No reopening by a tap.** For 60 s after a view ends, a tap doesn't match an icon within 4 m of
  where the player stood when it began, and a walk that ends within 4 m of there doesn't press E
  (`walk: tap #n: no interaction, a station's view ended …`). The player still stands in the
  station's ring, so E would open the view again. The Interact button and the info card's Learn more
  still do.
- Both escapes follow `[touch] walk_to`. The checks: the condition's 14 bytes (and its rip-relative
  load of 0x5afd758), the begin handler's two stores and the end handler's test and store (13–14
  bytes each), once; the manager's vtable at every read. On a mismatch, no `station` and no Q.
- Lab verb `station` (the flag, the bytes +0x238..+0x23f, the Qs sent); `station off|auto` turns the
  word and the Qs off for A/B; `station close` presses Q as a tap would.

**Checked live** (r30 and r32, Gods of the Household, the faked portrait phone, Aegis's Learn More reader).
The sequence each time: a phone tap on the station's icon (the walk arrives and presses E: view,
`explore,info_card,station`), E (Learn More, `learn_more`), the reader's Close (back to the view,
`explore,info_card,station`), then one escape, then S held 1 s, M, Esc. Six sequences:
- Escape by a tap, three times: the view ended 0.1 s after the tap (`station: the station view
  ended`), `explore`.
- Hide (right click), then a tap: `explore,station` after Hide, then `explore`.
- The move stick (D held 0.8 s): `explore`; the rest of the push moved her.
- Close (Q).
- After each, S moved her 1.5–5 m in 1 s, M opened the map and Esc closed it back to `explore`.
- Perikles's Residence once, as in the person's log: Learn More, Listen, the reader's Close (back to
  the view), then W held 1 s: `explore`, she moved 6 m, M opened the map.
- A/B with `station off`: after the reader's Close, W held 2 s didn't move her, M and Tab did
  nothing, and the context read `explore,info_card`, then `explore` after Hide: the person's lock.
- After a close, a tap on the statue 2.4 m away walked there without E (`no interaction, a
  station's view ended 26 s ago 2.4 m from there`) and the view stayed closed. (The window was 30 s
  then; two taps on the station's icon 31 and 33 s after a close walked to it and reopened the view,
  so it is 60 s now.) With 60 s (r32), a tap on the station's icon 16 s after a close walked to the
  ground under it (`walk: #5 to the ground …`, no E) and the view stayed closed; the full sequence
  above (tap escape) ran once more on that build.

Not checked: a real phone; a gamepad's B or stick in the view; landscape (the legend row fits
there, and the Close button is the same layer).

## Climbing (context `climb`, layout revision 29)

The person, on a phone in the Discovery Tour: "We need on screen controls for climbing up/down." The stick
moves her on a wall, but nothing on the phone pressed the keyboard's climbing keys.

### The keys (live, aegis-touch2 r53–r56, Odyssey 1.5.6, default bindings)

- **Options > Controls** shows the keyboard map with **Climb Up: Shift**, **Climb Down / Crouch: C** and
  **Dodge: Space**. **Customize Controls > Navigation** lists Move Forward/Backward/Left/Right (W S A D),
  **Climb Up (Shift)**, **Climb Down (C)**, Crouch (C), Walk (Ctrl), Auto Movement (Z). The page has no
  eject, back-eject, drop or let-go entry. (Space is Dodge on foot, so it is not a climbing key on the
  keyboard.)
- **Climb Up (Left Shift) starts a climb.** At a wall's foot, W held 2.5 s walked into it and stayed on
  the ground (r55); Shift+W climbed it (r54: 266.6 → 273.8 m in about 2 s). On the wall, Shift alone (a
  tap or 1.5 s) did nothing. W alone climbed (+3.4 m in 1.5 s), Shift+W climbed too, and Shift+A or
  Shift+D moved her along and up the wall between holds (r55, r56).
- **Climb Down (C) lets go.** On the wall, each C tap (300 ms) let go to the hold below (279.8 → 276.8
  → 271.3 m, r55). C held 2–2.5 s took her to the ground (271 → 266.6 m). On a perch (a banner pole), a
  C tap hung her from it.
- **No legend.** While climbing the game drew no key prompt. With a phone up, Aegis's key-prompt filter
  dropped no glyph in `explore,climb` (r56, `prompts`: 0 glyphs, 0 texts), and screenshots without a
  phone showed none either. So the phone's buttons are the only on-screen hint.

### What Aegis reads (static and live)

- **The mode.** The player's Human (TypeInfo size 0x6f0, vtable 0x4260010) holds a dword at +0x2b8. It
  reads 1 on the ground, 2 on a wall and 0 in between (r54–r55, polled every 40 ms from the host with
  `/proc/<pid>/mem` through climbs, drops, a roof, a jump off a stall and a seated whistle). The 0 cases:
  a leap between holds (0.3–0.5 s), a perch on a pole (for as long as she stays), a mantle or vault, a
  fall until landing, and the seated idle after Whistle (X held). Climbing a 13 m wall read 2 throughout
  (r54: 3.3 s to 9.3 s, 267 → 280 m). At the top she stood on the roof and it read 1.
- **How it was found.** Snapshots of the player's Entity, its components and the objects they point to,
  taken on the ground (standing, crouched, on a ledge) and on a wall, were diffed. Bytes that agreed
  within each class and differed between them were then polled through the sequences above. Human +0x2b8
  was the only one that kept to "on a wall". Others either followed it only on the wall (KinoComponent
  +0x309), stayed set on a roof (the navigation's +0x175/+0x1aa), or were set during mantles too
  (CapsuleComponent's +0xa3).
- **The chain** (static, checked live). The player Entity is `[[base + 0x59ea880] + 0x8]` (walk_to.cpp).
  Its component array is at +0x98, and the byte at +0x1d2 (49 live) indexes BhvAssassin (vtable 0x426b5c8,
  docs/PORTS.md). BhvAssassin +0x30 is the Human, whose +0x8 and +0x2b0 both point back to the Entity.
  Human's vtable slot 15 (0x209f7a0) calls 0x209f860, which copies +0x8 into +0x2b0 and clears +0x2b8 (and
  0x20a1420 clears it again). The writer of 2 was not found statically: these are only the setup and the
  reset.

### What Aegis does (`src/world/climb.cpp`)

- **Context.** While the context's first word is `explore`, Aegis adds `climb` once the mode reads 2 and
  keeps it through 0, so a leap or a perch doesn't drop the buttons. It leaves at 1 (she is on the
  ground) or after 15 s of 0, which covers a long perch and a seated idle reached from a wall. Examples:
  `explore,climb`, `explore,station,climb`. The words are ordered station, climb, then hud_game. Live
  (r56), the context followed the mode within 70 ms (`climb: on a wall (mode 2)` →
  `quiver touch: context explore,climb`).
- **Layout revision 29.** `climb-landscape` and `climb-portrait`, `when` context `climb`. **Climb up**
  (Left Shift, primary) and **Climb down** (C) are 56 pt held buttons (key down while the finger is down,
  as the keys are read: Shift+stick climbs, a C tap steps down and C held climbs down), `avoid: move`.
  - Landscape: a row to the left of Interact (offset −64 and −128). The stick's zone is at the other end,
    and the column above is the explore-tools' (hud_game).
  - Portrait: a column above Interact (offset −64 and −128, Climb up nearest the thumb). A row would
    reach the 280 pt stick zone on a 375 pt phone.
  - No hand variants: Interact and the stick don't move with the hand.
  - Explore's tap, double tap, drag, pinch, stick and Interact stay.
- **The HUD.** The tools tray's button sits above Interact, where portrait's column goes. While `climb`
  is in the context the tray stays shut and its button and item (`hud.<n>.tools`) are left out. Live
  (r55, r56): the items went `compass, tour, tools` → `compass, tour` on the wall and back on the ground,
  in both orientations.
- **Checks.** At init: 20 bytes of 0x209f860 (the +0x2b0 copy) and 6 bytes (the +0x2b8 clear), and
  Human's vtable slot 15. At every read: the Entity's, BhvAssassin's and Human's vtables, and Human's two
  back pointers. On a mismatch there is no `climb` (`climb: off, signature mismatch at +…`). Aegis calls
  nothing in the game and writes nothing.
- **The parkour walk** (`[touch] walk_parkour`, docs/PORTS.md "Parkour for tap to walk") reads the
  same mode (`climb_mode()`): on a wall it climbs with W and Shift, and above a lower target it climbs
  down with C (live r60: from 10.25 m up a wall, C reached the ground in 2.6 s).
- **Lab verb** `climb`: the mode, the reading, the Human's address and the count of climbs.
  `climb on|off|auto` forces the word on (as if on a wall), off, or back to the game's mode. Screen
  detection's room for context filters went from 6 to 8: the seventh is this one.

### Checked live (aegis-touch2 r55–r56, Gods of Olympia, Phidias's Workshop, 1280×720, real clock)

Faked phones: `quiver touch viewport landscape_right` and `portrait` (852×393 and 393×852 pt), with
`--items --streams --groups`. The hub had revision 29 from Aegis.
- **Landscape** (r55, r56): Shift+W at the workshop's wall and at the balustrade read `explore, climb`.
  W, Shift+W and Shift+A/D moved her on the wall. C taps stepped down. C held took her to the ground and
  the context went back to `explore`.
- **Portrait** (r55, r56): the same at the same walls, with `explore, climb` on the wall and `explore` on
  the ground.
- **Tap to walk on a wall** (r55): no walk. A tap on the wall in front was refused as the player (5.6 m,
  slope 86°). Three taps on the ground 16–26 m below were refused as steep (the pick read 70–73° there), so
  she stayed on the wall. These are the walker's own rules, unchanged.

**Not checked.**
- A real phone: placement, and that its held buttons send Left Shift and C (the lab pressed the same keys
  with `quiver lab key`; `quiver touch action` can't press a key-bound button).
- Revision 1029, for phones without streams. It is generated as before, and the climb layers are the
  same in it.
- Swimming, a horse and ladders. Mounting failed in the lab, and on a horse the mode wasn't read.
- Whether a C held through the landing toggles Crouch, which is also C.
- The gap: Climb up shows only once she is on a wall, but starting a climb from the ground needs Shift
  too. Since layout revision 30 a hard push of the stick holds Shift (below), and a tap on a wall walks there.

### Push the stick hard to run and climb (`[touch] stick_run`, on; layout revision 30)

The person chose this for the gap above: while the move stick is pushed near full deflection, Aegis
holds Left Shift, so a hard push free-runs (high profile) and climbs what she meets, as a controller's
high profile does.

**What Quiver sends** (Quiver master b323df0, 2026-11-29; read in its source and TOUCH-SDK §3.2, §5, §6,
static). Until then a stick couldn't chord its keys with an action, and an action stick sent only
`value = x · 32767` with no point. Now a stick binds one axis (`keys` or `pad_axis` left/right), one
`action`, or a chord of one of each. On an action the phone (`TouchDeck.swift`, `DeckStick.out`) sends
a Press as the thumb lands (value 0, x = y = centre), a Value on each move (`x`, `y` the stick, each
−1..1 as 0..65534 with 32767 the centre, down positive; `value` the magnitude 0..32767) and a Release
as it lifts. The mod gets value / 32767 and x, y / 65535. The `keys` part is pressed past 0.38 of the
radius, as before. The Values come from SwiftUI's drag `onChanged`, so a thumb pinned at the rim
sends none, which is the normal way to play (hence the keys in the 300 ms rule below).

**Layout (revision 30).** The explore-move layers' stick is the chord
`[{"keys": ["KEY_W", "KEY_A", "KEY_S", "KEY_D"]}, {"action": "dt.move"}]`, in landscape and portrait.
The keys still drive her with no added latency; the action only says how hard. Revision 1030 (phones
without streams) has the four W/A/S/D buttons there as before, so no `dt.move`. `quiver touch
validate`: 31 layers, 75 widgets.

**What Aegis does** (`src/world/stick_run.cpp`; `[touch] stick_run=on` by default, Options "Push the
stick hard to free-run").
- From a deflection of 0.9 Aegis asks the keyboard queue (`odyssey_key_queue::set_run`) for Left
  Shift; below 0.8 it lets go. Between the two it keeps what it had.
- It lets go at once on the stick's Release, when the context isn't `explore…` or is a station's
  view (a push there closes the view), when a tap's walk is under way, when the queue drops it, and
  with `stick_run=off`.
- **The quiet stick.** It also lets go when no Value has come for 300 ms *and* none of the chord's
  W/A/S/D is held. A thumb pinned at the rim sends no Values, but its keys stay down until it lifts,
  so this only catches a lost Release. The keys are read with `GetAsyncKeyState`, the keyboard state
  Wine keeps from X. That is where the host's injected keys land (the phone's chord, `quiver lab
  key`) and a physical keyboard's too. They are looked up by scan code (0x11, 0x1e, 0x1f, 0x20 through
  `MapVirtualKeyExW`), so another layout reads the keys the phone presses. The keyboard queue's own
  keys go straight to the game's raw-input producer and never show there. Checked at Present, so the
  let-go comes within a frame of the last key coming up once the 300 ms have passed. The queue drops it
  on a focus loss (its `interrupt_route`), when a walk begins (`begin()`: the walk owns the queue's
  keys) and when it loses the game's keyboard queue. While the stick is still hard, the next Value
  or Present asks again.
- A Value without a point (a phone app from before b323df0) is ignored, so it never presses Shift.
- The queue's Shift is a separate bit beside the walk's keys, and is refused while a walk owns the
  queue. As for the walk's keys, the queue never presses Shift while the player physically holds it
  (`GetAsyncKeyState`; the climb layer's Climb up). When the player presses Shift while the queue
  holds it, the queue gives up its claim without sending a key-up, so the player's release is the
  game's. Once the player's Shift is up and the stick is still hard, the queue presses it again
  (`run_tick` at Present).
- Lab verb `stick_run`: the stick as Aegis last heard it (down, hard, the deflection, ms since the last
  Value), whether Shift is held, the queue's view (wanted, owned, physically down), counts, and why
  Shift was last let go. The log says `stick_run: Shift held (1.00)` and `stick_run: Shift let go
  (<why>; <deflection>)`.

**Checked live** (aegis-touch2 r66, 2026-11-29, Athens in the Discovery Tour, the tour's avatar,
1280×720, real clock, 30 fps cap). The phone was faked with `quiver touch viewport landscape_right
--items --groups --streams`, and the hub had revision 30 from Aegis. The stick's action was driven
with `quiver touch action dt.move --phase press|value|release --stick x,y`, a Value every 80–100 ms
from a loop on rayblaster. The chord's keys part was `quiver lab key w --down`, since `quiver touch
action` sends only the action. Positions came from `where`, the mode from `climb`, Shift from
`stick_run`.
- **Hard on open ground (test 1).** At 1.0 Shift was held within the first Values (`held`, the queue
  owning Shift), and at 0.85 it stayed held. At 0.6 it was let go (`eased off`). The speed didn't
  change: 6.40 m/s with W alone, 6.12 m/s with W and the stick at 1.0, 6.24 m/s at 0.6. A physical
  Shift_L + W gave 6.25 m/s too. So on flat ground W is already this avatar's top speed, and Shift's
  effect is free-running (below), not speed. Whether the story's Kassandra/Alexios sprints faster was
  not checked (story saves aren't used).
- **Hard at a wall's foot (test 2).** At the terrace wall north of the pottery yard (foot at 519.3,
  1858.7, 207.6), W alone held her at the foot for 3 s in mode 1. From the same spot, W with the stick
  at 1.0: she jumped at the wall (mode 0, up to 210.1 m) and was on it 3.6 s later (mode 2,
  `explore, climb`, hanging at 209.1 m under the ivy). At a ledge nearby (521.6, 1854.1, 209.1), with
  `stick_run=off` W and the stick at 1.0 left her there for 7 s in mode 1. With it back on (a live
  reload), from the same spot, she climbed to 215.6 m in about 3 s and ran on over the top (mode
  2 → 1 → 0 → 1, 217.1 m before dropping off the far side).
- **Release and the 300 ms rule (test 3, r66, before the keys counted).** With no W held, Values
  stopped: Shift was still held 258 ms after the last Value and let go by 508 ms. It was held again
  on the next Value, and let go on the Release (`released`).
- **The quiet stick with its keys held (aegis-touch2 r67, same setup).** W held, the stick at 1.0 for
  seven Values, then none: Shift stayed held (`keys` true, the queue owning Shift) for 8.9 s, sampled
  every 0.6 s, until W was lifted without a Release. Aegis let go at 22:05:31.228 (`no Value for 300 ms
  and no W/A/S/D held`), 211 ms after `quiver lab key w --up` was issued (it returned 102 ms after
  that line). With W held, a Release let go 8 ms after it was sent (`released`). The pause (Esc, context `menu_cards`) let it go (`not in explore`);
  back in `explore` with the stick still hard, it was held again.
- **`stick_run=off` (test 4).** The Values arrived (deflection 1.00) and nothing was held. The ledge
  above is the behaviour.
- **Climb up with the stick hard (test 5).** At a ledge's foot, without W: the stick at 1.0 (the queue
  owning Shift), then a physical Shift_L down (`quiver lab key Shift_L --down`, the key Climb up
  sends). The queue gave up its claim (owned false, physical true). The stick lifted and Aegis let go
  without a key-up. Then W with the player's Shift climbed (mode 2, 207.9 → 213.1 m), so the game still
  had the player's Shift. In the other order (the player's Shift first, then the stick), the queue
  didn't press. When the player's Shift came up it pressed (owned true), and the stick's Release let
  it go.
- **A tap's walk.** With the stick at 1.0 and no W (held keys would cancel the walk), `walk_to`
  started an engine walk, and Shift was let go 13 ms later (`dropped by the queue`). When the walk
  arrived 0.9 s later it was held again, since the stick was still hard.

**Not checked.**
- A real phone: the phone app has the action stick (b323df0), but this is untested on a real phone,
  including that the host's injected W/A/S/D show in `GetAsyncKeyState` on the person's stream as they
  do in the lab (where `quiver lab key` stood in for them).
- Portrait (the same widget and code; only landscape was faked), focus loss (no way to take focus in
  the lab), the station view's exclusion, and the story's characters.

## Field of view (pinch, layout revision 20)

The person asked for a pinch that changes the camera's field of view on the phone, and then that
it not be saved. `src/world/fov_touch.cpp` ([touch] fov=pinch) does it for the session only.

### Where Odyssey keeps it (static, Odyssey 1.5.6)

- **The option.** Options → Field of View is a FieldOfViewOptionViewModel (TypeInfo size 0x2b0,
  vtable 0x443a7a0, constructor 0x2e62f80), one of the float family in `world/menus.cpp`. Its
  deserialiser (slot 2, 0x2eb7ad0) reads value, min, max and step into +0x298..+0x2a4 from the
  page's data, so the range is not in the code.
- **The live value.** ACOdyssey.ini's `[Options] FOVScale` (the lab's: `FOVScale=1.00000`,
  `AutoFOV=0`) is read by the ini loader 0x36f396b: GetPrivateProfileStringW on the key (UTF-16
  string at 0x449f558, its only reference), then `cvtsd2ss; movss [rbx+0x344]` (0x36f4671), where
  rbx is GameSetting from 0x18e1950 (`mov rax, [0x59f0ec0]; ret`). GameSetting's reflection table
  names +0x344 `FOVMultiplier` (CRC32 0xc8adf5ef; TypeInfo size 0x3b0, vtable 0x4168228). AutoFOV
  goes to +0x396.
- **Who reads it.** The 121 calls of 0x18e1950 were searched for a +0x344 access within 0x200
  bytes: the frame's camera data takes it every frame beside the camera's own angle (0x1a1815b,
  in 0x1a17ff0); photo mode copies it as it opens (PhotoModeManager +0x288, 0x2c3afcb); the
  Options page's Reset writes 1.0 (0x2f1bfc6) and a view model compares with 1.0 (0x2e935b0); a
  telemetry line prints it (0x2c314ba).
- **The option's setter** (0x2f27860, the float family's "Value") stores +0x298, calls the vm's
  slot 32 (a no-op for this type), notifies property 0xdcb67730 and runs the option's listeners
  (+0x148, each one's slot 25). None of the functions above is that listener, so the Options
  page reaches GameSetting another way (probably through its binding); Aegis does not use it.

### What Aegis does

- **No option, no save.** Aegis writes GameSetting +0x344 only: never the option's setter, the
  page or the ini. It keeps `saved` (the value the game holds while Aegis has written nothing)
  and `session` (the pinched one).
- **Where the session's view shows.** While the context's first word is `explore`, `ikaros`,
  `meditate` or `photo`. Every other screen gets `saved` back at its first Present: menus (so
  the pause, quick settings and the Options page show and keep the saved value), the map,
  dialogue and cinematics, Learn More, loading. Back in the world the session's value returns.
- **The game's own writes win.** If +0x344 holds anything but what Aegis wrote, the game set it
  (Options, Reset, an ini reload): that becomes `saved` and the pinch is dropped.
- **When it ends.** The phone leaving (an empty viewport), `[touch] fov=off`, and
  DLL_PROCESS_DETACH put `saved` back.
- **The gesture.** The explore layer binds `pinch` to `{"action": "dt.fov", "at": "point"}`, a
  pinch alone on an action (TOUCH-SDK §5): Press, Values with value = log2(span / span0) / 8,
  Release. Each Value sets scale = scale at Press / 2^(8 × value), so spreading the fingers to
  twice their span halves the scale (a narrower view, things bigger), clamped to the range
  (below: the option's in landscape, wider in portrait). A gesture ends after 250 ms without a
  Value; a later Value carries on from the same anchor, as on the map. The drag stays the
  camera's mouse motion.
- **Older phones.** Revision 1020 has `"pinch": null` in explore, as before (map_touch.cpp's
  variant builder calls `fov_touch_old_layout`).
- **Checks.** At init: the getter's 8 bytes and the ini loader's 15 (so +0x344 is still
  FOVScale); at every use: GameSetting's vtable, a writable page and a finite value in 0.3..3.
  On a mismatch nothing is written and `dt.fov` does nothing.

### Portrait: a wider range

The person, pinching out on the phone in portrait: "the most zoomed-out view still feels a bit
claustrophobic". The cause is Odyssey's projection.

**Odyssey keeps the vertical angle (Hor+), live.** aegis-touch2 r27–r28 (1280×720 display, real
clock, 30 fps cap, a faked 440×956 pt portrait phone with `video` = `screen`, so the window was
held at 331×720, aspect 0.46). `fov` reports the frame camera's vertical angle, its aspect and
the horizontal angle from them (`frame_hfov_deg`):

| scale | vertical | horizontal, portrait 0.46 | horizontal, 16:9 | horizontal, phone landscape 2.17 |
| --- | --- | --- | --- | --- |
| 1.0 | 50.3° | 24.4° | 79.7° | |
| 1.15 (the option's max) | 57.8° | 28.5° | 89° | 100.4° |
| 2.0 | 100.6° | 57.9° | | |

- The vertical angle at a given scale was the same at 16:9 and 0.46, so a portrait phone saw
  about a quarter of landscape's width.
- The vertical angle is the camera's own angle × the scale. That angle was 50.3° or 45.0°
  depending on the camera's state. The same run gave 50.3° at first and 45.0° a minute later
  with the scale unchanged (1.6 → 72.0°, 2.0 → 90.0°, 2.4 → 108.0°), and 50.3° again after
  photo mode. So every angle here is ±10% with the camera's state.
- The game takes any scale: a probe at 2.9 gave 130.5° (base 45°). It doesn't clamp, so the
  cap below is taste, not a limit.

**What Aegis does now.** The range's wide end follows the game window's real client aspect
(`display_real_client`, read each Present; the dialogue and menu slices' virtual 16:9 size
doesn't count):
- At 16:9 or wider: the option's 1.15, as before. A phone in landscape (2.17) already sees
  100° across at 1.15, and 16:9 sees 89°.
- Narrower: the scale at which the window sees 89° across (16:9's widest), taking the
  camera's angle as 50.3°, between 1.15 and the cap. 4:3 gets 1.45. Square gets 1.77.
  Portrait phones hit the cap.
- **The cap is 2.0**: 90–100.6° tall and 49–58° across in portrait, about twice the old width.
  Live sweep in portrait (1.0, 1.15, 1.4, 1.6, 1.8, 2.0, 2.4, 2.9): up to 2.0 the picture
  holds. 2.4 (108–121° tall) visibly stretches the top and bottom of the frame and shrinks the
  player. 2.9 is a fisheye.
- The zoom-in end stays 0.85. The saved value still widens the range if it lies outside.
- **Rotation.** When the window turns wider, the session's value is clamped to the new wide end
  at the next Present in the world. The log says `fov: the window is 2.173 wide: the session's
  2.000 clamped to 1.150`. Turning back to portrait keeps the clamped 1.15. The session value
  isn't raised again.
- The pinch's mapping, session-only semantics and checks are unchanged. The sanity range stays
  0.3..3.

**Checked live at 2.0 in portrait** (r27 with `fov probe`, r28 with the phone's pinch):
- The phone path: Press, Values −0.02, −0.08 and −0.2, then Release, gave 1.117, 1.558
  (= 2^(8 × 0.08)) and 2.0, the clamp. `range` read [0.85, 2.0] in portrait and [0.85, 1.15]
  in landscape and at 16:9.
- Nothing was missing at the frame's edges (the Urban Household courtyard: trees, walls,
  stalls). The game's CPU culling follows its own camera, which takes the scale.
- The camera pushed into a planter by turning it towards the wall: near leaves fade with the
  game's own dither, as at 1.0, and nothing clips into a wall.
- DLSS 220×480 → 331×720 and 2× FG (30 + 30, fail 0) throughout.
- The game's compass and station markers sit on their targets.
- Tap to walk: a tap at (0.3, 0.6) picked the ground 2.4 m away and arrived 0.97 m from it in
  0.7 s. The pick reads the frame's own depth through its own camera, so the FOV doesn't
  matter.
- Esc gave the saved 1.0 in the pause (`menu_cards`), and back in explore 2.0 again.
- **Photo mode** copies the scale at entry (+0x288) and multiplies its own angle by it. At entry
  the view matched the world's (100.6° tall). Its zoom then runs from 52.9° (wheel in) to
  149° tall (wheel out): its widest is 74.5° × the scale, against 85.7° at the old 1.15. 149°
  is a strong fisheye, but it rendered with DLSS and FG up. It is the person's own zoom in
  photo mode, so Aegis leaves it.

Not checked: a real phone (only the faked 0.46 window); a scene with long straight lines near
the edges at 2.0; Ikaros and meditation at 2.0.

Lab verb `fov probe <scale>` writes a scale outside the range (inside 0.3..3) until the next
`set`, `clear` or gesture. The status's `window_aspect`, `frame_aspect` and `frame_hfov_deg`
are new.

### Status and the check still to run

**Live, the integration pass (dev.30, touch-dt r56–r58, 1280×720, real clock, 30 fps):**
- The Options page's Field of View row (`menu options`, Display): value 1.0, min 0.85, max 1.15,
  step 0.01. `kFovMin`/`kFovMax` were right.
- `fov set 0.85`, `1.15`, `1`: `game` followed each time and the frame camera's vertical FOV settled
  at 42.7°, 57.8° and 50.3° (50.3° × the scale); screenshots showed the narrower and wider view
  with nothing missing at the edges; DLSS and FG stayed up.
- The phone path (`quiver touch action dt.fov`): press, Values 0.01 and 0.02 gave 0.895
  (= 2^(−8 × 0.02)); a Value of −0.05 clamped to 1.15; press/value/release counted. A Release
  sent without `--value` reads as value 0 and puts the anchor back; the phone sends the last
  value with Release (TOUCH-SDK §5), so that is only the CLI's default.
- Not saved: Esc gave `game` 1.0 at once (`fov: the saved 1.000 back (left the world)`), the
  Options row read 1.0, and back in explore `game` was the pinched 1.15 again. `viewport none`
  kept the pinch through the 3000 ms grace and then put 1.0 back (`fov: the phone left`, the
  display released in the same ms).
- Kill from explore with 0.85 written, and Quit to Desktop with 1.15 pinched: ACOdyssey.ini kept
  its hash and `FOVScale=1.00000` (last written 2026-11-26 11:20), and each relaunch read
  `saved` 1.0. `1.save` and `16.save` changed in those runs, but their write times match the
  game's own saves (the title screen, closing the Options page while 1.0 was restored, starting a
  tour), not a kill or the quit.

The original notes, before the live pass. Still open, in order of risk:
- whether a write to +0x344 changes the camera at once in the Discovery Tour (the static trail
  shows the frame's camera data reading it every frame, not how the angle is built from it);
- the option's real range (`kFovMin`/`kFovMax` = 0.85/1.15 are placeholders);
- whether anything writes FOVScale to the ini outside the Options page (the ini writer for
  FOVScale was not found statically; the lab's ACOdyssey.ini was last written at 11:20 on
  2026-11-26 despite many lab runs after, so exit alone does not seem to write it).

The integration pass (rayblaster, real clock, `[reflex] fps_limit=30`, Discovery Tour, explore):

1. Before launch, record `sha256sum` of the instance's `prefix/drive_c/users/steamuser/Documents/Assassin's Creed Odyssey/ACOdyssey.ini`
   and its `savegames/.../5059/*.save`, and the ini's `FOVScale`.
2. Options → Display (or Controls), with `quiver lab call <i> menu options`: the Field of View row
   (FieldOfViewOptionViewModel, family 2: value, min, max, step). Put min/max into `kFovMin`/`kFovMax`
   if they differ. Leave the Options page with Esc and no changes.
3. In explore: `quiver lab call <i> fov`: `sig` 1, `game` = the ini's FOVScale, `saved` the same,
   `context` "explore", `frame_fov_deg` the camera's vertical FOV.
4. `fov set <min>`, `fov set <max>`, `fov set 1`: each time `game` follows, `frame_fov_deg` changes
   in the next frames, and a screenshot (`--settle 2`) shows a wider / narrower view with no missing
   geometry at the edges. Check `quiver lab status` / pharos log for DLSS and FG staying up.
5. The phone path: `quiver touch viewport landscape_right --streams --items --groups --lab <i>`
   (status shows revision 20; without `--streams`, 1020), then `quiver touch action dt.fov --phase
   press --at 0.5,0.5 --lab <i>`, several `--phase value --value 0.05` (and −0.05), `--phase release`.
   `fov` counts press/value/release; `session` = saved / 2^(8 × value), clamped.
6. Not saved: Esc (pause; `fov` shows `game` back at `saved`, log `fov: the saved … back (left the
   world)`), open Options: the Field of View row shows the saved value (`menu options`); Esc out;
   back in explore `game` returns to `session`. Then `quiver touch viewport none` (the phone
   leaves): `game` = `saved`, `session` 0.
7. Pinch again, then kill the game from explore (`quiver lab kill`), and once more quit through
   Quit to Desktop; after each, the ini's and saves' hashes are unchanged and a relaunch's `fov`
   shows the old `saved`.
8. A changed option: pinch, then pause → Options → Field of View to another value, back to explore:
   `saved` is the new value and the pinch's `session` returns on top of it (Aegis had restored before
   the page opened, so the game's write is just tracked). Put the lab's option back to its value from
   step 1.

## The HUD (`[touch] hud`, aegis; layout revision 25)

On a phone that presses items, Aegis draws the world's HUD itself (`src/world/hud.cpp`, drawn by
`src/ui/hud.cpp`) and leaves the game's compass and tour panel out of the frame. The person's
choices (2026-11-28, the hud-odyssey mockups, L3/L4 and P3/P4 with the L2/P2/P4 tray and card):

- **The compass is a heading strip.** N/NE/E… marks, the compass's icons, the tracked one largest
  with a distance pill under it, and clamped at the strip's end with a chevron when it is off the
  strip. Landscape: the top centre. Portrait: the top row, between the phone's Pause and its menu
  button. A tap opens the map (M; refused outside explore).
- **The tour chip** (emblem, title, station pips, done/total; 48 pt): beside Pause in landscape, on a
  second row in portrait. A tap toggles **the card**: the category when known, the title, the pips and
  "Tour Stations n/N", "Next station 26 m", and Map (M) and Tour menu (Tab). The card opens by itself
  for 4 s when a tour starts and when a station is done, and closes 6 s after the last touch on it.
  The automatic card waits until the HUD has shown for 0.8 s (a tour starts at the guide's tour card,
  just before the guide's conversation; a station is done during its narration), for up to 60 s, and
  waits again if the HUD goes before it closes. The tour read active or a station count changing within
  10 s of the tracker appearing (a load) opens nothing.
- **The tools tray** at the bottom right, above Interact: Tours (Tab), Ikaros (V), Photo (F3), Torch
  (`dt.torch`) and Meditate (`dt.meditate`), the explore layer's old actions. No Map button: the
  strip and the card's Map open it.
- **The move stick stays the phone's**, bottom leading (300×200 pt landscape, 280×200 pt portrait).
  Nothing of the HUD's covers its zone (`hud_phone().stick`; the preview fails when an item does):
  - landscape: the card opens to the right of the zone (under the strip) when it would reach it, and
    the tray's row opens to the left of its button, raised above the zone if needed;
  - portrait: the tray opens as a column above its button (a row to its left would cross the zone);
  - the card and the tray are never open together (one closes the other).

  On the phone the stick's zone is a widget above every item (`TouchDeck.swift`: items under the
  widgets in the deck's stack), so a drag that starts there is the stick's whatever is drawn (static).
- **While the game's own card or a station's view is up** (`tour_card`, `info_card`, `station`), the
  tray's button is off: their buttons (Learn more, Start tour, Close) sit at the bottom centre. The chip
  and card stay in landscape with a station's info card (it sits at the bottom left, its Hide 56 pt down
  at the top leading corner), and go in portrait, where Hide and Close are on the chip's row. The
  guide's tour card fills the top left, where the game's tour panel is: there the chip goes and the
  panel's cut is off (live, touch-dt r72: the cut took the card's title and photo). In portrait beside
  a guide Aegis's HUD isn't drawn at all (the tour card may reach into the compass's band; not checked
  live).
- **Items** `hud.<serial>.<key>`: `compass`, `tour`, `card` (the card's body: a tap there keeps it
  open), `card.map`, `card.tours`, `tools`, `t.tours`, `t.ikaros`, `t.photo`, `t.torch`,
  `t.meditate`; `.r` copies for the right eye in stereo. Every one is at least 44 pt; `radius` is the
  cards' 12 pt corner. The serial goes up whenever the card or the tray opens or closes, and a tap on
  the card's or tray's cells from another serial is dropped. The card's body is sent before its
  buttons, since the phone stacks items in order (the last on top).
- **Item taps win over the walk** (TOUCH-SDK §9.6, "Priority on the phone: widgets with `avoid: none`,
  then items, then the layer's gestures"; `TouchDeck.swift` puts the items above the picture's
  gestures). The lab can't press items (it has no phone), so this is static.
- **Stereo:** drawn in both eyes at the same place (screen depth), as the other Aegis cards.

### Older phones and `[touch] hud=game`

The layout's explore layer now keeps only Pause and Interact (and the stick layers). Map, Tours,
Ikaros, Photo mode, Torch and Meditate moved to the `explore-tools` layer, `when` context
`hud_game`. Aegis adds the word `hud_game` to an explore context whenever its HUD isn't drawn:
`[touch] hud=game`, a phone without items, the game not 1.5.6, or the HUD's hooks not yet in. So
such a phone gets today's buttons. Revision N + 1000 (phones without gesture streams, built by
`map_touch.cpp`'s `load_layouts`) turns that `when` into `explore`: those phones always get the
column.

### What Aegis reads (static, ACOdyssey.exe 1.5.6)

Names come from the TypeInfo and reflection tables; property names by CRC32 where one matched.
- **HUDCompassModule** (vtable 0x4417f20; its update, slot 36, 0x2e54cd0). 0x2e58510 stores the
  camera's position at +0x1f0 and the view's direction, x and y normalised, at +0x23c. 0x2e59cc0 walks
  the compass's entries and calls each one's slot 14. The entries:
  - **HUDCompassIconData** (vtable 0x44221b0, slot 14 = 0x2e54ba0): +0x08 the module, +0x18 its view
    model (a handle), +0x21 out of range (0x2e599c0 sets it from the distance), +0x28 the icon's
    UIIconsController (a handle; its +0x48 is the icon type, the key of the module's icon settings at
    +0x370). The controller's vtable tells a custom marker (0x444f118) from entities (0x444ef08),
    positions (0x444f010) and dynamic locations (0x444f220).
  - **HUDCompassCardinalPointIconData** (vtable 0x4422258, slot 14 = 0x2e54b00): +0x2c its direction
    (x, y); its Angle is the signed angle from the view's direction to it.
  - **HUDCompassIconViewModel** (vtable 0x4422040, 0x50 bytes): +0x20 Texture, +0x30 Distance (from
    the camera, 0x2e5ccc0), +0x34 Range, +0x38 Angle (the signed angle from the view's direction,
    0x2b45780), +0x3c Height, +0x40 shown, +0x43 IsMarked, +0x46 the icon nearest the centre (its
    distance is the one the game prints), +0x47 hidden. The module's +0x260 is the compass's half
    width in Angle's units (an entry shows while |Angle| is below it: slots 18 and 19, 0x2e24fa0 and
    0x2e25bb0).
- **HUDDiscoveryModeTourTrackerModule** (vtable 0x4423d58; update 0x2e55170), its view model at +0x1f8
  (HUDDiscoveryModeTourTrackerViewModel, vtable 0x4423f08): +0x20 TourIcon, +0x28 TourTitle (a string
  id, `loc_text`), +0x2c StationCount, +0x30 the stations done (0x2e5d08c counts the tour's stations
  with +0x74 set, up to the first not done), +0x34 all done, +0x35 IsTourActive.

Aegis swaps those four vtable slots for its own (each checked against the function's first 16
bytes; any mismatch leaves the game's HUD), calls the game's, and copies what it needs. Nothing in
the game is written or called.

### How the game's HUD is hidden

Neither of the two ways phase 1 proposed was used:
- The hidden flag (0x18f7c20) crashed the game on the loading screen's hint widget (touch-dt r60,
  `src/world/loading_hint.cpp`), and SetVisible on page roots crashed too. It would also remove the
  compass draw that the screen detector reads as `explore`.
- Dropping draws: the compass's ticks and letters, its icons and its distance share the HUD's text
  shader, font atlas and sprite pair with the world's icons and every other label.

Odyssey draws its UI into a layer of its own, composited over the scene by one draw (PS
`ui-composite`, the layer at t85), as the dialogue pan uses (docs/PORTS.md). While the HUD is drawn,
that draw samples a copy of the layer with two rectangles cleared (`ClearView`): the tour panel at
the top left and the compass at the top centre (landscape), the top band and the panel (portrait).
Every UI draw still happens and is classified first, so the `compass` signal and every context are
unchanged. The rectangles are in units of the layer's short side / 1080, from the left edge or the
centre; `quiver lab call <i> hud hole …` changes them live:
- landscape: the panel 0–430 × 30–150 from the left, the compass ±380 × 10–120 from the centre;
- portrait: the panel 0–900 × 120–300 and the compass's band 0–1080 × 50–240, both from the left.

They were placed from the game's own HUD in the lab (below) and checked by screenshot at 1280×720,
1280×590 (19.5:9) and 332×720 (9:19.5): the panel's emblem, title and "Tour Stations n/N", and the
compass's line, icons and distance were gone, nothing else at the top was cut but the guide's tour
card (handled above). Off-screen pointers (the horse, a station at the screen's edge) are the game's
and stay. The cut costs one copy of the UI layer a frame while the HUD is drawn.

### Live checks (touch-dt r71–r73, 1280×720 display, real clock, 30 fps cap)

Faked phones: `quiver touch viewport --file` with 852×393 pt landscape (safe 59/21, the window held
at 1280×590) and 393×852 pt portrait (safe 59/34, 332×720), `items`, `streams` and `groups` on.
- **The reads against the game's HUD** (Pottery in Athens, then The Urban Household and Wine): the
  game showed "Pottery in Athens · Tour Stations 1/5" and the station 12 m away on its compass; `hud`
  read title id 100011884 → "Pottery in Athens", +0x2c 5, +0x30 1, +0x35 1, and one icon in range at
  12.48 m with +0x46 set. The half width +0x260 read 1.0472 (60° in radians: Angle is in radians). The
  cardinal point with direction (0, 1) read Angle −0.5012 with the view's direction (0.4805, 0.877),
  i.e. −28.7° against a heading of 28.7° from +Y: north is +Y, Angle is positive to the right. After
  stations, the count went 1/5 → 2/5 → 3/5 with the game's. A travel to another tour left the old one
  inactive (no chip), and the new tour read active (0/8, then Wine 0/5) at its guide's Start Tour.
- **Detection with the HUD cut** (each read by `screen` and the log): explore (signals still
  `compass`), photo,photo_compose, map / map_cards, menu_cards (Tab), ikaros, meditate, dialog,
  dialog_cards (narration, a guide's conversation), explore,info_card, explore,tour_card and loading
  (Travel).
- **Taps** (`hud tap`, the same handler as the phone's items): compass → the map (portrait and
  landscape); card.tours and t.tours → the tour menu; t.ikaros → ikaros; t.photo → photo mode;
  t.meditate → meditate (`walk: meditate (M held 1000 ms)`); t.torch → `walk: torch (T held 1000 ms)`
  and the torch lit; tour → the card; tools → the tray, and a tool closes it. `dt.walk_to` elsewhere
  still walked (landscape 0.9 m and portrait 0.9 m from the target, arrived) with the HUD up.
- **Automatic card:** after station 2's narration (`a station is done (2/5)`) and station 3's (with
  the info card up, landscape), it opened for 4 s; on Wine's guide, after the conversation (`a tour
  started (0/5)`). After each load the log said `the tour read active after a load: no card`.
- **Older phones:** a viewport without `items`/`streams` got revision 1025 and `explore, hud_game`
  (`quiver touch status`), and the game's HUD came back; `[touch] hud=game` (`cfg touch.hud game`)
  likewise, live.
- Not checked live: a real phone (item presses, the stick's zone), stereo, a world station's view
  (`station`), portrait beside a guide, the tray and card on a 440 pt phone (the preview covers it).

### Lab verb

`quiver lab call <i> hud` reports the option and why the HUD is or isn't drawn, the context, the
compass (the view direction, the half width, the heading, every entry with its type, controller,
Distance, Angle, flags and a cardinal point's direction), the tour (title id and text, stations,
done, flags), the card and tray, what is cut and the item regions sent. `hud on|off|auto` forces the
HUD without a phone or off; `hud tap <key>` taps an item; `hud hole landscape|portrait <i>
left|centre x y w h` and `hud holes landscape|portrait <n>` tune the cut.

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
  The dialogue cards above are built on that.
- **Select item N without the pointer.**
  - Dialogue: the number keys (live).
  - Lists: Up/Down move the highlight in dialogue choices.
  - Tabs: Q/E.
  - Dialogs: Space/Esc.
  - Map: right click on the icon.
