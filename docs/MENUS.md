# Menus: Odyssey's menu pages, read and driven from the CPU, drawn for the phone

This covers direction C for Odyssey's menus: the Yes/No dialogs, the pause menu, the Discovery Tour's tour
menu (tabs Map, Tours, Characters, Timeline, Controls) and its tour lists, the options, and the title and
main menus. Aegis draws its own game-styled, touch-sized screen in their place (`src/ui/menus.*`) and
drives the game's page through the game's own calls (`src/world/menus.*`).

Everything here is about ACOdyssey.exe 1.5.6, the final version. Addresses are RVAs. The same rules as
docs/DIALOGUE.md apply: the image was read from the running game's memory, and the protector's sections
(`.reloc` 0x65fe000–0x10a6d000, `.vmp0`, `.vmp1`) were not analysed. Each claim says how it was
established:
- **static**: decompiled, not run;
- **live**: checked in the lab, with the run named.

**Status (2026-11-27):** dev.25–dev.27 shipped; dev.28 adds the photos in rows and the title menu. Built
and checked live on touch-dt, runs r32–r52 (1280×720, real clock, 30 fps cap, a faked phone via
`quiver touch viewport landscape_right --hand right --items --groups --streams`). Aegis draws:
- the Yes/No dialogs;
- the Discovery Tour's pause and quick settings;
- the tour menu's Tours and Characters tabs, with the game's photos, emblems and portraits;
- a category's list of tours, and the lists of characters and mounts;
- the title and main menu, with the game's title art; since dev.30 its entries are equal rows in the
  game's order;
- since dev.31 (aegis-touch2 r11–r14): the Timeline tab, as a list by era with Go to Tour, and the
  Map tab's bar, Clear marker and Go to Tour over the game's map (section "Map and Timeline").

Dev.30 (section "Characters: locked, current, and the game's sound"): locked characters can't be
selected, the current one is marked apart from the highlighted row, and an applied Select plays the
game's accept sound. It is built and previewed on the CPU, not yet checked live.

Each is behind `[touch] menu_cards` (shipped on in dist/aegis.ini) and a phone whose viewport says
`items` and `groups`. Section "Live results" below has the details. The static sections that follow
were partly corrected by it.

## Design (agreed with the person, 2026-11-26)

Mockups from the feasibility study are T-C1 (the tour menu and list as big game-styled rows drawn by the
mod) and X-C1 (the thumb layout for Yes/No).

**Landscape:**
- A column on the thumb side, 47% of the safe width (300–380 pt). It holds a header, a scrolling list
  and a bar at the bottom with a round 56 pt Close or Back button and the tab strip.
- The other side shows the focused item's title and text.
- A primary action sits in the bar's place, or just above the bar when there are tabs: Resume, Go to Tour.

**Portrait:**
- The header at the top, then the list, then the primary action and the bar at the bottom.
- Short lists such as pause stack from the bottom, so the first action is nearest the thumb.

**Common to both:**
- Rows are at least 56 pt with 8 pt gaps, in the dialogue cards' glass-and-gold look with the game's
  highlight bar.
- Rare or destructive actions (Quit to Desktop) are a small ghost button far from the thumb.
- Switches, steppers (‹ value › with position dots) and sliders are drawn in the game's colours.

**Yes/No (X-C1):**
- The title and text are centred.
- YES is a large gold button at the bottom on the thumb side. NO sits beside it, or at the other bottom
  corner when `hand` is `both`.

**Photos:** the game's own pictures in the rows since dev.28 (section "Photos in rows"); the mockups'
photo thumbnails at the rows' leading edge, the emblem over the photo's corner as the game's tiles have it.

## The phone contract (TOUCH-SDK §9.6, quiver_mod.h 3.5)

Aegis draws its screens only for a phone whose viewport says both `"items": true` and `"groups": true`.
Phones without them keep the game's own pages, with the layout's menu and confirm layers (clicks, Back,
Yes/No buttons).

**Items:**
- Each target is an item `mnu.<serial>.<key>`. The serial goes up whenever the top page or its content
  changes; it does not change while the list scrolls, so row ids stay stable during a drag.
- Keys:
  - `p`: the primary action;
  - `b`: the Back or Close button;
  - `g`: the ghost button;
  - `y`, `n`: Yes and No;
  - `r<n>`: row n;
  - `r<n>.dec` / `r<n>.inc`: a stepper's arrows;
  - `<prefix>.<i>`: tab i.
- A tap is a Press then a Release. Aegis acts on the Release, and only if the serial is the screen it
  drew. The action runs on the game's UI thread, at the next menu update.

**The list:**
- The list is a `group` region `mnu.<serial>.l` (axis `y`), and its rows name it.
- The phone streams a drag on the list to the group's id: Press, Values, Release at the touch point.
- Aegis owns the scrolling (`ui::Scroller`):
  - 1:1 with the finger;
  - UIScrollView's rubber band past either end (`(1 − 1/(x·0.55/300 + 1))·300`);
  - momentum after a fling, with a 0.45 s time constant (as the map);
  - a 0.09 s spring back.
- It sends `"moving": true` while the list coasts or springs back.
- A Press on a moving list catches it.
- Host test (`scroll_test`, static):
  - a 200 pt drag moves the list 200 pt;
  - a fling coasts and stops at the end;
  - a 150 pt pull past the top shows about 65 pt and springs back to 0;
  - a press on a banded list continues from where it shows.

**Sliders:** `stream: true` items, with `steps` for discrete values. The phone sends the touch point.

**Contexts:** while Aegis's screen replaces the game's page, the screen context is `menu_cards`, or
`confirm_cards,menu_cards` for a Yes/No, whatever the detector reads. The layout's `menu-cards` layer then
nulls every gesture, and the `menu`, `confirm` and `rotate-hint` layers don't match. `map_touch` (a Travel
dialog over the map keeps its camera hold) and `dialog_pan` accept the new words. Until dev.30 only
`menu` and `confirm` were mapped, but a hidden page takes its detector signals with it. On the person's
phone (2026-11-26) the drawn pause read `dialog,dialog_cards`, and the drawn "Exit story?" read `tour_info`
from the story end screen's backdrop behind it. The dialogue's and Learn More's buttons then sat over
Aegis's screen.

**The safety net (dev.30).** If the game refuses an action tapped on Aegis's screen, Aegis stops drawing
over that page at once and shows the game's own page again, with the layout's buttons for it. It draws
over that page again only once the page has left the top of the stack (`menu cards` reports the page as
`undrivable`). A Yes/No is drawn only when its Yes is enabled and it has no buttons other than 1 and 2,
which are the ones Aegis can answer. Every Yes/No logs its title and buttons. The reason: on the person's
phone (19:38:14–18) the story's "Exit story?" was drawn, the game's page was hidden, and each of ten taps
on YES logged `yes on serial 83: refused`. `run_action` refuses Yes only when the box's button-1 enabled bit
(+0x180) is clear, so that box did not have Yes as button 1. Its actual buttons were not logged; the
integration pass reads them.

## The menu frame (static, fork A of the feasibility study)

**Globals:**

| Global | Holds |
| --- | --- |
| 0x59eeae0 | MenuManagerGame (vtable 0x442d508) |
| 0x59ee838 | the UI page hub (vtable 0x41c6dd0, no TypeInfo) |

**The page stacks (in the hub):**
- Main stack: a pointer to an array of handle pointers at +0x288, count at +0x290 (u32 >> 17).
- Second stack: +0x294 and +0x29c (packed, 4-aligned). It is on top whenever it is non-empty.
- Each element points to an engine handle `{object, meta}`; the page is valid while bit 31 of meta is set.
- The hub's lock is at +0x258. Aegis reads the stacks on the UI thread, from the update hook, so it never
  takes the lock.

**Page fields:**

| Field | Meaning |
| --- | --- |
| +0xc0 | the root UI entity |
| +0xe8 | state: 0 init, 1 opening, 3 active, 4 closed |
| +0x100 | most pages: the view-model handle |
| vtable slot 28 (+0xe0) | back. The base (0x18934d0) queues the pop. PausePage's override (0x2ed0390) skips it while a menu transition is pending. MsgBoxPage's is a no-op |

**The update:** MenuManager::Update is vtable slot 25 (+0xc8). MenuManagerGame's override (0x2f32680)
runs every page's update. Aegis hooks that slot: it is the game's UI thread, the same as dialogue's
Confirm (unconfirmed live).

**Hiding:** `0x18fd580 (entity, visible, immediate)` on the page's +0xc0 entity, as for the dialogue's
choice widget. Pages run from their state (+0xe8), not from visibility, so a hidden page should keep
working (static, medium confidence). Input to the hidden widgets probably stops, which is what direction C
wants.

**Known page vtables:**
- PausePage 0x4449580
- MsgBoxPage 0x4448758
- OptionsPage 0x4433c58
- SuperPage (the tour menu container) 0x4432c80
- MainMenuPage 0x4432ea0
- DiscoveryToursPage 0x44425a0
- DiscoveryCustomizationPage 0x4440a10
- DiscoveryTimelinePage 0x44423e0
- DiscoveryControlsPage 0x443fd30

## Yes/No dialogs (static)

