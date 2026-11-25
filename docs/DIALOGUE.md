# Dialogue: Odyssey's conversation model, read and driven from the CPU

This is a feasibility study for direction C of the phone UI. In direction C, Aegis draws game-styled,
touch-sized cards in the frame and hides the game's small dialogue UI. Everything here is about
ACOdyssey.exe 1.5.6, the final version. Addresses are RVAs.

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
    analysed and Aegis doesn't call it.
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
| Station info card and tour panel | `HUDDiscoveryTourInfoViewModel` (live) holds numeric ids next to the subtitle ids (100006526, 100006527, 100014749), not text | Text needs the id lookup. Calling it means calling into the protector's section. Not tried. |
| Learn More | `DiscoveryStationPageViewModel` (0x1b0) and `DiscoveryStationInfoViewModel` (0x48). None were live outside Learn More. | Static only. |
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

## Lab verb

`quiver lab call <i> dialog` (Aegis, lab only, `src/world/dialogue.cpp`):

- `dialog` returns JSON: `line` (`visible`, `speaker`, `text`, `id`, `duration`), `choices`
  (`count`, `highlighted`, `picked`, `shown`, `timed`, `timer`, and `items` with `text`, `key`,
  `flags`, `important`, `seen`), and `hooked` with the two update counters.
- `dialog pick <n>` (0-based) queues choice n. The next update of the choice module confirms it
  through `Confirm` on the game's UI thread. It returns `{"picked":n}`, or an error when no choices
  are offered or the module didn't update within 1.5 s.
- `dialog hide on|off` hides or shows the game's subtitle and choice widgets.

The hooks are installed once the subtitle manager exists, from Present, only in the lab. Outside
the lab the file does nothing.
