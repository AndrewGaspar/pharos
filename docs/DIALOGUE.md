# Dialogue: Odyssey's conversation model, read and driven from the CPU

This is a feasibility study for direction C of the phone UI. In direction C, Aegis draws game-styled,
touch-sized cards in the frame and hides the game's small dialogue UI. Everything here is about
ACOdyssey.exe 1.5.6, the final version. Addresses are RVAs.

**Built since:** the dialogue cards, section 6 (`[touch] dialog_cards`), and the Learn More page,
section 7 (`[touch] learn_more_cards`).

**Verdict: feasible.** The game keeps the current subtitle line and the offered choices as plain
UTF-16 strings in its own objects, already in the player's language. One global points to the
active choice set. One game function selects and confirms choice N, the same function the number
keys reach. Aegis calls it from the game's UI thread. Both the subtitle and the choice widgets can
be hidden while the 3D scene and the conversation carry on. All of this was confirmed live in the
lab (`touch-dt`, runs r18–r20, Agora of Athens guide Aspasia, Mycenae station narration). Line skip
is the one part still missing, and Space works for it today.

## Method

- **Static.** The image was read from the running game's memory (`/proc/<pid>/mem`, as in
  docs/PORTS.md, "Engine-level walking"). It was not unpacked or written as a binary.
  - Engine code is the first section (RVA 0x1000–0x4036000) and data is `.idata`/`.sbss`.
  - The protector's sections (`.reloc` 0x65fe000–0x10a6d000, `.vmp0`, `.vmp1`) were not analysed.
    A few engine calls jump into them, and those are marked below.
  - Type names come from the engine's TypeInfo records: name pointer at +0, size at +0x10,
    constructor at +0x40. The vtable is the last one the constructor stores to `this`.
  - `tools/re/odyssey/tiindex.py` indexes all 13,740 records into a vtable→name map (11,389
    vtables). The `DiscoveryModeManager` vtable it derives matches the earlier walking study.
  - Functions were decompiled with headless Ghidra (`tools/npc-re/decomp.sh`, with `IMG` and
    `GPROJ` pointing at the dump).
- **Live (host side).** `tools/re/odyssey-live.py` reads the lab game's memory from the lab
  machine. It can find objects by vtable, find strings and their owners, follow pointers to static
  roots, and poll the line and choices. It also has two test writes. These reads were checked
  against screenshots.
- **Live (in process).** The lab verb `dialog` in `src/world/dialogue.cpp` covers the same reads,
  the pick and the hiding (see "Lab verb").

## Types (TypeInfo record → size, vtable)

| Type | Record | Size | Vtable | Role |
| --- | --- | --- | --- | --- |
| `SubtitlesManager` | 0x50ac7a8 | 0x130 | 0x41ce470 | current subtitle line (engine side) |
| `HUDSubtitleModule` | 0x55292e8 | 0x210 | 0x442ea38 | subtitle widget logic (3 instances) |
| `HUDSubtitleViewModel` | 0x5529558 | 0x40 | 0x442e970 | data bound to the subtitle widget |
| `DialoguePlayerChoiceModule` | 0x550eb88 | 0x2a0 | 0x441e8f0 | choice widget logic (2 instances) |
| `DialoguePlayerChoiceViewModel` | 0x550ed88 | 0x78 | 0x441e828 | embedded in the module at +0x1f8 |
| `DialogueChoiceContainer` | 0x550e828 | 0x48 | 0x441e640 | embedded at module +0x218 (VM +0x20) |
| `DialogueChoiceViewModel` | 0x550ea68 | 0x48 | 0x441e738 | one offered option |
| `DialogueChoice` | 0x5453918 | 0x78 | 0x43b9c88 | the option in the dialogue graph |
| `DialoguePlayerChoiceClip` | 0x544f658 | 0x80 | 0x43b8318 | the graph clip that offers choices |
| `DialogueLineClip` | 0x544eb38 | 0x78 | 0x43b76b8 | a spoken line |
| `DialogueInstance` | 0x54586b8 | 0x2100 | 0x43b7fc0 | a running conversation (11 live in the Agora, ambient barks included) |
| `LocalizationManager` | 0x4fdfb38 | 0xc8 | 0x41a7ae8 | string tables |

Status: all of the vtables above were seen live on heap objects (r18). The UI layer is MVVM: HUD
"modules" own data-bindable "view models", and widgets bind to view-model properties by hash.

## 1. Lines

**Source: `SubtitlesManager`.** The global at 0x59eed30 points to it. Confirmed live: the pointer
read in r18; the fields read in r18 to r20.

| Field | Meaning | Status |
| --- | --- | --- |
| +0x118 | `wchar_t*` line text, null between lines | live: "I love this agora!", "Where else could you find…" |
| +0x120 | `wchar_t*` speaker display name | live: "ASPASIA", "NARRATOR" (station narration) |
| +0x78 | u32 line string id | live: 100007228, 100007229, 100007230 for three consecutive lines |
| +0x90 | float, seconds, changes per line | live: 1.684, 7.571, 5.241 for the three lines. These are about 1.5× the on-screen times (r18: 5.0 and 3.5 s for the last two), so the meaning is unconfirmed: perhaps the audio length |
| +0x128 | int copied to the view model (+0x38); likely the subtitle size option | static |