**Where the data is:**
- MsgBoxPage+0x108 is a weak handle to its view model, MsgBoxViewModel (0x1b0, vtable 0x4448a98, set
  by the constructor 0x2e79f00).
- View-model fields:

| Field | Meaning |
| --- | --- |
| +0x108 | title (a bindable string, 0x38 bytes) |
| +0x140 | body (a bindable string) |
| +0x180 | bits 0–3: buttons 1/2/4/8 enabled |
| +0x188 | the answer delegate |
| +0x178 / +0x17c | timeout / countdown |

- A bindable string holds its text when bit 0 of +8 is set (a `wchar_t*` at +0). Otherwise the u32 at
  +0xc is a string id, which `loc_text` resolves (src/world/loc.h).

**Answering:**
- 0x2f05010 (vm) answers button 1 (Yes) and 0x2eff140 (vm) answers button 2 (No).
- Each checks its enabled bit, calls the delegate with the result, and the box pops.
- The button labels are not in the view model; the layout supplies them. Aegis shows English "YES" and
  "NO" until the string ids are found (phase 0).

## Pause (static)

- PausePage's view model (PausePageViewModel, vtable 0x4449730) holds no rows or labels; the layout
  defines them.
- Four commands are bound to it, each a 0x38 delegate:

| Field | Function | What it does |
| --- | --- | --- |
| +0xc8 | 0x2f08810 (vm) | **Quit Tour**: a Yes/No; Yes pushes page hash 0xeb7294e2 = CRC32("UGCQuestResultPage"), the story's end screen. Static, and live on the person's phone (below). Not Quit to Title Screen |
| +0x90 | 0x2efff90 (vm) | a Yes/No; Yes sets the quit flag. Quit to Desktop (medium-high confidence) |
| +0x20 | 0x2f089a0 (vm) | a Yes/No (texts at +0x38/+0x34 of the string table at [0x5adfe50], the table Quit to Desktop's texts come from); Yes calls the game-flow manager [0x59ee598] slot 30 (+0xf0). Perhaps the game's Quit to Title Screen (static: low) |
| +0x58 | 0x2f05d10 (vm) | Options: a menu transition request with page hash 0xde9bfe2f (OptionsPage) (static: high) |

- Resume is the page's back.
- PausePage is the pause **of a tour in progress**. A tour runs as a Story Creator story (UGC quest)
  underneath. The Discovery Tour's pause outside a tour is a BladePage (below).
- 0x2f08810's Yes/No takes one of two text pairs from the string table at [0x5adfe60] (+0x290/+0x28c or
  +0x298/+0x294), depending on a story flag (0x2e25e60: [0x5b06170]+0x530, +0xe4 bit 0). Its Yes
  (0x2f08990) queues a transition to UGCQuestResultPage with UGCQuestResultPageSettings (static).
- **Live, the person's phone (2026-11-26 19:36).** Aegis labelled +0xc8 "Quit to Title Screen" up to
  dev.28. The tap (`quit_title`) opened a Yes/No. Its Yes led to an unnamed page with vtable 0x44527c0,
  which is UGCQuestResultPage by its TypeInfo (`vt.json`). That page is "STORY CANCELLED" with Rating,
  Tags and the legends Esc EXIT STORY, F1 RESTART, F2 REPORT. Esc, then the game's own Yes (Space),
  returned to the pause and then to the world (19:38:41–46).
- Since dev.30 the row is labelled **Quit Tour**, with the subtitle "Ends this tour and shows its end
  screen". The tap still shows the game's own question and text first. +0x20 isn't offered until the lab
  has read its question (`menu pause cmd20`, then `menu`, then `menu answer no`).
- Built: Resume, Options, Quit Tour, Quit to Desktop, with English labels until their ids are found.
- **Not reached in the lab** (integration pass, touch-dt r56–r58): Esc in the Discovery Tour gave
  the BladePage pause (vtable 0x4435700: Options, Credits, Quit to Title Screen) outside a tour,
  after the suggested tour's travel, after "I would like to begin the tour." with its guide, and
  with that tour in progress (Tour Stations 0/8). So Quit Tour, `menu pause cmd20`, the
  `story_end` layer and its Exit Yes/No are still unchecked live; what makes the game use
  PausePage (the person's 19:36 session) is open.

**The story's end screen** (UGCQuestResultPage, vtable 0x44527c0, its view model
UGCQuestResultPageViewModel 0x44526f8) stays the game's own. Its full-screen backdrop made it read as
`tour_info`, and that layer's buttons (Q, F, E, Space) do nothing on it. Since dev.30 the context is
`story_end` while it is the top page. The layout (revision 21) gives it Exit (Esc, primary), Restart
(F1) and a quiet Report (F2). Esc asks the game's "Exit story?", which Aegis draws when it can answer it
and otherwise leaves as the game's own (the `confirm` layer: Yes = Space, No = Esc).

## The tour menu (static, fork C)

**Tabs (SuperPage):**

| Field | Meaning |
| --- | --- |
| +0x120 | its view model; +0x20 holds the MenuSectionViewModels (label id at +0x58) |
| +0x108 | the section tab strip; its +0x2cc is the focused index |
| +0x110 | the page tab strip; its +0x2c8 is the selected index, +0x2cc the focused one |
| +0x178 | the handle of the current child page |

- Switching tabs: the page's update opens the page of the focused tab. Q/E keys are the fallback.

**Tours: the data**
- It lives in DiscoveryModeManager (global 0x5afd758, vtable 0x431fd78):

| Field | Meaning |
| --- | --- |
| +0x148 / +0x150 | the tours |
| +0x160 / +0x168 | the categories |
| +0x48 | the tour in progress |

- A category has its title id at +0x50 and its description id at +0x54.
- A tour has its tour data at +0x18 and a completed flag at +0x5c.
- Tour data has its title id at +0x20 and its category at +0x18.

**Tours: activating**
- The page's list items (DiscoveryContentItemViewModel, 0x60) have their primary call at vtable +0xd0:
  open a category, or Go to Tour (which queues the Travel confirm, most likely).
- Calling `item->vtbl[0xd0](item)` on the UI thread should act like a tap.

## Lab verb

`quiver lab call <i> menu` (Aegis, lab only, `src/world/menus.cpp`):

**Reading:**
- `menu`: whether the update is hooked, its count and thread, the stacks (page, vtable, type, state,
  entity) and the top page's fields: for a dialog its title, body, ids and buttons; for pause its view
  model. Also the cards' state.
- `menu tours`: DiscoveryModeManager's categories and tours, with their titles and descriptions through
  `loc_text`.
- `menu super`: the tour menu container (SuperPage or MainMenuPage): its sections and their labels,
  the tab strips' indices, and the child page.
- `menu texts [filter]`: the text components on the heap, with the string id each shows (+0x124) and
  its text.

**Acting on the top page** (each queued for the UI thread, waits up to 1.5 s):
- `menu back`: the page's back;
- `menu answer yes|no`: answer the dialog;
- `menu pause options|quit_tour|quit_desktop|cmd20`: run PausePage's commands (a tour's pause; `quit_title` is the old name of `quit_tour`, and `cmd20` opens the +0x20 Yes/No);
- `menu row <n>`: activate row n of the Discovery Tour's pause (BladePage);
- `menu item <n>`: activate item n of the Tours tab (0 the featured tour) or of a category's tours.
- `menu title call <hex offset>`: call the title view model's delegate at that offset, if its function
  is one of the known ones (kTitleCmds, kTitleOther).

**The Map and Timeline tabs** (`world/menus_map.cpp`):
- `menu timeline`: the Timeline page's entries, raw (entity, tour, view model, card, its ids, texts);
- `menu map`: the Map tab's view model and the card under the pointer;
- `menu entity <hex> hide|show`: the pages' hidden flag on an entity, on the UI thread; refused unless
  the entity has the top page's root entity's type (another kind crashed the game, r11).

**Reading the pictures:**
- `menu draws`: three frames of the game's UI sprite draws (VS `76b57ce1598793e5`, PS
  `97091288f72ad57c`): first draw index, count, and the t69/t70 views and textures with their size,
  format and mips.
- `menu items`: the current screen's items with their +0x30 (Image) and +0x38 (Icon) handles, raw and
  dereferenced.
- `menu cards` reports `pictures`: how many the screen wants, how many are in the atlas, copies so far,
  and pictures refused for not being BC7.

**Hiding and the cards:**
- `menu hide on|off|auto [flag|setvisible|none]`: hide the top page's widgets, or follow the cards.
  The method defaults to the game's hidden flag; SetVisible crashed (r32).
- `menu cards on|off|auto`: draw Aegis's screen without a phone, never, or from the option and the phone.
- `menu cards tap <key>`: send the phone's tap on item `<key>` of the drawn screen.
- `menu sound [accept|denied]`: play the game's generic UI sound on the UI thread. The log gives its
  event id and the two switches the game checks before posting.
- `menu items` also gives each item's flags byte (+0x48: 1 IsLocked, 4 IsSelected, 0x10 IsAvailable).

`[touch] menu_cards` (default off) turns the screens on for phones. The hook goes in only when that
option is on or in the lab.

## Live results (touch-dt r32–r38)

**The frame:**
- The MenuManagerGame update hook ran every frame from the title screen on.
- It runs on worker threads that vary (624, 640, 644, …), not on one UI thread. The game's own calls
  made from it worked: answers, row activations and the hidden flag.
