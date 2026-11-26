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

**Status:** static only. Phase 0, the live checks listed at the end, is next.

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

**Photos:** the first build has emblem-only rows; photos come later.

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

**Contexts:** while Aegis's screen replaces the game's page, the screen context's `menu` becomes
`menu_cards` and `confirm` becomes `confirm_cards,menu_cards`. The layout's `menu-cards` layer then nulls
every gesture, and the `menu`, `confirm` and `rotate-hint` layers don't match. `map_touch` (a Travel
dialog over the map keeps its camera hold) and `dialog_pan` accept the new words.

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
| +0xc8 | 0x2f08810 (vm) | a Yes/No; Yes pushes page hash 0xeb7294e2. Most likely Quit to Title Screen (medium confidence) |
| +0x90 | 0x2efff90 (vm) | a Yes/No; Yes sets the quit flag. Quit to Desktop (medium-high confidence) |
| +0x20 | 0x2f089a0 | unclear |
| +0x58 | 0x2f05d10 | unclear: a menu transition request |

- Resume is the page's back.
- Options and Credits are probably data-driven page links; how to open them is a phase 0 item.
- Built so far: Resume, Quit to Title Screen, Quit to Desktop, with English labels until the ids are found.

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
- `menu super`: the tour menu container: its sections and their labels, the tab strips' indices, and
  the child page.

**Acting on the top page** (each queued for the UI thread, waits up to 1.5 s):
- `menu back`: the page's back;
- `menu answer yes|no`: answer the dialog;
- `menu pause quit_title|quit_desktop`: run the pause command.

**Hiding and the cards:**
- `menu hide on|off|auto`: hide the top page's widgets, or follow the cards.
- `menu cards on|off|auto`: draw Aegis's screen without a phone, never, or from the option and the phone.
- `menu cards tap <key>`: send the phone's tap on item `<key>` of the drawn screen.

`[touch] menu_cards` (default off) turns the screens on for phones. The hook goes in only when that
option is on or in the lab.

## Phase 0: live checks still needed

1. The update hook runs on the UI thread, every frame in menus.
2. The stacks and page types on: the title, main menu, pause, options, each tour-menu tab, Travel and Apply.
3. A Yes/No's title and body, and its answer, on Travel and Apply. Where the YES and NO labels come from.
4. Pause: back, and the commands (Quit to Desktop, then that box's No). How Options and Credits open.
5. Hiding: the page keeps running while hidden, and its un-hide restores it.
6. The tour manager's arrays (which count is done and which is total), the tab strips, the section labels.
7. The drawn screens with a faked phone (`quiver touch viewport --items --groups`), in screenshots.