- **Locking.** The game's getters (0x18e09e0 for text and 0x18e0980 for speaker) copy these
  strings under a `CRITICAL_SECTION` at 0x59f0d20. Its fields look like a critical section live.
  The verb takes the lock with `TryEnterCriticalSection`.
- **Visibility.** `HUDSubtitleModule::Update` (vtable slot 36, 0x2f31130) pushes the manager's
  text and speaker into its view model each frame. View-model fields: +0x20 the combined text,
  +0x28 the text, +0x30 the speaker, +0x3c hidden. The widget is visible exactly when the text is
  non-empty (static; live, the text was null between lines).
- **Timing.** Lines arrive and leave as the manager's text changes. In r18, polled every 50 ms,
  Aspasia's three-line answer showed for 1.1, 5.0 and 3.5 s, with gaps of 0.9 and 3.1 s between
  lines.
- **Localisation.** The text is already resolved in the game's language, so dialogue needs no
  string lookup. Other screens hold ids (see 5).
  - `LocalizationManager` is at global 0x59ec020 (live).
  - The wrapper at 0x1789180 loads it and jumps to the lookup (static), with id in edx, an output
    string in r8 and r9b = 1. The lookup's body sits in the protector's section. It was not
    analysed.
  - Another entry, 0x18e4730 `(const u32* id, wchar_t** out, bool)`, is what the Learn More page
    itself calls for its credits. Aegis calls it since section 7 (`world/loc.h`), live.
- **Not found:** a link from a line to the speaking entity. Only the display name is known.

## 2. Choices

**Source: the active `DialoguePlayerChoiceModule`.** Global 0x5b06180 points to it. OnShow
(0x2e2a5b0) sets it and OnHide (0x2e2f880) clears it (static). Live, it stayed set between
choice sets with a count of 0, so the choice UI is up when count > 0, picked < 0 and shown ≠ 0.