- The hub's main stack was read on every screen:

| Screen | Page on top |
| --- | --- |
| press any key | PressStartPage |
| the title and main menu | TitleScreenPage (not MainMenuPage) |
| the Discovery Tour's pause | BladePage (vtable 0x4435700, not PausePage) |
| the tour menu (Tab) | MainMenuPage, with the current tab's page at +0x178 |
| Options | OptionsPage |
| a Yes/No | MsgBoxPage on top of the page that asked |

  In the world the stack was empty. The second stack stayed empty throughout.
- **Handle pointers.** Most object fields hold a pointer to a handle, not the handle itself. This
  covers a page's view model (+0x100, and +0x108 for MsgBoxPage), the tour menu's current tab
  (+0x178), a tour's data (+0x18) and the list items. The exception is the Tours page's view model
  (+0x150), which is a plain pointer.

**Hiding:**
- SetVisible (0x18fd580) on the title page's root entity crashed the game, in the protector's section
  (r32).
- The game's own hidden flag (0x18f7c20, the call it makes when it closes pages) hid the whole title
  page, art included, and restored it cleanly (r33).
- While a page is hidden, the game's keys for it stop: E did not change tabs in the hidden tour menu.
  Esc still closed it.
- So Aegis does two things:
  - It hides the Yes/No dialogs and the pause, which it drives entirely by calls.
  - It only covers the tour menu, with an opaque backdrop, so the menu's Q/E and Esc keep working.
- A page under the top one stays hidden while the screens are on. Going pause → Options → back
  doesn't flash the game's pause.

**Text:**
- `loc_text` resolved every id tried:
  - the dialogs' titles and bodies;
  - Travel ("Any unfinished Tour progress will be lost…");
  - Quit to Desktop;
  - the pause rows;
  - the category and tour titles.
- A text component keeps the id it shows at +0x124 (`menu texts`). Ids found that way:

| Id | Text |
| --- | --- |
| 880588 | Options |
| 880590 | Quit to Title Screen |
| 2400961 | Quit to Desktop |
| 546916 | Continue |
| 2476215 | Discovery Tour |
| 100016469 | Tours |
| 100016466 | SUGGESTED |
| 663085 | Options (the tour menu's) |

- The dialogs' YES and NO, and the tour menu's other tab names, are set as text with no id (-1). Aegis
  shows English for those.

**The Discovery Tour's pause (BladePage):**
- Its view model (BladePageViewModel, 0x4435990) lists Options, Credits and Quit to Title Screen as
  BladeItemViewModels (+0x128, count +0x130 >> 17).
- Each item has its label id at +0x70, the page hash it opens at +0x78 (0xde9bfe2f OptionsPage,
  0x3157ebf1 CreditsPage, 0x8a2968e2) and its enabled flag at +0x7c.
- A row's own callback (0x2f05e30, item) opened Options. Quit to Desktop (0x2efff90 on the view model)
  opened its Yes/No. The page's back (0x2ecfce0) resumed the game.
- Page hashes are the CRC32 of the type's name (`OptionsPage` = 0xde9bfe2f, `MsgBoxPage` = 0xed260607).

**Yes/No:**
- Read from MsgBoxViewModel: title, body and buttons 1|2.
- Answered with 0x2f05010 / 0x2eff140: No returned to the pause and to the tour list. The Yes side
  quits the game or travels, so it was not pressed.

**The tour menu:**
- DiscoveryModeManager holds 5 categories and 30 tours, with their titles. A tour's done flag is +0x5c,
  so the first tour done gives 1/30.
- The Tours tab's view model holds the featured tour (+0x20) and six items: five categories, with done
  and total at +0x68 / +0x6c, and Options (title -1).
- A category's primary call (vtable slot 26, 0x2f00fc0) opened its tours. The list is a
  DiscoveryContentPageViewModel on the Tours page's stack +0x128, holding tour items.
- A tour item's primary call (0x2eff640) opened the Travel Yes/No.
- Through Aegis's screen:
  - Esc closed the list.
  - E and Q, sent with SendInput, changed tabs: Characters is DiscoveryCustomizationPage, and the
    game's own UI shows there.
- The list scrolled with a faked drag on its group (`quiver touch action mnu.<serial>.l --phase …`).

**With the faked phone:**
- `quiver touch status` showed context `menu_cards`, one group (`mnu.13.l`) and five items on the pause.
- A portrait phone showing the 16:9 frame gets the game's own pages until menus have their portrait
  framing.
- Screenshots: `live-pause.png`, `live-confirm-quit.png`, `live-confirm-travel.png`, `live-tours.png`
  and `live-tourlist.png`, in the session's scratch `menus/` folder.

## Portrait and settings (touch-dt r39–r42)

**Portrait.** With a full-screen portrait viewport (`quiver touch viewport --file` with `video` =
`screen`, 393 × 852 pt), Aegis holds the window at 332 × 720. The menu screens then take dialogue's
portrait path (world/dialog_pan.h): the context `menu_cards` makes the game render the 16:9 frame,
and Aegis presents a phone-shaped slice of it (live: `pan` on, virtual 920 × 518). The screens use
their portrait layout over that slice:
- the pause as a bottom stack, with Continue nearest the thumb and Quit to Desktop at the top;
- the Yes/No with NO and YES along the bottom;
- Tours full height, with the tab bar at the bottom.

There is no letterbox. A portrait phone that is shown the 16:9 frame (the band) still gets the game's
pages.

The lab's screenshots stretch the held window across the 1280 × 720 display. Scaled back to
332 × 720, they show the layouts as drawn.

**Quick settings.** The pause's Options opens Aegis's list rather than the game's page. The rows are
found by label id in any section:

| Section | Row | Control | Label id |
| --- | --- | --- | --- |
| Screen | Brightness | a slider, the byte 0–10, 11 steps | 456235 |
| Subtitles | Subtitle Display | a switch | 456237 |
| Subtitles | Subtitle Speaker Name | a switch | 2020172 |
| Subtitles | Dialog Text Size | a stepper: Smaller Subtitles, Regular, Larger Choices (SubtitlesFontSizeViewModel) | 2447960 |
| Subtitles | Dialog Text Background | a stepper: Off, Subtitles Only, On | 2447961 |
| Sound | Voice Volume | a slider, the float 0–1 in 0.05 steps, 21 steps | 2419363 |
| Sound | Music Volume | a slider, the same | 456230 |
| Sound | Sound FX Volume | a slider, the same | 456231 |

Below them, under "More", are links to the Gameplay, HUD, Sound and Language sections in full:
- every switch, slider and stepper there that applies at once;
- not the options that wait for Apply, the hidden ones, the language lists (their choices aren't in
  the view model), or the HUD's Compass (Aegis's screen detection needs it).

"All game options" shows the game's own page until it closes. Display, Graphics and Controls stay
there.

**Changing values (live r40).** The families' data-binding setters set, apply and refresh:
- 0x2f277a0, switch;
- 0x2f27860, float;
- 0x2f27920, byte;
- 0x2f279c0, int;
- 0x18a85c0 on a list's container.

Checked: a switch's tap turned Subtitle Display off; a faked drag on Brightness's slider set 7; the
Text Size stepper's › set Regular. The values were still there after leaving and reopening Options,
and were then put back.

Sliders are `stream` items with `steps` (2–101). Aegis maps the touch point across the track and
snaps it to the option's step. Back from a section returns to the list; from the list it is the page's
own back (0x2ed0360).

## Characters and the phone's help (touch-dt r42–r44)

