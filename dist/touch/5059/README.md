# Odyssey Discovery Tour: touch layout

`discovery-tour.json` is a Quiver touch layout (schema 1) for Assassin's Creed Odyssey's
Discovery Tour (`ubisoft:5059`) streamed full screen to a phone, in portrait and landscape
(Quiver `design/TOUCH-SDK.md` §9).

- **What the phone draws.** Odyssey draws its own menus, map, cards and Learn More, and the
  pointer drives them. The phone draws only the `overlay` buttons listed for the current
  context, inside `safe`, in the corners or at the bottom centre, so the same anchors work in
  both orientations. The phone's menu button is at the top trailing corner, so buttons there
  start 56 pt down.
- **Where the contexts come from.** Aegis reports them (`docs/TOUCH.md`), starting with
  `loading` at load. Before Aegis connects, or with no mod, only the `default` layer applies.
- **How it is delivered.**
  - `scripts/package-port odyssey` copies the layout into the mod as `touch.json`, and Aegis
    sends it with `quiver_touch_layout` at start.
  - Quiver's `mods/5059/touch/` default file can carry the same JSON for a game without the mod.

## Per context

| Context | Gestures | Overlay buttons |
| --- | --- | --- |
| `default` | tap = left click at the point, long press = right click, drag = camera, pinch = wheel | Back (Esc), Map (M), OK (Space), Interact (E) |
| `explore` | tap = `dt.walk_to` at the point, double tap = E, drag = camera (mouse motion ×2), pinch = `dt.fov` (a stream: Aegis zooms the camera's field of view for the session, spread = narrower; unbound for phones without streams) | Pause (Esc) top leading; a move stick on W/A/S/D (since revision 30 chorded with `dt.move`: pushed to 0.9 of its radius, Aegis holds Left Shift to free-run, `[touch] stick_run`), floating in its own bottom-leading zone (300×200 pt landscape, 280×200 pt portrait; `avoid: none`; four buttons for phones without streams); Interact (E). For a phone that presses items, Aegis draws the rest (`[touch] hud=aegis`, docs/TOUCH.md "The HUD"): a compass strip (tap: the map), the tour chip and its card (Map, Tour menu), and a tools tray above Interact (Tours, Ikaros, Photo, Torch, Meditate), all items `hud.<serial>.<key>` |
| `hud_game` (with explore): Aegis's HUD isn't drawn (`[touch] hud=game`, a phone without items); in revision N + 1000 (phones without gesture streams) the layer shows in every explore context | as explore | the `explore-tools` layer: Map (M), Tours (Tab), Ikaros (V), Photo mode (F3), Torch (`dt.torch`: Aegis holds T for 1 s) down the top trailing edge: quiet, `avoid: fade`; Meditate (`dt.meditate`: Aegis holds M for 1 s) just above the stick's zone, quiet |
| `climb` (with explore): the player climbs, hangs or perches (Aegis reads her locomotion mode; docs/TOUCH.md "Climbing") | as explore | Climb up (Left Shift) and Climb down (C), 56 pt held buttons: a row left of Interact in landscape (`climb-landscape`), a column above it in portrait (`climb-portrait`); Aegis's tools tray button stays out meanwhile |
| `meditate`: meditation from the Meditate button (the camera on the sky while time runs on, 7–8 s from the press) | none: there's nothing to choose, and nothing ends it early | a "Meditating" label (takes no touches) |
| `ikaros`: flying the eagle | drag = look and steer (mouse motion ×2); taps do nothing | Back (Esc) top leading; a stick on W/A/S/D (W dives, S climbs, A/D turn) bottom leading; Boost (Space), Hover (right button, held), Mark (left button) up the bottom trailing edge |
| `photo` (with `photo_compose` or `photo_edit`): photo mode | per sub-context | Back (Esc) top leading; Take photo (Space), Hide UI (middle button, the game's Preview) bottom trailing |
| `photo_compose`: photo mode's camera | drag = turn (mouse motion ×2), pinch = zoom (wheel 360/doubling); taps do nothing (a left click switches modes) | a move stick (W/A/S/D) bottom leading; Settings (left button) above Hide UI; Grid (G), Reset (R) top trailing |
| `photo_edit`: photo mode's settings list | tap = left click at the point (moves the focus point) | ▲/▼ select a setting (Ctrl + wheel), +/− change it (wheel) bottom leading; Camera (right button) above Hide UI; Preset ◀/▶ (Q/E), Reset (R) top trailing |
| `tour_card` (with explore) | as explore | Start tour (E), Close (Q) |
| `info_card` (with explore): a station's in-world card (title, photo, caption, "E LEARN MORE", "HIDE") | as explore | Learn more (E), Hide = right button (the card's only dismiss; it toggles; after a tour station's narration Q does nothing there) |
| `station` (with explore, and `info_card` unless hidden): a world station's view (a place's E Interact: the camera on its subject, the player held until Q, also after its Learn More closes; docs/TOUCH.md "World stations") | as explore, but a tap or a push of the move stick closes the view (Aegis presses Q; nothing walks), and double tap is unbound | Close (Q), primary, bottom centre above Learn more |
| `map` | tap = move the pointer only (hover)*; drag and pinch = `map.gesture` (one stream for one or two fingers: Aegis moves the map's camera under them, with momentum and a rubber band); double tap = `map.zoom_in` (×2 there); long press = `map.hold` (Go to Tour on a tour icon, else a marker there, or off if one is there) | Back (Esc); Clear marker (`map.clear_marker`), Filter icons (Tab: the game cycles Hide Completed, Hide All Icons, Tours Only, All Icons) and Photos (F3: All Photos / My Photos) down the top trailing edge, quiet; `avoid: none`. On a phone Aegis leaves the game's own legends along the bottom out of the frame (`[touch] key_prompts`, docs/TOUCH.md "Key prompts") |
| `map_card` (with map) | as map | Go to tour = right button where the pointer is |
| `menu` | tap = left click, drag = wheel (scroll), long press = right click (Details) | Back (Esc), `avoid: none` |
| `tour_info` | drag = wheel; taps do nothing (its legends aren't buttons) | Close (Q), Transcript (F), Audio (E), Hide text (Space), `avoid: none` |
| `story_end`: a tour's end screen ("STORY CANCELLED" or completed: Rating, Tags), the game's own page; Aegis says it while the top page is UGCQuestResultPage | drag = wheel; taps do nothing (its legends aren't buttons) | Exit (Esc; the game then asks "Exit story?") and Restart (F1) at the bottom, a quiet Report (F2) top leading, `avoid: none` |
| `dialog` (also any shot of the world without the HUD compass) | tap = left click (picks a choice; in narration it hides the subtitles); drag = `dlg.pan` (portrait: pans across the 16:9 shot) | Close (Q), Skip (Space), Learn More (E) |
| `dialog_cards` (with dialog): Aegis draws the choices as cards and sends each as a tappable item (`dlg.c<set>.<n>`); only for a phone whose viewport says `items` | tap = nothing outside the cards (the cards are items, pressed by the phone) | as dialog |
| `learn_more`: Aegis's own Learn More page (replaces `tour_info` while drawn); only for a phone whose viewport says `items` and `streams` | drag and pinch = `lm.gesture` (Aegis scrolls the text, pans the landscape photo, pans and zooms the photo viewer); tap = `lm.tap`, double tap = `lm.tap2` at the point; the page's controls are items (`lm.p<page>.<name>`) | none: Transcript, Listen, Photo and Close are drawn by Aegis |
| `confirm` | none (the dialog ignores clicks) | Yes (Space), No (Esc), `avoid: none` |
| `menu_cards` (instead of `menu`; with `confirm_cards` instead of `confirm`): Aegis draws the page itself (`[touch] menu_cards`; the Discovery Tour's pause, Yes/No dialogs, the tour menu's Tours tab and a category's tours) and sends its targets as items `mnu.<serial>.<key>` and its list as a scroll group; only for a phone whose viewport says `items` and `groups` | none (the items and the group take every touch) | none (the drawn screen has its own Back, Close, Yes and No) |
| `map_cards` (instead of `map` and `map_card`): the tour menu's Map tab (and M) while Aegis draws its tab bar, Close, Clear marker, the tour's card and its Go to Tour (`[touch] menu_cards`; landscape and, since revision 27, portrait; a phone whose viewport says `items` and `groups`) | as `map` (map.gesture, map.zoom_in, map.hold; tap moves the pointer, and resting on a tour icon brings up its card) | Filter icons (Tab) and Photos (F3), quiet, `avoid: move` (Aegis's bar, Clear marker, card and Go to Tour are items): bottom leading in landscape (`map-cards-landscape`); in portrait down the top trailing edge, the top leading one for the left hand (`map-cards-portrait`, `map-cards-portrait-left`), since Aegis's bar and the card's bottom sheet fill the bottom |
| `loading`: loading screens, and the launch (Aegis says it from load until the first screen is recognised, over the game's splash, and for the world before the game's first page); `loading,startup` while Aegis draws the startup screen for a portrait phone, whose whole screen is its item `ls.<n>.start` (Space); a loading screen's hint card has `lh.<n>.prev|next` (docs/TOUCH.md) | none (the items are Aegis's) | none |
| `rotate-hint` (portrait, over `menu`, `confirm`, `tour_info`, `dialog_game`) | as the context | a "Turn sideways to read this" label (takes no touches): these screens stay in a 16:9 box in portrait. Not over Aegis's dialogue cards (`dialog_cards`), which are drawn for the phone |

\* **Map tap.** A tap on the map only moves the pointer (`"tap": {"mouse_move": "point"}`, on
Quiver master and installed since 2026-11-25). A left click there would set a marker on the
tour icon, and the marker then hides the icon's card.

The person's map flow:

1. Pinch and pan: the map stays under the fingers and zooms out to the whole of Greece.
2. Tap a tour icon. The card opens while the pointer rests on it.
3. Tap **Go to tour**, or long-press the icon.
4. Tap **Yes**.

A long press anywhere else sets a marker. **Clear marker** removes it from anywhere on the map.
This works through the mod and was checked in the lab: hover → card, right click → Travel,
Space → travel and load (dev.14). Revision 11's map gestures were checked with the same events
fed to Aegis (docs/TOUCH.md, "The map").

With `[touch] map=off`, or a game other than Odyssey 1.5.6, Aegis turns `map.gesture` into the
older bindings: a left drag for one finger and the wheel for a pinch (360 per doubling).

**Older phone apps.** Only a phone whose viewport says `"streams": true` gets this file as it is
(revision 11). Aegis sends any other phone revision 1011, the same layout with the map's drag and
pinch bound as in revision 10 (`mouse_drag` left, wheel 360 per doubling). A phone app from
before gesture streams sends nothing for a pinch bound to an action.

In portrait dialogue (Aegis's `[touch] dialog_portrait=pan`), drag pans across the 16:9 shot
through the `dlg.pan` gesture stream (revision 14). Revision 1014, for phones without streams,
unbinds that drag as well.

The explore move stick (revision 19) is a zoned stick: an `overlay` stick's size is its zone, and
only quiver-mobile with gesture streams floats it there (`crates/quiver-mobile/src/touch.rs`). An
older app would float it over the whole overlay and take the camera's drag, so revision 1019 has
four held W/A/S/D buttons in its place (60 pt apart, the placer's 8 pt gap between them).

## Verification

- **Revision 30** (push the stick hard). The explore-move layers' stick binds the chord
  `[{"keys": ["KEY_W", "KEY_A", "KEY_S", "KEY_D"]}, {"action": "dt.move"}]` (Quiver b323df0: a stick
  chords one axis with one action, and an action stick sends Press, a Value per move with x, y and the
  magnitude, and Release). The installed `quiver touch validate`: 31 layers, 75 widgets. Live
  (aegis-touch2 r66, faked landscape phone with items, streams and groups): the hub showed revision 30
  from Aegis, and `quiver touch action dt.move --stick 0,-1` held Left Shift, which climbed a wall W
  alone didn't (docs/TOUCH.md, "Push the stick hard to run and climb"). Untested on a real phone.
- **Revision 29** (climbing). The person asked for climbing buttons; the game's keyboard has Climb Up
  (Left Shift) and Climb Down (C) (Options > Controls > Customize Controls, live, aegis-touch2 r53) and
  draws no legend while climbing. Aegis adds `climb` to explore while the player is on a wall, and the
  `climb-landscape` and `climb-portrait` layers hold Climb up and Climb down beside Interact. The installed
  `quiver touch validate`: 31 layers, 75 widgets. Live (aegis-touch2 r55–r56, faked landscape and portrait
  phones with items, streams and groups): the hub showed revision 29 and `explore, climb` on a wall,
  `explore` on the ground; Left Shift + W climbed, C taps stepped down and C held reached the ground, pressed
  with `quiver lab key` (the phone's buttons send the same keys; `quiver touch action` can't press a
  key-bound button). Placement on a phone was not seen.
- **Revision 27** (the map tab in portrait). Aegis draws its map tab in portrait too (docs/MENUS.md,
  "The map in portrait"), with its bar and the tour card's bottom sheet along the bottom, so the
  phone's Filter icons (Tab) and Photos (F3) leave the `map-cards` layer: `map-cards-landscape` keeps
  them at the bottom leading corner as in revision 26, `map-cards-portrait` puts them down the top
  trailing edge (hand right or both) and `map-cards-portrait-left` down the top leading edge (hand
  left), away from Aegis's Clear marker. The installed `quiver touch validate`: 29 layers, 71 widgets.
  Live (aegis-touch2 r42, a faked portrait phone with items, groups and streams): `quiver touch status`
  showed revision 27 and context `map_cards` on the portrait map. Where the phone draws the buttons
  was not seen (no phone in the lab).
- **Revision 26** (the map's filters). The game's map legends for its icon filter (Tab) and its photo
  filter (F3) had no phone button; the person asked for both once Aegis hides the legends on a phone.
  Live (touch-dt r77, the game's map in landscape): Tab cycles the icon filter, and its legend names the
  next one: Hide Completed, Hide All Icons, Tours Only, All Icons, then Hide Completed again (the person's
  "TOURS ONLY" was one of these). F3 switches the photos shown between All Photos and My Photos. Filter
  icons (Tab) and Photos (F3) are added to the `map` and `map-cards` layers; Aegis's revision 1026 (phones
  without streams) is built from this file as before, so both variants carry them. The installed
  `quiver touch validate`: 26 layers, 67 widgets.
- **Revision 23** (the Map tab's `map-cards` layer, dev.31). It adds the `map-cards` layer: the map's
  gestures with no widgets, for the context `map_cards`. The installed `quiver touch validate`: 24
  layers, 62 widgets. Live (touch-dt r63, a faked landscape phone with items, groups and streams):
  the log says `touch layout revision 23 for phones with gesture streams, 1023 for older ones`, the
  hub showed revision 23 and the context `map_cards` on the Map tab (docs/MENUS.md, "Map and
  Timeline"). A real phone has not touched it yet.
- **Revision 22, merged** (dev.30). One layout with revisions 19–22's changes: the explore move
  stick, the pinch on `dt.fov`, the `story-end` layer and the bare `loading` layer, `"rotation": "fit"`.
  The installed `quiver touch validate`: 23 layers, 62 widgets; Aegis's 1022 (rebuilt offline with
  map_touch.cpp's replacements and fov_touch's pinch) 23 layers, 68 widgets. Live (touch-dt r56–r57):
  the hub showed revision 22 for a faked phone with streams and 1022 without; the log says
  `touch layout revision 22 for phones with gesture streams, 1022 for older ones`.
- **Revision 22** (a bare launch). Aegis says `loading` from load (`screen_init`, when Quiver
  offers an SDK channel) until its screen detection recognises the first screen, so the phone
  draws no `default` buttons around the game's splash. The `loading` layer now lists no widgets
  explicitly. It validates with the installed `quiver touch validate` (20 layers, 57 widgets).
  Revision 1022 is the variant for phones without streams. Not yet checked live: the integration
  pass should see `context loading` in `quiver touch status` from the mod's connection.
- **Revision 21** (the tour's end screen). It validates with the installed `quiver touch validate`
  (21 layers, 60 widgets). It adds the `story-end` layer and `story_end` in the portrait rotate hint.
  The context comes from the person's log (2026-11-26 19:36: the top page after Quit Tour had
  UGCQuestResultPage's vtable, and its backdrop read `tour_info`). Not yet checked live. The layout keeps
  `"rotation": "fit"` until Quiver's NVENC-recovery fix is on rayblaster. Then switching it to
  `"resize"` is the only change left (docs/PORTS.md, Rotation).
- **Revision 19** (move stick). The person was stuck at Perikles's Residence: every tap's walk
  stopped after 0.5 s and asked for a stick as an escape (2026-11-26). In explore, a stick on
  W/A/S/D (`"keys"`) with a 300×200 pt zone at the bottom leading corner in landscape and 280×200 pt
  in portrait. Drags outside the zone still turn the camera. Held W/A/S/D cancel a tap's walk, as
  physical keys always have. Meditate moved up to sit 12 pt above the zone (`offset [0, -212]`).
  Interact is listed first, so the phone places it before the zone. Both variants validate with the
  installed `quiver touch validate`: 19 has 22 layers and 59 widgets, 1019 has 22 layers and 65
  widgets. Placement was checked with quiver-mobile's own `deck()`, built against
  `~/code/ubisoft-linux` on 2026-11-26, at 440×956 and 375×812 portrait and 956×440 and 667×375
  landscape, in explore and explore + info_card. Nothing was dropped. The zone stayed at the
  bottom, clear of Interact, and the stick rested in its corner. In portrait the card's Learn more
  moved up beside Meditate. A first try with a 290 pt portrait zone touched Interact on the
  375 pt phone and was pushed up the screen. The four 1019 buttons formed a cross. A real phone
  hasn't been tested.

- **Revision 17** (Learn More page). It validates with the installed `quiver touch validate`
  (19 layers, 57 widgets). The lab's hub got revision 17 from Aegis, with the context
  `learn_more` and the items `lm.p1.view … lm.p1.close` for faked phones with `items` and
  `streams`, portrait and landscape (aegis-touch2 r3, r6; docs/DIALOGUE.md section 7). The items and
  the stream were driven through Aegis's lab verb; a real phone has not pressed them yet.

- **Revision 16** (Meditate). Odyssey meditates on a held M (Options > Controls > Customize
  Controls > Interactions > Meditate; a tap of M is the map). Live in the Discovery Tour (Agora of
  Athens, touch-dt r30, real clock, 30 fps): a 500 ms hold opened the map, and holds of 650 ms to
  6 s meditated. There is no time wheel. The camera turns to the sky while time runs on to the next
  morning or night, then comes back, 7–8 s after the press. Nothing ends it early, and Esc only pauses it. The
  button's `dt.meditate` holds M for 1 s, from explore only. Aegis reports the shot as `meditate`
  rather than `dialog` (docs/TOUCH.md, "Meditation"). In r31, `quiver touch action dt.meditate`
  meditated (`meditate` for ~7 s, then `explore`). It was refused on the map, and `dt.walk_to`
  was refused during it. The hub showed revision 16 for a viewport with `streams` and 1016
  without. It validates with the installed `quiver touch validate` (18 layers, 57 widgets). Not
  checked: a real phone pressing the button, or its placement in the bottom leading corner.

- **Revision 15** (Torch). Odyssey toggles the torch on a held T (Options > Controls > Customize
  Controls > Interactions > Torch; a tap of T is Switch Melee). Live in the Discovery Tour (Agora
  of Athens, by day, touch-dt r25, real clock, 30 fps): holds of 300 and 500 ms did nothing, 800
  and 1200 ms lit the torch and put it away. A phone tap is too short, so the button sends
  `dt.torch` and Aegis holds T for 1 s (`src/world/walk_to.cpp`). Not yet
  verified live: `dt.torch` itself (Aegis's held T) has not been pressed in the lab or from a phone.
  In landscape (956 x 440 pt, `safe` 419 pt high) the trailing column ends at 328 pt, above Interact
  (363 pt); in portrait it ends at 387 pt below the safe top. It validates with the installed
  `quiver touch validate` (17 layers, 55 widgets).

- **Revision 14** (portrait dialogue pan). The lab's hub got revision 14 from Aegis for a faked
  phone with `streams`, and revision 1014 without (aegis-perf r51). `quiver touch action dlg.pan`
  with press, values and release panned the slice 1:1 (r49). No real phone has dragged it yet.

- **Revision 13** (dialogue cards). It validates with the installed `quiver touch validate`
  (17 layers, 54 widgets, 2026-11-25). The lab's hub got revision 13 from Aegis, and the
  `dialog-cards` layer's context was checked with faked phones with and without `items`
  (touch-dt r21–r23; docs/TOUCH.md, "Dialogue cards"). A real phone has not pressed the items.

- **Schema.** The JSON validates with Quiver master's `quiver touch validate` (built from
  `~/code/ubisoft-linux`, 2026-11-25, with `mouse_move`). Revision 11 has 16 layers and 48
  widgets (the installed `quiver touch validate`, 2026-11-25).
- **Ikaros and photo mode** (revision 10). Every binding was pressed with keys and buttons in the
  lab (touch-dt r14–r17; `docs/TOUCH.md`, "Ikaros and photo mode"). The phone side was not:
  the sticks, the held Hover, and the Ctrl + wheel chord of ▲/▼ have not been driven from a
  phone.
- **The map** (revision 11). The lab's hub got revision 11 from Aegis. `quiver touch action
  map.gesture|map.hold|map.zoom_in|map.clear_marker --lab aegis-perf` and Aegis's
  `map_stream` (a gesture at 120 Hz) were checked in aegis-perf r29–r31 (`docs/TOUCH.md`, "The
  map"). The phone's stream (quiver-iphone 9490dd8) has not yet driven it.
- **Delivery.** The lab's touch hub received the layout from Aegis (`quiver touch status --lab
  touch-dt`). Its older quiverd refused `overlay` widgets, which that build doesn't know.
- **Not checked.** Widget placement on a phone was not checked. The phone's placement code isn't
  on Quiver master yet. Sizes are at least 48 pt and anchors are corners.
- **Gestures.** The gestures map to what the lab tested: clicks with the phone's 60 ms rest and
  70 ms press, wheel, left and right drags, and keys. `docs/TOUCH.md`, "Pointer input", has the
  per-screen results. A phone has not driven it yet.

## Bindings (game defaults, Odyssey 1.5.6)

From the first draft (live in the lab, and from Options > Controls):

| Key | Action |
| --- | --- |
| W A S D | move |
| Left Shift | Climb Up: with W/A/S/D at a wall's foot it starts a climb (W alone doesn't), on a wall it climbs and leaps between holds; the climb layer's Climb up holds it |
| C | Climb Down on a wall (a tap lets go to the hold below, held to the ground; on a perch it hangs from it); Crouch on the ground (toggle); the climb layer's Climb down holds it |
| Z | auto-move |
| E | interact, Start Tour, Learn More, Play Audio, next menu tab |
| Q | close a card or Learn More, previous menu tab |
| Space | skip a line, Yes, hide Learn More text; Dodge on foot |
| Esc | back / pause / No |
| Tab | tour menu (on the map: the icon filter, cycling Hide Completed, Hide All Icons, Tours Only, All Icons) |
| M | map (tapped); meditate (held, 650 ms or more: the time runs on to the next morning or night); the Meditate button's `dt.meditate` holds it 1 s |
| F | transcript |
| F3 | photo mode (on the map: All Photos / My Photos; Esc leaves; Space takes a photo; middle button Preview; left button edit mode, right button back) |
| V | Ikaros (Esc returns; W dives, S climbs, A/D turn; left button Mark, right button Hover, Space Boost) |
| T (held, about 0.8 s) | torch on / off (tapped: Switch Melee); the Torch button's `dt.torch` holds it 1 s |
| R | Reset Progress in the tour menu: never bound |