| Module field | Meaning | Status |
| --- | --- | --- |
| +0x228 | highlighted index (the container's +0x10) | live: 0 → 1 → 2 → 0 with Down, Down, Up, Up |
| +0x230 | `DialogueChoiceViewModel*[]` | live |
| +0x238 | u32, count = value >> 17 | live: 3 choices = 0x70004 |
| +0x268 | picked index, −1 while waiting | live |
| +0x278 | byte, widget shown | live: 1 while displayed; the clip waits for 0 before it shows the next set |
| +0x270 | UI entity (EntityGroup) of the widget | live |
| +0x260, +0x264, +0x26c | timed-choice values and flag, from the clip's +0x2b8/+0x2bc and flag 0x10 (0x2e5c470) | static only: the Discovery Tour has no timed choices |

| `DialogueChoiceViewModel` field | Meaning | Status |
| --- | --- | --- |
| +0x20 | `wchar_t*` option text. It may carry markup: `<font face='DINPro_Bold'>I would like to begin the tour.</font>` | live |
| +0x28 | `char*` key label, "1.", "2.", "3." | live |
| +0x40 | flags: 0x50, plus 0x1 important (gold, diamond) and 0x2 already seen (grey) | live: "What do you think of this place?" went 0x50 → 0x52 after it was answered |
| +0x30 | icon texture handle (the diamond on the important option); empty handle otherwise | live |
| +0x38 | handle to the `DialogueChoice` (its +0x10 is the text, +0x40 the `DialogueSequence` it leads to) | live |

- **Not found:** a disabled flag. No disabled option turned up in the Discovery Tour, and the
  other flag bits are unknown.

## 3. The state machine

Static (decompiled), with the live results noted:

1. **Offer.** `DialoguePlayerChoiceClip`'s update (in 0x2af0b40) fills the module. It optionally
   sets the timer (0x2e5c470) and shows the widget.
2. **Highlight.** The module's input handler is vtable slot 52 (0x2e34c90). It runs only while
   slot 53 (0x2e4ca30) says the widget's entity is visible.
   - It registers input actions 0x71–0x73 (0x2e08c30). 0x71 is confirm.
   - On confirm it calls `Confirm(module, highlighted)`.
   - For number key N (DirectInput scan codes 2+N, edge-triggered) it first moves the list
     widget's highlight with 0x18a86f0, then calls `Confirm(module, N)`.
3. **Confirm, `0x2e27b00 (module, index)`.**
   - It calls the hide function 0x2ddd640 (shown = 0, entity hidden, a refresh).
   - It sets the container's index (vtable +0xf0, a plain store to +0x10) and picked (+0x268) to
     `index`.
   - It plays the confirm sound.
4. **Branch.** The clip polls 0x2e0d560, which returns `items[highlighted]` once picked ≥ 0. It
   then resolves the item's `DialogueChoice`, jumps the `DialogueInstance` (0x2ab0b60 on +0xc0),
   and clears the module (0x2ddcc50: count 0, picked −1). The next set is shown only after the
   shown byte is 0.
5. **Seen flag.** Answered options come back with flag 0x2 (live).

Live checks of this model:

- **r18, a data-level write.** Writing highlighted = picked = 0 from the host made Aspasia answer
  "Who are you?" ("My name is Aspasia…"). The widget stayed up, and the next set didn't come.
  Clearing +0x278 from the host then let the clip show it. So Confirm's hide step is required, and
  calling Confirm is the right path, not field writes.
- **r20, `dialog pick 1`.** The pick ran inside the module's update on the game's UI thread (tid
  644; log `dialog: [ui thread 644] picked choice 1`). Aspasia answered "What do you think of this
  place?" with three lines, and the next set came back.
- **r20, `dialog pick 0` with the widget visible.** The widget hid as on a key press, she answered
  "Who are you?", and the set came back with both options grey.

**Skip: not found.** Live (r18), Space during the second line of an answer ended the answer and
returned to the choices within 1.3 s. Static clues, none followed to an entry point:

- `DialogueLineClip`'s end (0x2ac40f0) stops the subtitle early when a request flag is set. That
  is bit 0x8 at +0x14 of its argument, after `DialogueInstance` +0x1e20 bit 0x4 turns into 0x8.
- A `DialogueDisableSkipClip` type exists.
- A telemetry serializer writes `DialogueLineSkip` (near 0x1aa25e5).

Until it's found, keep Space for skip, sent with SendInput as the phone layout does now.

## 4. Hiding the game's dialogue UI

Both widgets are hidden from their modules' per-frame update (vtable slot 36), which Aegis hooks.
The scene, the cinematic camera and the conversation are untouched.

- **Subtitles.** After the game's update, Aegis sets the view model's hidden flag (+0x3c). It then
  calls the game's data-binding notify, 0x18a0490 (view model +0x10, property hash 0xb0438131).
  This is the same pair of steps the game's own setter (0x2f27ba0) uses. Turned off, the flag
  follows the module's own state again.
- **Choices.** After the game's update, Aegis calls the game's entity visibility function
  0x18fd580 (entity, false, true), the call Confirm's hide step makes.

Live, r20:

- With `dialog hide on`, the three choices vanished from the frame and stayed offered (count 3).
  Aspasia's lines played with no subtitle drawn (screenshot during "Where else could you find…").
- The game's own number keys don't work while the choice widget is hidden: key 1 did nothing.
  That suits direction C: only Aegis's pick acts, so there is no double input.
- With `dialog hide off`, subtitles came back at the next line. The choice set that was hidden
  stayed hidden. The next set showed normally.

A shipping version should show the current set again when hiding is turned off: 0x18fd580
(entity, true, …).

## 5. Other screens (brief)

| Screen | What was seen | Reachable? |
| --- | --- | --- |
| Tour menu, tour list | `DiscoveryToursPageViewModel`, `DiscoveryCategoryCardViewModel`, `DiscoveryTourCardViewModel`. Seven of the latter were live in the Agora, holding the call-to-action text "GO TO TOUR" (+0x40) and widget callbacks. Tile titles ("The Urban Household") were found only in text widgets during this study. | Likely. It needs per-screen field work and the string-id lookup. |
| Station info card and tour panel | `HUDDiscoveryTourInfoViewModel` (live) holds numeric ids next to the subtitle ids (100006526, 100006527, 100014749), not text | Text needs the id lookup, which works since section 7 (`world/loc.h`). |
| Learn More | `DiscoveryStationPageViewModel` (0x1b0) and `DiscoveryStationInfoViewModel` (0x48). None were live outside Learn More. | Yes: mapped and built, section 7. |
| Confirm dialogs (Travel) | The text "Any unfinished Tour progress will be lost…" was found only in text widgets. No view-model type was identified. | Unknown. Yes/No are Space/Esc. |
| Map tour card | `DiscoveryTourWorldMapCardViewModel`, `DiscoveryStationWorldMapCardViewModel` | Static only. |

Every visible string also sits as UTF-16 in the text widgets' string holders (vtable 0x40c7558,
owned by `VisualTextComponent` 0x40c7258). That was seen live for the info card caption, a tour
tile and the Travel dialog. Listing those holders would give all the on-screen text without its
meaning, which could serve as a fallback for screens whose view model isn't mapped.

## Stability

- Odyssey 1.5.6 is final, so fixed RVAs are acceptable.
- Every address Aegis uses is checked at startup:
  - six 16-byte code signatures: the two module updates, Confirm, notify, set-visible and the
    subtitle getter;
  - the getter's `lea` of the lock;
  - the module and view-model vtables on every read;
  - the update slot's original pointer before hooking.
  On any mismatch the verb refuses and nothing is hooked.