**The Characters tab.** The page is DiscoveryCustomizationPage, with its view model at +0x168 (a
plain pointer, 0x4440590). That view model holds the Character and Mount categories (+0x20). Aegis
shows them as two rows. A row's primary call opens the category's list, the same
DiscoveryContentPageViewModel the Tours page uses (on the page's stack at +0x128):
- 35 characters, from DiscoveryCustomizationCharacterEntryViewModel;
- 3 mounts.

The list uses the tour list's screen, with Select as the primary. An entry's primary call (0x2eff450)
selects it: live, the game's own list then marked Young Boy as chosen. The lab's choice was then put
back.

**The Controls tab** is the keyboard's diagram. Aegis shows "Playing on a phone" there instead: a
text-only list of the phone's gestures and buttons. The tab strip has five tabs: Map, Tours,
Characters, Timeline and Help (Controls). Map and Timeline are Aegis's since dev.31 (section "Map and
Timeline").

## Photos in rows (touch-dt r46–r52, dev.28)

**Where a picture is (live, r46).** Each list item's view model holds engine image handles: +0x30 Image
and +0x38 Icon (handle pointers; the empty one is the sentinel at 0x56c0cd0). From a handle:
1. it points to an image (vtable 0x40b95a0), whose +0x18 is a handle to its texture map, or straight
   to the texture map (vtable 0x40b8020; a tour item's Icon);
2. the texture map has its size at +0x28 and its platform texture at +0xe0 (vtable 0x40cdc60);
3. the platform texture has its size at +0x30, the `ID3D11Texture2D*` at +0x60 and its view at +0x68.

Found by recording the frame's UI sprite draws (`menu draws`), then `mem fp` on a drawn view and
texture: the only engine object holding both was the platform texture, and its texture map was the
target of the handle at the Daily Life item's +0x30. The featured tour's 512×512 photo, the categories'
256×256 photos and 128×128 emblems, and the characters' 128×128 portraits all resolved that way to
the exact view the game drew.

| Screen | Row picture | Other |
| --- | --- | --- |
| Tours tab | featured tour: Image 512×512 photo, Icon its category's emblem; a category: Image 256×256 photo, Icon 128×128 emblem | Options has neither |
| A category's tours | a tour item: Icon, its category's 128×128 emblem (its Image is empty) | the list's view model +0x20: the category's 1920×1080 photo, drawn behind the game's list |
| Characters tab | the Character and Mount categories: Image 1024×1024 | |
| Characters, mounts | an entry: Image, a 128×128 portrait | |

The game draws every row's picture while its page shows, off-screen rows included (all 35 portraits,
r46). A tour's own photo (tour object +0x28, a handle) is loaded only for the featured tour; the
others' handles were empty (r46), so tour rows show their category's emblem, as the game's list does.

**How Aegis uses them** (`world/menus.cpp`, "the game's pictures"):
- On the UI thread the snapshot follows the chain for each row (reads only, with vtable checks at
  each step) and keeps the view and texture pointers. They are not part of the screen's identity, so
  item ids don't change when a picture loads.
- The screen detector's sprite sink (`screen_set_sprite_sink`, core/screen.h) sees every UI sprite
  draw's t69 and t70 views. A view the screen wants, whose resource is the wanted texture, is
  AddRef'd there. A texture is never touched unless the game is drawing it in that frame.
- At the next Present it is copied (CopySubresourceRegion) into an atlas, 4096×4096 BC7, in shelves
  4 texels apart; the atlas is what `ui::render` samples. Only BC7 (UNORM, sRGB or typeless) is copied;
  all the pictures above are BC7_UNORM.
- When the wanted set changes, pictures no longer wanted are forgotten: addresses are reused
  (r46: the featured photo's texture address later held a portrait). Out of room, the atlas starts
  again, and the game's next draw fills it. With nothing wanted for 300 Presents it is released.
- The game's UI textures are stored bottom row first: the first build showed every photo upside
  down (r47); the atlas coordinates are flipped.

**On screen** (`ui/menus.cpp`, `MenuPic`):
- A row with a photo is 76 pt tall; the photo fills its leading edge (1.45 × its height, at most 36%
  of the row), cropped to fit, fading into the glass, with the emblem over its corner.
- Emblems and portraits take the icon's place (44 pt).
- Landscape's far side: on the Tours tab the suggested tour (photo, title, category); in a tour list
  the category's photo (its right 62%: the game darkens the rest under its list) over the selected
  tour; in a character or mount list the selected portrait, 128 pt.
- Portrait: a tour list has the category's photo behind its header, dimmed and fading out.

Checked live (r48–r52), landscape and portrait: the Tours tab (11 pictures), Art, Religion and Myths'
and Daily Life's tours, the Characters tab (2) and Character Selection (35), each with
`in_atlas` equal to `want` and none refused.

## The title menu (touch-dt r49–r52, dev.28)

**The page** (live): TitleScreenPage (vtable 0x444f860), with its view model TitleScreenViewModel
(0x4450bd8) behind a handle pointer at +0x100. The view model holds one command per entry: 0x38-byte
delegates (vtable 0x41ccfd0) with the view model at +0x10 and the function at +0x18, called as
`fn(vm)`. What each opens was found statically: most push a page by hash, and the hashes are CRC32s of
page type names (crc.py over the image's strings), or a hash of a type name string next to them.

| Delegate | Function | Entry | How it was established |
| --- | --- | --- | --- |
| +0x048 | 0x2f9c440 | New Game | static: asks first when saves exist, else starts one |
| +0x080 | 0x2f99360 | Continue | live r49: loaded the story's last save |
| +0x0b8 | 0x2f9bac0 | Load Game | static: SaveGamePage |
| +0x0f0 | 0x2f9f8a0 | Options | static: OptionsPage (0xde9bfe2f) |
| +0x128 | 0x2f9f990 | Ubisoft Club | static: UClubPage (0x18a98d55) |
| +0x160 | 0x2f9f8f0 | Store | static: EStoreHighlightsPage (0x1de950e8) |
| +0x198 | 0x2fa0060 | Discovery Tour | live r50, r52: the phone's tap loaded the Discovery Tour (22 s to the world) |
| +0x1d0 | 0x2f9d2f0 | Benchmark | live r49: "Run Benchmark?" |
| +0x208 | 0x2efff90 | Quit to Desktop | live r51, r52: its Yes/No (answered No) |
| +0x278 | 0x2f9f930 | My Stories | static: UGCStoryModePage |
| +0x2b0 | 0x2f9fa00 | ? | static: UpsellPage (probably Assassin's Franchise) |
| +0x2e8 | 0x2f9dd80 | The Fate of Atlantis | static: NewDLC2WarningPage (0x54db8406) |
| +0x360 | 0x2f9e630 | ? | static: TrialPage (0x33fa1bbe) |

Label ids (`menu texts`, r49): New Game 2034381, Load Game 2028021, The Fate of Atlantis 2408501, My
Stories 2447787, Benchmark 2020325, Store 880587, Ubisoft Club 880589; Continue 546916, Discovery Tour
2476215, Options 880588, Quit to Desktop 2400961, Assassin's Franchise 2476357 (r33).

**Aegis's screen** (per the mockups main-landscape and main-portrait; changed in dev.30 at the
person's request: "i probably wouldn't privilege Discovery Tour in the main menu"):
- The game's own order (aegis-touch2 r10, the game's page with no phone): Continue, New Game, Load
  Game, The Fate of Atlantis, Discovery Tour, Store, Benchmark, My Stories, Options, Ubisoft Club,
  Quit to Desktop, and Assassin's Franchise apart under the art.
- Aegis shows Continue, New Game, Load Game, The Fate of Atlantis, Discovery Tour, My Stories and
  Options in that order, as equal rows; there is no primary button. Portrait stacks them from the
  bottom, in the same order. Store, Benchmark, Ubisoft Club and Assassin's Franchise are left out, as
  in the mockups.
- No row is gold. The game shows no entry focused at rest (r10: none highlighted, a Down key changed
  nothing), so nothing gets the accent; `TitleCmd::role` 1 would mark one if it did.
- Quit to Desktop stays a small ghost button away from the thumb.
- Dev.28 (until dev.30) had Discovery Tour as the gold primary under the thumb, and Continue first in
  portrait's bottom-up stack.
- An entry shows only when its delegate holds the expected function, and each function's first 16
  bytes are checked once (kSigs).
- The header is "ASSASSIN'S CREED / ODYSSEY" (English brand text).
- The backdrop is the game's own title art: the 2048×1024 BC7 layers the title draws over a 4×4 white
  (docs/TOUCH.md, "Title/pause/options background"), taken from its draws through the same sink and
  atlas, in draw order. Landscape moves it a fifth of the width away from the column so the figures
  stay in view. The page is covered, not hidden, so it keeps drawing the art; a Yes/No it asks (Quit
  to Desktop, New Game) gets the same backdrop.

Checked live (r50–r52): landscape and portrait drawn as the mockups; Discovery Tour's tap entered the
tour; Quit to Desktop's Yes/No over the art, answered No. The dev.30 layout (equal rows, the game's
order) was checked in the CPU preview (`tools/ui-preview/menus … title`), then live in the
integration pass (touch-dt r56–r61, landscape): Continue, New Game, Load Game, The Fate of
Atlantis, Discovery Tour as equal rows (My Stories and Options below the fold), no gold row, Quit to
Desktop apart; the Discovery Tour row's tap entered the tour every time. The Travel Yes/No (portrait)
and its Yes, the Tours tab, a category's list, the BladePage pause and its Options and Quit to
Desktop (with its Yes/No) also worked as before.

## Characters: locked, current, and the game's sound (dev.30)

Reported by the person on the phone (dev.28): "our menu seems to let you select characters you
haven't actually unlocked" (the game says 8/35 Unlocked), and "it also doesn't give very good
feedback on the selection actually applying - should probably play some sort of sound".

**The flags (static).** DiscoveryContentItemViewModel's reflection table names six bools, all bits of
the byte at +0x48 (each setter flips one bit and notifies its property hash; names by CRC32):

| Bit | Property | Setter |
| --- | --- | --- |
| 0x01 | IsLocked | 0x2f22000 |
| 0x02 | IsCompleted | 0x2f219a0 |
| 0x04 | IsSelected | 0x2f22500 |
| 0x08 | IsSuggested | 0x2f22610 |
| 0x10 | IsAvailable | 0x2f21890 |
| 0x20 | IsNew | 0x2f22120 |

- The character list is built by 0x2f08e80: one DiscoveryCustomizationCharacterEntryViewModel per
  DiscoveryModeManager+0x178 character. Its init (0x2ed8c20) sets IsAvailable from the character's
  unlock state (0x25eebf0: the byte at +0x20 behind the character's +0x10 handle, true when there is
  none) and IsLocked to its inverse.
- IsSelected is the current choice. The entry's refresh (vtable slot 29: 0x2f0f9b0 for a character,
  0x2f0fa50 for a mount) sets it when the entry's character (+0x68) is the one the page's owner holds
  (+0x140; a mount's +0x138).
- The select (slot 26, 0x2eff450, calls the delegate at +0x70; for a character 0x2ef4170) stores the
  entry's character in the owner and refreshes every entry (0x2f0f900), so IsSelected reads back at
  once. **It does not check IsLocked**: the game's layout keeps a locked entry's button from
  pressing. Dev.28 called it for any row, so a locked character could be applied (the person's
  session: Select on rows 25, 10, 9, 11 and 17 at 19:16, each "done").

**What Aegis does now** (`world/menus.cpp`, take_snapshot, after_select; `ui/menus.cpp`, draw_row):
- Locked rows are dimmed with a lock at the trailing edge, and their items say `"enabled": false`
  (the phone's soft "can't" haptic, no action). A locked row has no tap target. `run_action` also
  refuses the game's select for an entry whose IsLocked is set, plays the game's denied sound, and
  logs `select N refused: locked`.
- The header shows "N/M Unlocked" (the unlocked rows over all), as the game's.
- Two distinct states:
  - **Current** (the game's IsSelected, read every update): a gold edge, a gold bar inside the
    leading edge, and a gold "CURRENT" pill.
  - **Highlighted** (the row the last tap chose; Select acts on it): a lighter, warm fill with a
    bright white edge and a white leading bar.

  A row that is both keeps the light fill with the gold edge and pill. The list opens with the
  current row highlighted.
- The primary follows the highlighted row: Select; "Selected" (muted, disabled) when it is already
  the current one; "Locked" (muted, with a lock) for a locked one; "Selecting" while a tap waits for
  the UI thread (over 0.12 s).
- After the game's select, Aegis reads IsSelected back from the entry:
  - Set: it plays the game's accept sound, and the row glows gold for 0.8 s. It is also now "Current"
    from the game's own flag, and the primary turns to "Selected".
  - Not set: it plays the game's denied sound and logs `did not apply`.
- The current state is kept out of the screen's identity (`Snap::chosen`, like `Snap::vals`), so a
  Select doesn't change item ids or scroll the list.

**The game's UI sounds (static).**
- ButtonComponent's press (0x186f7b0) runs the button's callbacks. When the button has no sound of
  its own, it plays a generic one from UIGenericSounds (11 SoundInstances, +0x10 to +0x1a0):
  - an enabled press: 0x189e460 (the accept, +0x128), or 0x189e280 / 0x189e3c0 for two particular
    inputs (0x19, 0x1a);
  - a disabled press: 0x189e320 (+0x150).
- Each of those functions takes no arguments. It gets the UI settings (0x18e1e00, the global
  0x59f0ee0) and their UIGenericSounds behind the handle at +0x250, or the default at +0x258 when the
  override has no event id. It posts the SoundInstance (its Wwise event id at +0x10) with 0x1825c80.
- Aegis calls 0x189e460 or 0x189e320 itself from the menu update, as the game calls them from its
  widgets' input; their first 16 bytes are in kSigs.
- Whether the game's character list plays the generic accept or a sound of its own (a SoundUIAction
  on the button, vtable 0x41c08a0, slot 24 0x18ac330 plays it) was not established. The generic
  accept is what any of its buttons without one play.
- The lab has no audio device (no PulseAudio or PipeWire in the container), so nothing can be heard
  there. The log line gives the event id posted and the two switches 0x1825cb0 checks before posting
  (bytes 0x4feec00 and 0x4fed973: "sound switches 1 1" means it posts).

**The person's "stall" (aegis.log, 19:15:23–19:16:18).** It was not a stall:
- Frames ran at 91 fps throughout, the menu update ran, and the Select at 19:16:18 ran on the UI
  thread 11 ms after its tap.
- A row tap (`tap mnu.32.rN -> select N`) only moves Aegis's own highlight. By design it queues no
  UI-thread work and changes nothing in the game, so no "top page" line follows it.
- The dev.28 highlight (a thin pale edge and a small gold bar) was too faint on the phone, and the
  current choice wasn't shown at all. Taps looked as if nothing happened, and the person pressed
  Select twice for rows 25 and 10.

Dev.30 also drops a phone tap the UI thread hasn't run within 2 s (a load), rather than acting on it
late: `… from N s ago dropped`.

Checked: the CPU preview (`tools/ui-preview/menus … chars|chars-locked`), then live in the
integration pass (touch-dt r57, landscape faked phone):
- Character Selection read "8/35 Unlocked"; locked rows (Brasidas, Archidamos II, …) were dimmed
  with a lock, and their items came to the hub as `(disabled)`. `menu item 9` on one logged
  `select 9 refused: locked` and, through the safety net, did not hand the page to the game
  (`undrivable` stayed 0; since the integration a refusal by design doesn't trip it).
- The current choice (Kassandra - Pirate) opened highlighted with the gold edge and CURRENT pill;
  a tap on Alexios - Mercenary gave the white highlight beside the gold current row, and Select
  logged `select 1 (Alexios - Mercenary): now the current choice`; Select on row 0 put the lab's
  Kassandra - Pirate back.
- Mounts set IsLocked too: "4/15 Unlocked", the current mount (Phobos White) marked and scrolled
  into view.
- **The accept sound posts nothing**: `event 0`, and once `the game's UI sounds are not there`.
  The UI settings (0x59f0ee0) hold a UIGenericSounds at +0x250 and its default at +0x258, both of
  the expected vtable, but in both the SoundInstances at +0x128 (accept) and +0x150 (denied) have
  no event id; only those at +0x10 (0x6b6440cb), +0x38 (0xdd0c3931), +0x60 (0x11cbe39e) and
  +0x100 (0x992b5dbb) of the default carry one (`mem rq`, r57). So the game's own generic
  accept is silent in the Discovery Tour too; a sound for Select needs one of those, or the
  list button's own SoundUIAction. The lab has no audio device, so nothing was heard either way.

## Map and Timeline (aegis-touch2 r11–r14, dev.31)

Both tabs are in their own files, `src/world/menus_timeline.cpp` and `src/world/menus_map.cpp`, behind
`src/world/menus_ext.h`. `world/menus.cpp` only reads them into its snapshot (`Kind::Timeline`,
`Kind::Map`), adds the bar's Close and tabs, and runs `Act::Travel` and `Act::Marker`. Both are gated
like the other screens: `[touch] menu_cards` and a phone with items and groups.

### The Timeline

**The data** (static: the page's reflection table and its open function 0x2f03070; live r12):
- DiscoveryTimelinePage (vtable 0x44423e0) holds 8 entries at +0x138 (count +0x140 >> 17), 0x18 bytes
  each (DiscoveryTimeLineEntry):

| Field | Holds |
| --- | --- |
| +0x00 | the EntityGroup on the timeline picture (handle pointer) |
| +0x08 | the DiscoveryTour (handle pointer; vtable 0x4329250) |
| +0x10 | its DiscoveryModeTimelineEntryViewModel (a handle; vtable 0x4441d08), made when the page opens |

- The entry view model's +0x20 is the tour's DiscoveryTourTimelineCardViewModel (vtable 0x4441dd0,
  handle pointer). It has DiscoveryTourCardViewModel's layout, which the map's card shares:

| Field | Property (CRC32 of the name) |
| --- | --- |
| +0x260 / +0x268 | Image, Icon (image handles) |
| +0x270 / +0x274 / +0x278 | Title, SubTitle (the category), Description: string ids |
| +0x280 | Tour (handle pointer) |
| +0x288 / +0x28c | TotalStations, EstimatedTime (minutes) |

- So every entry is a tour. Live (r12), in the array's order: Knossos, The Olympic Games, Thermopylai,
  Democracy in Athens, Battle of Marathon, The Oracle of Delphi, Battle of Amphipolis, Mycenae.
- **The picture's labels, dates and eras** are not in the view models. They are the layout's text
  components, each with a string id (`menu texts`, r12): the eras Bronze Age (100016938, 3000–1100 BCE
  100016939), Geometric Period (100016940/1), Archaic Period (100016942/3) and Classical Greece
  (100016944/5), and one label and date per entry. Which tour each label belongs to was read from the
  card the game shows while the pointer rests on its figure (r12: Herodotos is The Oracle of Delphi,
  Greco-Persian Wars is Battle of Marathon, Peloponnesian War is Battle of Amphipolis, Perikles'
  Democratic Reforms is Democracy in Athens). `kPlaced` in menus_timeline.cpp maps a card's Title id
  (the same in every language) to its label id, date id, era and start year. A tour it doesn't know is
  listed last, under its category.

**Travel.** The card's setup (vtable slot 27, 0x2eda1c0) binds Go to Tour to 0x2ef6d60(card): it asks
DiscoveryModeManager (+0x120, 0x26286c0) for the Travel Yes/No with the callback 0x2ef6e30(card,
answer). Unless the answer is No, that fast-travels to card +0x280's tour (0x2f06250: the tour's
DiscoveryEntry +0x10, a FastTravelEntry, through MenuManagerGame 0x2f1a840). The Tours list's tour
items use the same pair with their +0x60 (0x2eff640, 0x2ef6df0). Aegis calls 0x2ef6d60 on the
selected entry's card on the UI thread; the Yes/No is then Aegis's.

**The screen:** the column lists the entries oldest first under their eras ("BRONZE AGE · 3000-1100
BCE"), each row the picture's label with its date and the tour ("2700-1350 BCE · Knossos"). The far
side shows the selected row's tour: its category, title, text and "8 stations · 15 min". Go to Tour
is the primary. The game's page is covered, not hidden, so Q, E and Esc keep working.

**Checked live (r13):** the screen as above; Olympic Games' Go to Tour asked "Travel" ("Any unfinished
Tour progress will be lost…") in Aegis's Yes/No, and YES travelled to the Sanctuary of Olympia.

**Pictures:** none yet. The rows want the card's Icon (the category's emblem) and Image, but the game
draws them only in its own card, which shows while the pointer rests on a figure; the figures
themselves (the Minotaur, Herodotos…) are the entries' entity groups' images, not yet followed.

### The Map tab

**Same map.** The tour menu's Map tab is WorldMapPage (vtable 0x4453618, MainMenuPage +0x178), over the
same WorldMapManager map that `world/map_touch.cpp` drives: the screen detector reads `map` there
(r11), and in r14 a pinch streamed through `map_stream` zoomed it out to the whole of Greece (camera
5189 → 20001). M opens the same screen: MainMenuPage on its Map tab (r14).

**The card** (static, live r11–r12): WorldMapPage +0x5d0 is its WorldMapPageViewModel (vtable
0x4454ec8, handle pointer). Its +0xf0 is the card shown for the icon under the pointer (a handle; the
setter 0x2fb7130 notifies the binding 0xd5e50495). A tour's card is DiscoveryTourWorldMapCardViewModel
(vtable 0x4441a68) with the layout above; its setup (slot 27, 0x2eda630) binds the same Go to Tour,
0x2ef6d60. Stations, places and world stations have other cards (0x44417d0, 0x44418b0, 0x4441990),
without Go to Tour.

**What Aegis draws:** the bar (Close and the tabs), Clear marker as the ghost button away from the
thumb (`map_touch_clear_marker`, the same as the map layer's), and, while a tour's card is up, its own
card at the side away from the thumb and Go to Tour as the primary under the thumb (section "The card
at one side (M-C1)" below). No backdrop: the map and its icons stay, and so does the game's card for
sites and places (a card Aegis doesn't read). The
context is `map_cards` instead of `map` or `map,map_card`. Layout revision 23's `map-cards` layer
binds the map's gestures (map.gesture, map.zoom_in, map.hold, tap = move the pointer) with no
widgets, so the map layer's Back and the map-card layer's Go to Tour don't show. `map_touch` treats
`map_cards` as the map. Its long press there waits for the card's view model rather than the context
(`menus_ext::map_card_since`), after moving the pointer aside (`point_aside`, away from the window's
edges: at the top edge the map scrolled itself, r13).

**The map's chrome** (dev.31, the person: "can we hide the game's top bar and the control hints?").
While Aegis draws the map tab, the game's tab bar and header along the top and its key hints along
the bottom are cut off by a scissor (`screen_clip_band`, core/screen.h). The pages' hidden flag was
no option here: on map-page entities it crashed the game (r11), as on the loading hint (dev.30, r60).
- **Which draws.** One frame's draws in order (`screen order`, touch-dt r62) show the map's UI as
  three pairs:
  - the UI sprite (VS 76b57ce1598793e5, PS 97091288f72ad57c): icons, glyphs, panels;
  - the map's labels (VS 0617b780b8e7c4c0, PS dc97f51365db9f1b, the 4096×4096 A8 glyph atlas);
  - the menus' text (VS 0970382431fed6e6, PS 6c582fcd1f418a97): the tab names and the hints' words.

  The UI's quads come from GPU buffers, so a draw's place on screen isn't known on the CPU. Instead,
  draws with those three pixel shaders keep only the rows between 10.6 % and 95 % of the viewport.
  They are still drawn after the screen detector has classified them, so its signals are unchanged
  (r62: context `map_cards`, signals `map`, `tabs`).
- **What it costs:** map icons and labels that pan into those strips are cut there too.
- **Left alone:** a full-screen shade (VS 834d40ab7cff4910, PS 4d60969bdfd92092) that darkens the
  map toward the edges. Cut to the band, it left bright strips (r62); left alone, the top keeps the
  game's soft dark gradient, without the tabs.
- **Lab:** `screen clip <top> <bottom> | off | ps <hash>`, `screen skip <t70 view>… | off`, `screen
  order` (each draw with its context, `imm` or `def`).
- **Modules' skip sets.** The same skip also takes a module's own set,
  `screen_skip_set(owner, views, pixel shaders)` (core/screen.h): Aegis's startup screen and the
  loading hint's card leave the game's copies out of the frame with it (docs/TOUCH.md, "The startup
  screen" and "Loading hints"). `screen skip` (no views) also lists each owner's set and its dropped
  draws. The screen detector's sprite sink takes up to four sinks now (the menus' pictures, the
  startup screen, the loading hint's key glyphs). A set can also be a run (`screen_skip_run`): the
  map's card, section "The card at one side (M-C1)".
- **Checked live (touch-dt r63):** on the Map tab and on M, the tabs, Q/E, the header's line and the
  bottom row of hints (Esc Back, Set Marker, Zoom, All Photos) were gone, with the map, its icons and
  the game's card intact; the context stayed `map_cards` with the signals `map` and `tabs`. Travel's
  Yes/No, the Timeline tab and the world (the HUD's tour title at the top) had no cut. Not cut: the
  right column's Cycle Icons and Hide Completed (rows 600–660), mostly under Aegis's bar.

**Portrait** is Aegis's too since layout revision 27 (section "The map in portrait" below). Until
then it kept the game's own map tab (r14: a portrait viewport read `map`, nothing drawn).

**Checked live (r14, landscape faked phone):** the bar, Clear marker and context `map_cards` with 8
items; resting the pointer on a tour icon (Gods and Love) brought up the game's card and Aegis's Go to
Tour; its tap asked Travel in Aegis's Yes/No, and NO came back to the map tab. `map_hold` on the sea
set a marker, Clear marker removed it (`cleared`); `map_hold` on the icon asked Travel (log: "Go to
Tour"). Close left the menu (`explore`).

### The card at one side (M-C1)

The person chose mockup M-C1: the tour's card fixed at one side of the screen, not beside the tapped
icon. Aegis draws it and drops the game's card at the draw (touch-dt r65–r68).

**Why at the draw.** The game's card couldn't be hidden in the engine (aegis-touch2 r11–r13):
- Its widgets are plain Entity / EntityGroup objects, not the pages' UI entities (vtable 0x41c5d90).
  The pages' hidden flag (0x18f7c20) on a WorldMapPage entity group (+0x158) crashed the game in r11
  (ACOdyssey.exe+0x18a04b0).
- Emptying +0xf0 through the game's setter (a reference kept on the card) left the widget up (r13).
- Writing the entity group's +0x139 (1 while the card is closed) left it up too; the closed card's
  groups also had bit 0x4000 (and 0x40) set in +0x78 (r13).
- Not tried, and no longer needed: the entity visibility call the dialogue uses on its choice widget
  (0x18fd580, docs/DIALOGUE.md §4), on the card's root entity group. The same call crashed on a page's
  root (gotchas), and the root is found only by scanning text components for the card's title.

**Which draws are the card** (live, touch-dt r65, `screen order` with the pointer on The Urban
Household's icon and then off it):
- The frames differ by 27 draws. 25 of them are one run at the very end of the UI pass, between the
  last of the map's UI and the UI composite (VS fb7fdd4f6320831f, PS 5317c567aa422b99): UI sprites
  (the frame pieces, the emblem, the photo) and the menus' text (title, category, tags, details, the
  hint), interleaved. The other two are a sprite that moved (the Icon texture, also drawn in the
  region panel) and the shade's leftover binding.
- The run opens with a UI sprite whose t69 and t70 are both 64×64 BC7 (the same texture for every
  card). No other draw on the map has it. Pottery in Athens' card had the same run, with its own
  photo and emblem; the Unexplored site's card (vtable 0x44417d0) opens the same way (r65).
- The card's photo is its Image (+0x260, a 512×512 BC7, the draw that sets the detector's
  `map_card`), and the emblem in its corner is its Icon (+0x268, 128×128 BC7).

**Dropping it** (`menus_ext::skip_game_card`): the card is a run in the modules' skip sets
(`screen_skip_run`, owner `map-card`, core/screen.h). A set of views or pixel shaders can't take it:
its text has the same pixel shader and t70 as the tab names, the hints and the region panel's text,
its panel pieces share the 16×16 BC1 frame texture with the map's other panels, and its opener and
photo are views known only at run time. So while the run is set, from the opening draw up to the UI
composite, the UI sprite, text and screen draws on that context are skipped (ctxhooks' existing
skip, after classification). A run still open a whole frame later ends at the Present.
`screen skip` lists it with `"run": true`, the runs opened and the draws dropped. The detector and the
menus' picture sink see the draws before they are dropped, so `map_card` and the photo still come
through (r66: context `map_cards`, signals `map`, `tabs`, `map_card`; 1 run of 25 draws dropped a
frame; r68, as a skip-set run: 243 runs, 6055 draws, about 25 a run). Aegis turns it on while it draws the map tab and the card up is a tour's; it stays on while
the card closes (the view model empties before the game's card fades), and goes off when a card that
isn't a tour's comes up or the map tab goes. So a site's or a place's card stays the game's (r66).

**Aegis's card** (`ui::MenuScreen::SideCard`, drawn by `draw_menu`):
- at the far side from the thumb (left for `hand` right or both, right for left), 320 pt wide at most,
  from the top of the safe area down to above Clear marker;
- the game's photo across the top (2.1:1, fading into the glass), the category's emblem over its
  corner, then the category, the title, "8 stations · 16 min" (a gold tick when the tour is done) and
  the card's Description. When the side is short the text gives up lines first, then the photo shrinks
  to 2.8:1, then it goes;
- an item `mnu.<serial>.c` without an action, so a tap on the card stays off the map under it (a tap on
  the map moves the pointer, and off the icon the card closes);
- Go to Tour is the primary under the thumb, as before.

**Checked live (touch-dt r66, landscape faked phone, hand right):** on The Urban Household's icon the
game's card was gone and Aegis's showed its photo, emblem, DAILY LIFE, the title, "8 stations · 16
min" and "Explore a typical Athenian home." Moving off the icon closed it with nothing left behind;
back on it, it showed again with no frame of the game's card in the screenshots. An Unexplored site
kept the game's card (skip off). Go to Tour asked Travel in Aegis's Yes/No; NO came back to the map
with the card. A tap on the card's item (`quiver touch action mnu.7.c`, press and release) left the
card up (log: "not a target"). r67, hand left: the card at the right, Go to Tour and the bar at the
left. r68 (rebased on dev.32, the skip-set run): the same for The Urban Household and Pottery in
Athens (5 stations · 13 min, its two-line description), and the site kept the game's card. The done
tick is CPU preview only (`tools/ui-preview/menus … map`): no done tour's icon was tried.
- **Seen, not changed:** with `hand` left, the game's right-column hints Cycle Icons and Hide
  Completed (rows 600–660) show beside Clear marker; for the right hand they are under the bar.

**Portrait:** the card is a bottom sheet (next section).

### The map in portrait

The person chose (2026-11-28) to have Aegis draw the whole map in portrait as well, so the game's tab
bar and hints go there too. Both the in-world map (M, the compass's tap) and the tour menu's Map tab
get it. Landscape is unchanged. Built and checked in aegis-touch2 r40–r44 (faked portrait phone 393 ×
852 pt, safe 59/34, hand right, items, groups and streams; window held at 332 × 720; real clock, 30
fps cap); the screenshots below are scaled back to 332 × 720.

**The frame is the game's portrait render.** world/menus.cpp no longer leaves the map tab to the game
when the window is portrait (`map_portrait` is now only the lab's `menu pmap game`). The context is
`map_cards`, which has no `menu_cards` in it, so dialogue's pan (world/dialog_pan.h) stays off and the
game renders its map at the window's shape: the map fills the phone, not a slice of a 16:9 frame.
From the Tours tab (which takes the 16:9 frame) the pan ends 0.8 s after the Map tab comes up, as for
the game's own map before. map_touch already worked from the frame's camera (fov 50° vertical,
aspect 0.4611 read live), so the fingers drive the map as in landscape:
- **Drag** (r40, `map_stream` at 120 Hz): 0.2 of the height at camera distance 2489 moved the centre
  464.3 units, which is 0.2 × 2 tan 25° × 2489; at 4979, 928.7 (r43).
- **Pinch** ×2 about (0.5, 0.4) halved the distance (5189 → 2699 camera height) and moved the centre
  232 toward the point, which kept it still (r40); ×0.5 about (0.3, 0.6) doubled it and moved the
  centre by (214, 232), the point's offset at aspect 0.4611 (r40).

**The game's chrome in portrait** (r40, `menu pmap aegis 0 1` and the game's own page with `menu pmap
game`): the game lays its map page out again for the narrow frame. Its tab strip (cut off at both
sides) sits on a line at 10 % of the height; the right column's hints (Tours Only) start at 89.6 %, the
bottom row (Esc Back, Set Marker, Zoom, All Photos) at 96 %. The band kept is 10.6–88.5 %
(`kMapChromeTopPortrait`, `kMapChromeBottomPortrait`, menus_ext.h; the lab's `menu pmap <top>
<bottom>`): the strip below it is under Aegis's bar (88.5–95 %) or the home indicator. Since dev.38
master also drops the key prompts' glyphs on the map (`[touch] key_prompts`). Not cut: the region
panel ("Region Objectives", 0/1 Tours, 0/7 Discovery Sites) that the game shows mid-right while no card
is up. It opens with the same 64 × 64 BC7 sprite as the cards (r41 `screen order`: draws 400–406), so
the card's skip run takes it while a tour's card is up and leaves it otherwise, as in landscape, where
it sits under Aegis's column.

**The layout** (src/ui/menus.cpp, `draw_menu` in portrait over a live view):
- the bar at the bottom (Close and the tabs), as on the other portrait screens;
- Clear marker as the ghost at the top, away from the thumb (top leading; trailing for the left hand);
- with a tour's card up, a **bottom sheet** (`bottom_sheet`, M-C1's portrait form): across the width
  above the bar, the game's photo on top at 2.6:1 (shrinking to 3.4:1, then gone), the emblem over its
  corner, the category, the title, "9 stations · 21 min", up to three lines of the Description, and Go
  to Tour at its foot, nearest the thumb. It is at most 40 % of the safe height above Go to Tour (about
  the lower 54 % of the screen with the bar). The whole sheet is the item `mnu.<serial>.c`, so a tap
  on it stays off the map; Go to Tour is its own item on top. CPU preview: `tools/ui-preview/menus
  <png> <out> map portrait right`.
- The phone's own Filter icons (Tab) and Photos (F3) go down the top trailing edge (`map-cards-portrait`,
  layout revision 27; the top leading edge for the left hand, `map-cards-portrait-left`), since the
  bar and the sheet fill the bottom; landscape keeps them at the bottom leading corner
  (`map-cards-landscape`). The lab has no phone to draw them: static (`quiver touch validate`, and
  `quiver touch status` showed revision 27 and context `map_cards`, r42).

**Keeping the icon in view** (world/map_touch.cpp, `map_touch_sheet`, `reveal`). The game's card is
the one for the icon under the resting pointer, and the map opens with the pointer in its middle
(on the player, often a tour's icon), so the sheet would cover the icon its card is about. When a new
card's sheet comes up and the pointer is less than 4 % above the sheet's top or under it, Aegis takes
the map's camera (as at a gesture), moves the centre over 0.35 s (a smoothstep) so the icon lands at
55 % of the sheet's top (at least 20 % of the height), within the map's edges, and moves the pointer
with the icon every frame, so the game keeps the card. Live: on M, Gods of Olympia's icon went from
(0.497, 0.499) to 0.255 with the card up throughout (r41–r43: one `menus: cards` serial, log `map: the
sheet covers the card's icon …`); The Battles of Pylos and Sphakteria from 0.718 up to 0.40, where
the map's south edge stopped it, still above the sheet (r41); Gods and Love from 0.568 to 0.25 (r43);
the Tours tab's Map tab the same as M (r43).

**Travel's Yes/No keeps the portrait map.** Go to Tour's Yes/No (`confirm_cards,menu_cards`) used to
start dialogue's pan, so the game re-rendered at 16:9 for the dialog and at portrait again after it.
Now `menus_portrait_map_confirm()` (a Yes/No whose page below is the tour menu on its Map tab,
`Snap::over_map`, in a portrait window) keeps the pan off: the map behind the Yes/No is the one the
person was looking at (r42–r44: `pan` off throughout). The map's cut is off under the Yes/No, as in
landscape: with it on, it also cut the game's shade, leaving bright strips at the top and bottom
(r43); now the dimmed tab names show at the top. **The game also re-centres the map when the Yes/No
closes** (on the player: r41, in portrait and in landscape: −758 from 0 after NO). In a portrait
window map_touch puts back the view the person left (`map: back from a Yes/No: the view kept`; r42:
(−5429, −590) before and after; r43 after a drag and a pinch: (−3445, −1331) before and after, with the
card back up). Landscape keeps the game's re-centring (not changed here; the same code would do it).

**A pointer outside the portrait window.** Turning the phone upright with the map open leaves the
pointer where the landscape window had it, outside the narrow one, and the game scrolled the map
toward it to the map's edge (r41: from (−4331, 551) to (4547, 6359)). In a portrait window, while no
finger is down, map_touch now checks the pointer every 15 presents and puts it back in the middle when
it is outside or on the window's last pixels (r43: pointer at 3.584 of the width after the turn, back to
the middle; the centre held at (−3445, 638)).

**Checked live in portrait (r40–r44):** M and the Tours tab's Map tab open as Aegis's (no tab bar or
hints; context `map_cards`; `menu pmap` says `tall`); drag and pinch as above; a resting pointer on a
tour icon brings up the sheet (Gods of Olympia, The Oracle of Delphi, Pylos and Sphakteria, Gods and
Love); Go to Tour (`menu cards tap p`) asks Travel in Aegis's portrait Yes/No, NO comes back to the
same view with the card, YES travelled (r44: `travel on serial 12: done`, the world, the map handed
back); a long press on Delphi's icon asked Travel (log `long press … Go to Tour`), on land it set a
marker, and Clear marker removed it (`cleared`, r40, r43); Close left for the world (`explore`); the
Map tab back to Tours took the 16:9 pan and the Tours list again. **Landscape** (r41, r44, same
builds): the bar, Clear marker, the side card at the left and Go to Tour as in "The card at one side",
no sheet (`sheet` 0) and no reveal.

**Not checked:** a real phone (its Filter icons and Photos buttons in the portrait layers, and how
`avoid: move` treats Aegis's items); the left hand in portrait; a done tour's tick in the sheet (CPU
preview only); the Timeline tab and Help from the portrait map (unchanged code paths).

## Not built yet

- The Timeline's pictures.
- The YES/NO and the tab names in other languages.
- PressStartPage ("press any key") stays the game's, with the layout's tap.

## Brief for the next agent

The menu screens up to dev.28 are built and shipped. Read the sections above first. This section is
what you need to carry on.

### The code

- `src/ui/menus.{h,cpp}` holds the shared UI, which is host-buildable:
  - `MenuScreen`, `MenuRow` (Plain, Toggle, Stepper, Slider, Section), `draw_menu`, `draw_confirm`;
  - `Scroller`: 1:1 drag, rubber band, momentum, spring.
- `tools/ui-preview/menus` draws a sample screen over a screenshot on the CPU.
- `src/world/menus.{h,cpp}` holds the game side:
  - the MenuManagerGame update hook;
  - the snapshot (`take_snapshot`, one `Kind` per screen);
  - actions queued from the phone's taps (`Act`, `run_action`) and option sets (`apply_option_sets`);
  - hiding (`apply_hiding`);
  - drawing (`draw_screen`);
  - the phone's items and groups;
  - the context filter (`menu` → `menu_cards`, `confirm` → `confirm_cards,menu_cards`);
  - the lab verb `menu`;
  - the game's pictures: `pic_ref` (the chain), `sprite_sink`, `pics_update` and the atlas, `pic_for`.
- `src/world/menus_ext.h`, `menus_timeline.cpp`, `menus_map.cpp`: the Timeline and Map tabs (reading,
  Travel, their screens, the lab's `menu timeline|map|entity`). menus.cpp reads them into `Snap::ext`.
- To add a screen:
  1. Add a `Kind`.
  2. Read it in `take_snapshot`. Keep values that change during a drag out of `Snap::operator==`, as
     `Snap::vals` does, so item ids stay stable.
  3. Draw it in `draw_screen` with item keys (`keys.push_back({key, Act, index})`).
  4. Run its actions in `run_action` on the UI thread.
  5. Decide whether the game's page is hidden (the flag) or covered (`g_hide_cover`: its keys must
     keep working).

### The gotchas (all seen live)

- **SetVisible crashes.** `0x18fd580` (entity, false, true) on a page's root entity crashed the game,
  inside the protector's section (touch-dt r32). Use the game's hidden flag `0x18f7c20`
  (entity, hidden, immediate), which is what it uses itself when closing pages.
- **A hidden page takes no keys.** Q/E stopped in the hidden tour menu (Esc still worked). Pages
  driven only through calls (pause, dialogs, options) are hidden; the tour menu is covered by an
  opaque backdrop so Esc, Q and E reach it.
- **The update runs on worker threads.** MenuManagerGame's update (vtable 0x442d508 slot 25, hooked)
  runs on threads that change (624, 640, 644…). The game's own calls worked from it. Read the page
  stacks there, not at Present: the hub's lock is at +0x258.
- **Handle pointers.** Most object fields hold a pointer to a handle `{object, meta}` (valid while
  bit 31 of meta is set): `hptr(field) = deref(rd(field))`. Exceptions are plain pointers:
  - the Tours page's view model (+0x150);
  - the Characters page's view model (+0x168);
  - array elements are pointers to handles: `deref(rd(arr + i * 8))`.
- **Static RE is not always the live truth.** Here it got two things wrong:
  - the Discovery Tour's pause is a BladePage, not a PausePage;
  - the tour menu is a MainMenuPage, not a SuperPage.

  Check page types with `menu` before trusting a static reading.
- **Text:**
  - `loc_text` (src/world/loc.h) resolves string ids from any thread.
  - A text component shows the id at +0x124 (`menu texts <filter>` finds them).
  - Some labels are set as text with id -1 (YES, NO, the tab names), so they have no id to look up.
- **Lab screenshots in portrait.** With a portrait viewport the window is held at 332×720, and the
  lab's screenshot stretches it across the 1280×720 display: scale it back to 332×720 to see it.
- **The game's UI textures are upside down** (stored bottom row first, r47): flip v when sampling them.
- **Texture addresses are reused** (r46): never keep a picture keyed only by its pointers across
  screens; the atlas forgets pictures as soon as a screen stops wanting them.
- **`quiver lab kill` says "nothing runs" even when it stopped the game** (r46–r52, the logs end at the
  kill): don't read it as a crash.
- **Fake viewports persist across launches**, and a portrait one moves the game's clicks. Send
  `quiver touch viewport none` before clicking through the title menu.

### Lab recipes (touch-dt, 1280×720, real clock, 30 fps cap)

In what follows, `Q` stands for `quiver --machine rayblaster lab`, and every command takes
`--source agent:<you>`.

1. **Build and deploy.**
   - Build: `scripts/package-port odyssey ~/Games/ubi-library/assassins-creed-odyssey`. Symlink
     `third_party` from the main checkout if your worktree lacks it.
   - Add `fps_limit=30` under `[reflex]` in `build/ports/aegis/mod/aegis.ini`.
   - Launch: `Q launch touch-dt --mod build/ports/aegis/mod --wait frame`. After a rebuild,
     `cp build/ports/aegis/d3d11.dll build/ports/aegis/mod/` is enough.
2. **Reach the title menu.** Press `Q key touch-dt space` about 8 times, with
   `Q wait touch-dt frame --stable` between presses. Then poll `Q call touch-dt menu` until the top
   page is TitleScreenPage (about 3 minutes from launch).
3. **Enter the Discovery Tour.** `Q click touch-dt 0.15 0.51`, then `Q wait touch-dt in-world`. Esc
   opens the pause; Tab opens the tour menu.
4. **Fake a phone** (over `ssh rayblaster`, PATH with ~/.local/bin):
   - landscape: `quiver touch viewport landscape_right --hand right --items --groups --streams --lab touch-dt`;
   - portrait: `quiver touch viewport --file <json>`, a viewport with `video` equal to `screen`
     393×852, safe 59/34, and items, streams and groups set to true;
   - `quiver touch status --lab touch-dt` shows the context, groups and items.
5. **Drive the screens.**
   - `Q call touch-dt menu cards on|auto`;
   - `menu cards tap <key>` (keys: `p`, `b`, `g`, `y`, `n`, `r<n>`, `r<n>.inc`, `t.<i>`, `all`);
   - scroll or slide with `quiver touch action mnu.<serial>.l` (or `.r<n>`), `--phase press|value|release --at x,y`.
6. **Read the game.**
   - `menu`: stacks and top page;
   - `menu tours`, `menu super`, `menu options`, `menu texts <filter>`;
   - `mem rq <addr> <n>`, `mem rf …`, `mem vt <rva> [n]` (heap objects by vtable), `mem fp <value> 0`
     (who points here).
7. **Static RE.**
   - Export the image from the Ghidra project with `ExportImg.java` (about 300 MB, in
     scratch/menus-re; delete it afterwards).
   - The helpers are in scratch/menus-re/scripts: `vt.py`, `vtcmp.py`, `props.py` (reflection
     property tables: offsets, property hashes, setters), `xr.py`, `refs.py`, `sigs.py`.
   - The `dc` wrapper decompiles read-only. Property and type hashes are CRC32 of their names; page
     hashes are CRC32 of the page type's name.

### What is open

- **Characters, live.** Dev.30's locked rows, the current mark, the accept sound and the read-back
  are static RE plus a CPU preview. Check them live. Also check whether mounts set IsLocked (their
  init wasn't read) and how the game says how to unlock a character: its card view model (+0x28)
  has a description and a DiscoveryObjectiveProgressViewModel at +0x280.
- **The game's own select sound.** Does the character list's button carry a SoundUIAction of its own,
  or play the generic accept that Aegis plays?
- **Labels:** "N/M Unlocked", "Current", "Selected", "Locked" and "Select" are English; find their
  string ids (`menu texts Unlocked`).
- **The Timeline's pictures**: section "Map and Timeline". **The map card** for sites and
  places (they keep the game's card): section "The card at one side (M-C1)". The region panel on the
  portrait map, and keeping the view after a Yes/No in landscape: section "The map in portrait".
- **Labels with no id** (YES, NO, the tab names) are English.
- **Pictures:** tour rows can only show their category's emblem, since a tour's own photo isn't loaded
  until it is featured (r46). The Characters tab's landscape far side is empty.
- **The title:** Continue could carry the save's name and date (the slot at the view model's +0x358,
  unread). The delegates at +0x2b0 and +0x360 were not run.
- **No real phone** has pressed any of this yet; all checks used the faked viewport.