- The field offsets are the fragile part. They are plain struct offsets, but each one is re-derived
  in minutes from the decompiled functions named above.
- The type names come from the engine's TypeInfo records, so a different build can be re-mapped by
  name with `tiindex.py`.
- Valhalla (Bifrost) is the same engine family. Matching `*ChoiceModule` and `SubtitlesManager`
  types are plausible there but unchecked.
- **The protector.** Nothing Aegis calls is in the protector's sections. Confirm and set-visible
  internally call engine helpers that the protector relocated, such as GetComponent at 0x1674940,
  a jump to 0xfddfda0. That is the game's normal path, and it ran without trouble in r20.

## Cost of direction C's dialogue cards

| Part | Estimate | Notes |
| --- | --- | --- |
| Reading | 0.5–1 day | Turn the verb into a per-frame snapshot with change detection and a set counter for the item ids (`dlg.c<set>.<n>`). Strip `<font>` markup and map flags to styles. |
| Drawing cards | 2–4 days | The biggest part. Aegis has no text renderer: it needs a font atlas (TTF rasterized at startup), UTF-8/UTF-16 wrapping, game-like styling (gold important, grey seen, speaker caps), landscape and portrait layouts, and stereo (cards at screen depth). It also has to send the item rects as TouchUi regions (`kind: item`, video fractions, ≤ 32). |
| Hiding the game's UI | 0.5 day | Done in the lab. It needs the restore-on-off fix and gating on the context. |
| Select and confirm | 0.5 day | Done (`Confirm` on the UI thread). Map the phone's commit (item id and `value` = N) to a pick, and drop stale set ids. |
| Skip | 0.5–1 day, or reuse Space | Entry point not found. Space through SendInput works today. |
| Coverage tests | 1–2 days | Guide intros, quizzes (`DiscoveryModeQuizDialogueGraphModifier`), the "Who are you?" graph, station narration with its Learn More/Hide/Skip legends, portrait. |

Total for dialogue: about 5–8 working days. The menus, Learn More and dialogs each need their own
view-model mapping, plus the string-id lookup for screens that hold ids: about 1–2 days per screen
before drawing.

## Recommendation

Go ahead with direction C for dialogue first. The data and the control path are the game's own,
small and verified. The work is in drawing text well, not in reverse engineering.

Suggested order:

1. Productise the reader and the pick behind a `[touch] dialog_cards` option, off by default.
2. Build the card renderer once, so the other screens can reuse it.
3. Keep Space for skip.
4. Map the other screens one at a time (tour list first), falling back to the text-widget strings
   where a view model is unmapped.

## 6. The dialogue cards (built, `[touch] dialog_cards`)

Direction C for dialogue is built on sections 1–4. Code: `src/world/dialogue.cpp` (reading,
hiding, picking, the phone's items), `src/ui/cards.*` (layouts and the card look) and
`src/ui/canvas.*` (the renderer). It was checked live in the lab: `touch-dt`, runs r21–r23,
1280×720, real clock, 30 fps cap, with a faked phone (`quiver touch viewport … --items
--streams`); screenshots were taken of every case below.

**When the cards are used.** All of these must hold, checked every Present:

- `[touch] dialog_cards=on`;
- a phone is streaming, and its viewport says `"items": true` (TOUCH-SDK §9.6; Quiver sets it
  from the phone's caps);
- the signatures of section "Stability" match and both update hooks are in;
- the embedded fonts parse.

Otherwise the game's own UI shows, and taps and number keys work as before. Live (r21): with a
set of three choices on screen, switching the viewport to one without `items` turned the cards
off, and the hook showed the game's own widget again (`SetVisible(entity, true)`) for that same
set (log `the game's choice widget shown again`). Text that the bundled fonts can't draw (a CJK
or Arabic game language) also keeps the game's UI. That case is static only: the lab's game is
in English.

**Reading.** The choice module's update hook (the game's UI thread) copies the offered set each
frame: texts, flags, the highlight. A set counts as open while count > 0, picked < 0 and shown ≠ 0.
The set counter goes up whenever an open set differs from the last open one. The line is read at
Present with `TryEnterCriticalSection` on the subtitle lock. A busy lock keeps the last line, so
the render thread never waits.

**Hiding.** While the cards are used, the hooks of section 4 hide both widgets: the subtitle
view model's hidden flag, and `SetVisible(entity, false)` on the choice widget. Live (r21–r23):
no game subtitle or choice list was drawn during Aspasia's lines and choices or the Agora's
station 1 narration, landscape, portrait and stereo.

**Drawing.** The renderer draws at Present over the finished frame, after the game's HUD, with
its own device context state:

- one SDF shader for the rounded glass panels, gold borders, soft shadows, the diamond and the
  faded subtitle band;
- text from Barlow Semi Condensed Medium and SemiBold, with Noto Sans SemiCondensed Medium for
  glyphs Barlow lacks (Greek, Cyrillic). All three are SIL OFL 1.1 (`src/ui/fonts`, embedded as
  resources; the licences ship in the package).
- Glyphs are rasterised by stb_truetype at the exact pixel size into a 2048² atlas, at
  quarter-pixel positions, with kerning.

Odyssey's own fonts sit in its `.forge` archives, and in memory only as a GPU atlas without its
glyph table (docs/TOUCH.md, "Reading the game's UI items"). Barlow is a DIN-like face close to
the DIN Pro that the game's choice markup names (`<font face='DINPro_Bold'>`).
`tools/ui-preview/run` draws the same cards over a screenshot on the CPU, for design work
without the game.

**The look.** Each card is dark glass with a gold hairline border and a soft shadow.

- Important options (flag 0x1) get a gold diamond, gold text and a stronger gold border.
- Already seen options (0x2) have grey text.
- The game's highlighted option (its keyboard and controller focus, the first choice by default) is
  not marked (dev.23). dev.20–22 drew a short gold bar inside its leading edge, which read as a
  selection on the person's phone (2026-11-26). The renderer keeps the mark for the lab's test set
  (`dialog cards test`).
- `<font>` and other tags, and entities, are stripped.
- The line shows the speaker in gold spaced capitals above the text, on a dark band that fades
  out at its ends.

**Layout.** Sizes are the phone's points: the frame's pixels per point come from the
viewport. The frame is fitted into the viewport's `video` rect and centred, which covers both
the phone's own letterbox and a window held smaller than the stream.

- Landscape: a column on the thumb side, the right edge for `hand` = both or right, mirrored
  for left. It is about 40% of the safe width (240–460 pt) and sits at the bottom of the safe
  area, below its top 64 pt. Rows are at least 56 pt, 8 pt apart, with up to three lines of 17 pt
  text. With more than four choices, or when the column doesn't fit, rows drop to 48 pt and
  15.5 pt text. Six choices still reach into the top 64 pt (live, r22: the test set at 393 pt):
  scrolling lists are for later.
- The subtitle sits at the bottom, beside the column's band, on the side away from the thumb.
  The band is kept clear even without choices, so lines don't jump when the choices come.
- Portrait, with a portrait frame: the cards fill the lower third, full width minus 16 pt
  gutters, stacked bottom up, so the first choice is nearest the thumb, with the line above.
  Live (r23): with a full-screen portrait viewport (`video` = `screen`, 393 × 852 pt) and
  `quiver lab call touch-dt display dialog off`, the window was held at 332 × 720. The test set
  stacked bottom up in the lower third at 0.845 px/pt, with the line above it.
  - Since dev.21 this is what a portrait phone gets in dialogue (`[touch] dialog_portrait=pan`,
    the default; docs/PORTS.md, "Dialogue in portrait"). The game renders the 16:9 shot into a
    texture of Aegis's while the swapchain keeps the phone's shape. Aegis presents a phone-shaped
    slice framed on the shot's subject, then draws the cards over it at the phone's size. Live
    (aegis-perf r49, a 1320 × 2868 window, Aspasia's tour): her three choices stacked bottom up
    in the lower third, under the player's face in the shot that offers them. Her lines sat at the
    bottom under her close-ups, below her face. A station's NARRATOR line sat at the bottom of the
    flyover.
- Portrait, with a landscape frame: what a phone in portrait gets with
  `dialog_portrait=letterbox`, or with a layout that keeps the stream 16:9.
  - The layout's `"rotation": "fit"` keeps the stream 16:9 when the phone turns.
  - `[touch] dialog_portrait=letterbox` (dev.13) holds the window at 16:9 during dialogue when
    the stream is portrait.
  - Either way Aegis owns only a band about 393 × 221 pt, so the cards go two to a row along the
    band's bottom, first choice bottom left. A lone last choice takes the whole width. The line
    sits above them in 15 pt.
  - Live (r22): Aspasia's three choices and her intro, readable and tappable, but the cards
    cover most of the shot.
  - The full-height layout with the shot framed as in landscape is built since dev.21 (the
    `pan` mode, above).

**Stereo.** The cards are drawn into each eye's finished image before the eyes are composed
(`stereo_set_overlay`), at the same place in both, which is screen depth. The game's own HUD
sits at the same depth. Live (r23, `[stereo] mode=sbs`, output hsbs): the test set and the
Agora station 1 narration drew identically in both halves. In stereo, items go to the phone for
both halves (`dlg.c<set>.<n>` and `dlg.c<set>.<n>.r`).

**The phone contract** (TOUCH-SDK §9.6, Quiver 5fd142a):

- Each card goes out as `{"kind":"item","x","y","w","h","id":"dlg.c<set>.<n>","value":<n>,
  "radius":…}`, n from 1. The radius is the card's corner radius over the video's height.
- The line goes out as a `subtitle` region.
- The regions are sent through `quiver_touch_ui_set("dialog", …)`, which joins each module's
  regions into one message. An empty set is sent when nothing is drawn: no line or choices, or a
  screen other than the world (menu, map, loading).
- A tap arrives as Press then Release with the item id. Aegis acts on the Release: it queues
  choice n − 1 for the set in the id. The next update of the choice module confirms it through
  `Confirm` on the game's UI thread, as `dialog pick` does, but only if that set is still the
  current one.
- Live (r21): `quiver touch action dlg.c0.2` was dropped (`tap dlg.c0.2 dropped (the phone has
  set 1)`). `dlg.c1.2` picked "What do you think of this place?" 12 ms later on thread 644;
  Aspasia answered in three lines and set 2 came back. In portrait (r22), `dlg.c1.2` picked
  "Who are you?" the same way.

**Context.** Aegis refines the screen context (`screen_set_context_filter`):

- `dialog` becomes `dialog,dialog_cards` while the cards replace the game's UI;
- it becomes `dialog,dialog_game` while the game's own UI shows;
- while choices are drawn, a reading of `explore` (the HUD's compass during a conversation) also
  becomes `dialog,dialog_cards`.

Layout revision 13's `dialog-cards` layer sets `tap` to null, so only the cards take taps, and
the dialog layer's Close and Skip stay (docs/TOUCH.md). `quiver touch status` showed `context
dialog, dialog_cards`, the items `dlg.c1.1 … dlg.c1.3`, and `dialog, dialog_game` with no
items for the old-phone viewport (r21).

**Skip.** Skip is still Space, the phone's Skip button. The game's skip entry point was not
looked for again (section 3).

## 7. The Learn More page (built, `[touch] learn_more_cards`)

A station's Learn More page holds a photo, a title, a long text and four key legends (F
transcript, E audio, Space hide text, Q close). On a portrait phone it was a 16:9 band with text
a few points high, and the phone said "Turn sideways to read this" (the person's screenshot of The
Pnyx, dev.21). Aegis now draws its own page for the phone: the game's photo, title and text, laid
out to read, with thumb-sized controls. Code: `src/world/learnmore.cpp` (reading, the photo,
input, the phone's items), `src/ui/learnmore.*` (the layout) and `src/world/loc.*` (ids to
text). All checks below are live in the lab (`aegis-touch2`, 1280×720, real clock, 30 fps cap,
Pottery in Athens, station 1 "Pottery Retrospective") unless marked static.

**The game's page.** Odyssey's MVVM again (section "Types"):

| What | Where | Status |
| --- | --- | --- |
| The page | `DiscoveryStationPage` (vtable 0x44420a0). Its slot 35 (0x2f299a0, `(page, station data)`) builds a new `DiscoveryStationPageViewModel` for every opening and keeps its handle at +0x100 | static; the hook saw one call per opening (r3: page 1 and page 2) |
| The view model | `DiscoveryStationPageViewModel` (0x44422e8, second vtable 0x44423a8 at +0x10), 0x1b0 bytes. Its fill is 0x2f20f90 | live (r1) |
| The photo's credit | view model +0xe0, a bindable string holding UTF-16 text | live: "Pinax with scene of a potter's workshop/625-600 BCE (Archaic Greece)/Paris, Louvre Museum/…" |
| The text | view model +0x118: the article as UTF-16 text (paragraphs split by `\n\n`, no markup), or the transcript's string id while the transcript shows | live: the article, then id 100015498 after F |
| Audio, text hidden, transcript | view model +0x150, +0x151, +0x152 (bytes) | live: each flipped with E, Space and F (r1) |
| The three toggles | callbacks at +0x30 (audio, 0x2f2f1d0), +0x68 (hide, 0x2f2f230), +0xa0 (transcript, 0x2f2f520) | static |
| Tour, station title, place in the tour | `DiscoveryStationInfoViewModel` (0x4441fd8) at the handle +0x20: ids at +0x20 (the tour) and +0x24 (the station), station n of m at +0x38 / +0x3c | live: 100011884 "Pottery in Athens", 100011806 "Pottery Retrospective", 1 of 5 |
| Article and transcript ids | `DiscoveryStation` (0x4329c58) at the handle +0x178: +0x6c the article, +0x70 the transcript; +0x64/+0x68 are the article's format arguments | live: 100011811 and 100015498 |

A bindable string (0x38 bytes, constructor 0x18c2e60) holds text when bit 0 of +0x8 is set: a
`wchar_t*` at +0x0. Otherwise the u32 at +0xc is a string id (0x18f81f0 sets an id, 0x18fa810
text). The page's widgets resolve ids themselves, which is why the transcript is only an id.

**Ids to text** (`world/loc.h`). The page's own fill resolves its credit through 0x18e4730
`(const u32* id, wchar_t** out, bool)`, which returns an engine-allocated UTF-16 buffer. Aegis
calls the same function and copies the text, caching it per id. It doesn't free the buffer: that
is one small buffer per id, once. Every 5 s one cached id is looked up again, and a different text
(a language change) drops the cache. The function's first 24 bytes are checked once. Live (r2):
from the lab verb's thread, 100011884, 100011806 and 100015498 resolved to the tour, the station
and the whole transcript (about 700 characters), and the game carried on. The lookup takes the
localisation manager's own lock, so a worker thread does these lookups once per page.

**The photo.** The page's photograph is the 1920×1080 BC7 sprite at t70 that `core/screen.cpp`
already recognises (docs/TOUCH.md, Signatures). Its draw hands the texture to Aegis
(`screen_set_photo_sink`). At the next Present Aegis copies it into a texture of its own
(CopyResource, once per picture) and samples that with a bilinear filter, and a 2×2 supersample
where the photo is drawn smaller than 1:1. The game's own page is still drawn every frame, so the
photo keeps being seen. Live (r3): `learnmore: photo copied (1920x1080, format 98)`.

**The photo's orientation.** The photographs are stored bottom row first, and the game's sprite
draw flips them through its vertex uvs, not its material. Aegis reads the mapping from the draw
itself: the photo's draw is issued once more with a stream-out geometry shader, and the signs of
du/dx and dv/dy on screen decide how the copy is sampled. The layout keeps upright coordinates.
Live (touch-dt r69–r70): Greek House, Gods of the Household, Pottery Retrospective, and Clay
Extraction and Vase Shaping all read `bottom row at the top`, and Aegis's reader, landscape pane
and viewer matched the game's own page. docs/TOUCH.md, "The photo's orientation", has the
details.

**When the page is used.** All of these must hold:

- `[touch] learn_more_cards=on`, the default;
- a phone streams, and its viewport says both `"items": true` and `"streams": true`;
- the detector reads `tour_info`, and the view model reads (its vtables, as above);
- the slot's code and the lookup's code match, and the fonts cover the text (a CJK or Arabic game
  language keeps the game's page, static).

Otherwise the game's own page shows, with the `tour-info` layer's overlay buttons. The page is
opaque, so the game's Learn More stays behind it unseen: nothing of the game's needs hiding, and
the game keeps its own state (the keys reach it). While the page is drawn the context is
`learn_more` instead of `tour_info` (a context filter), so the `rotate-hint` and `tour-info`
layers don't apply.

**The layout** (`ui/learnmore.h`; mockups by `tools/ui-preview/learnmore`, which draws the same
code on the CPU). Sizes in the phone's points. The type is Barlow, as on the dialogue cards.

- Above the title: the tour and the station's place, in gold spaced capitals ("POTTERY IN ATHENS ·
  1/5"). The title is 30 pt (26 pt in landscape) and the text 17 pt, with a 1.45 line height and
  gaps between paragraphs. The transcript is marked by a gold TRANSCRIPT tag under the title.
- Portrait: the photo spans the width at the top, under the status bar. It scrolls away at half
  speed and stretches when the page is pulled down. Under it is the credit, cut to two lines; the
  whole credit is repeated at the end of the text when it was cut. A title bar appears once the
  photo has gone. Transcript, Listen/Stop, Photo and Close sit in a bar at the bottom, 62 pt high,
  Close nearest the thumb (mirrored for `hand` = left).
- Landscape: the photo fills the side away from the thumb, cropped to the pane. A drag pans it,
  and a tap shows it whole. The text scrolls in the middle, and the four controls stand in a rail
  72 pt wide at the thumb's edge, Close at the bottom.
- The photo viewer: the whole photo on black, with its full credit and a 56 pt Close at the
  thumb. Pinch zooms about the fingers (up to 6×, with a rubber band past 1× and 6×), a drag pans,
  a double tap zooms in to 2.5× there or back out, a tap hides or shows the caption, and pulling
  the photo down at 1× or pinching below 0.75× closes it.

**The phone** (layout revision 17).

- Each control and the photo is an `item`: `lm.p<page>.<name>` (`transcript`, `audio`, `photo`,
  `close`, `view`, and `vclose` in the viewer), with `.r` for the right eye in stereo. A tap from an
  older page is dropped.
- The layer `learn-more` binds `drag` and `pinch` to one gesture stream, `lm.gesture` (TOUCH-SDK
  §5). Aegis applies it at Present. In the reader, a drag scrolls 1:1 with a rubber band past the
  ends. On release it coasts from the last 100 ms of motion (time constant 0.35 s) and springs
  back from a band (0.09 s). In landscape a drag on the photo pans it. A pinch starting on the photo
  opens the viewer under the fingers. In the viewer the stream pans and zooms about the anchor it
  pressed. `tap` and `double_tap` are `lm.tap` and `lm.tap2` at the point.
- Listen and Close press the game's E and Q (SendInput, held 90 ms: the game samples keys once a
  frame). Transcript and Photo are Aegis's own: both texts are resolved up front, so switching
  is instant and the game's own transcript flag stays as it was.
- A phone without items or without streams keeps `tour_info`, the game's page and the `tour-info`
  layer's buttons.

**Live checks** (r3 and r6):

- **No phone:** `tour_info`, the game's page (`why: no phone`, r6).
- **A portrait phone** (a faked 440×956 pt viewport with `items` and `streams`; the window held
  at 331×720, 0.75 px/pt; r3, r6). The context was `learn_more`, with the items `lm.p1.view …
  lm.p1.close`. The page showed the game's photo, "POTTERY IN ATHENS · 1/5", "Pottery
  Retrospective" and the article, all resolved live.
  - A fling of 0.45 of the height in 120 ms at 120 Hz, past the end of the short article
    (62 pt of scroll), reached 160 pt and sprang back to 61 within 0.5 s.
  - Transcript switched the text (the end moved to 123 pt). A 38 pt fling in 80 ms coasted on to
    the end (68 → 126 → 122 pt).
  - Listen set the view model's audio flag, and the button turned into a gold Stop. Close
    returned to the narration (`dialog,dialog_cards`).
  - In r3, the play triangle filled its bounding box on the GPU. That is fixed (canvas commit
    712ff0d), and r6 drew it right.
- **A landscape phone** (956×440 pt, the window 1280×589). A fling of 44 pt in 100 ms coasted
  from 73 to 203 pt over 1.1 s, inside the text. A drag on the photo panned its crop (r3).
- **The viewer.** Tap on the photo, then a pinch of 0.12 (×1.95). A pinch back by 0.08 stayed
  open at ×1.25; one by 0.2 closed it. At 1× a downward pull of 0.4 of the height closed it. A
  double tap zoomed from ×2.3 back to ×1 (r3).
- **Phones without streams.** With `items` but not `streams`, the hub got revision 1017, the
  context stayed `tour_info` and Aegis said `the phone does not stream gestures`. The same page
  then got revision 17, `learn_more` and the items `lm.p2.*` when the phone came back with
  `streams` (r6).
- **Stereo** was not checked live for this page. It uses the dialogue cards' path, which r23
  checked: drawn into both eyes before they are composed, with the items sent for both halves.
  In r7 (`[stereo] mode=sbs`), the lab's clicks didn't reach the main menu's Discovery Tour entry,
  so the tour wasn't reached.

**Not done.** The control labels and the TRANSCRIPT tag are English; the game's own legend strings
(SHOW TRANSCRIPT and so on) have no known ids yet. No real phone has pressed the items or
streamed the gesture yet.

## Lab verb

`quiver lab call <i> dialog` (Aegis, lab only, `src/world/dialogue.cpp`):

- `dialog` returns JSON: `line` (`visible`, `speaker`, `text`, `id`, `duration`), `choices`
  (`count`, `highlighted`, `picked`, `shown`, `timed`, `timer`, and `items` with `text`, `key`,
  `flags`, `important`, `seen`), and `hooked` with the two update counters.
- `dialog pick <n>` (0-based) queues choice n. The next update of the choice module confirms it
  through `Confirm` on the game's UI thread. It returns `{"picked":n}`, or an error when no choices
  are offered or the module didn't update within 1.5 s.
- `dialog hide on|off` hides or shows the game's subtitle and choice widgets.
- `dialog cards` returns the cards' state: active and why, drawn or not, the set, the pixels
  per point, the frame's rect in the video and the regions sent.
- `dialog cards on|off|auto` forces the cards on without a phone, off, or back to the option and
  the phone.
- `dialog cards test [n] [landscape|portrait] [left|right]` draws a test set of n choices and a
  line (n ≤ 6), whatever the game shows. `dialog cards test off` ends it.
- `dialog cards tap <n>` sends the phone's tap on card n of the current set.

The hooks are installed once the subtitle manager exists, from Present. That happens in the
lab, or when `[touch] dialog_cards=on`. Otherwise the file does nothing.

`quiver lab call <i> learnmore` (Aegis, lab only, `src/world/learnmore.cpp`, section 7):

- `learnmore` returns the page's state (active and why, drawn, the page number, pixels per point,
  scroll and its end, viewer and zoom, transcript, photo, the hook's state and calls, the regions
  sent) and the game's view model (`page`: flags, ids, credit, text, tour and title).
- `learnmore page` returns the view model alone; `learnmore lookup <id>` resolves a string id.
- `learnmore on|off|auto` forces the page on without a phone, off, or back to the option and the
  phone. `learnmore orient portrait|landscape|auto` forces the layout.
- `learnmore flip auto|none|u|v|uv` samples the photo as the game's draw says (`auto`), or as
  told, for comparisons. The status's `photo_uv` is the draw's mapping (`from`: draw, pending or
  fallback; `rect` on screen in NDC, `uv` sampled, `j` = du/dx, du/dy, dv/dx, dv/dy).
- `learnmore tap <name>` sends the phone's tap on an item (`transcript`, `audio`, `photo`,
  `close`, `view`, `vclose`). `learnmore gesture press|value|release <x> <y> [value]` and
  `learnmore tap1|tap2 <x> <y>` send the stream and the taps. `learnmore fling <x> <y0> <y1> <ms>`
  sends a one-finger stream at 120 Hz and returns the scroll over the next 32 frames.
