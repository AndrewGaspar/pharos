# Odyssey Discovery Tour: touch layout

`discovery-tour.json` is a Quiver touch layout (schema 1) for Assassin's Creed Odyssey's
Discovery Tour (`ubisoft:5059`) streamed full screen to a phone, in portrait and landscape
(Quiver `design/TOUCH-SDK.md` §9).

- **What the phone draws.** Odyssey draws its own menus, map, cards and Learn More, and the
  pointer drives them. The phone draws only the `overlay` buttons listed for the current
  context, inside `safe`, in the corners or at the bottom centre, so the same anchors work in
  both orientations. The phone's menu button is at the top trailing corner, so buttons there
  start 56 pt down.
- **Where the contexts come from.** Aegis reports them (`docs/TOUCH.md`). Before Aegis
  connects, or with no mod, only the `default` layer applies.
- **How it is delivered.**
  - `scripts/package-port odyssey` copies the layout into the mod as `touch.json`, and Aegis
    sends it with `quiver_touch_layout` at start.
  - Quiver's `mods/5059/touch/` default file can carry the same JSON for a game without the mod.

## Per context

| Context | Gestures | Overlay buttons |
| --- | --- | --- |
| `default` | tap = left click at the point, long press = right click, drag = camera, pinch = wheel | Back (Esc), Map (M), OK (Space), Interact (E) |
| `explore` | tap = `dt.walk_to` at the point, double tap = E, drag = camera (mouse motion ×2) | Pause (Esc), Map (M), Tours (Tab): quiet, `avoid: fade`; Interact (E) |
| `tour_card` (with explore) | as explore | Start tour (E), Close (Q) |
| `info_card` (with explore): a station's in-world card (title, photo, caption, "E LEARN MORE", "HIDE") | as explore | Learn more (E), Hide = right button (the card's only dismiss; it toggles; Q does nothing there) |
| `map` | tap = move the pointer only (hover)*, drag = left drag (pan), pinch = wheel 360/doubling (zoom), long press = right click (Go to Tour) | Back (Esc), `avoid: none` |
| `map_card` (with map) | as map | Go to tour = right button where the pointer is |
| `menu` | tap = left click, drag = wheel (scroll), long press = right click (Details) | Back (Esc), `avoid: none` |
| `tour_info` | drag = wheel; taps do nothing (its legends aren't buttons) | Close (Q), Transcript (F), Audio (E), Hide text (Space), `avoid: none` |
| `dialog` (also any shot of the world without the HUD compass) | tap = left click (picks a choice; in narration it hides the subtitles) | Close (Q), Skip (Space), Learn More (E) |
| `confirm` | none (the dialog ignores clicks) | Yes (Space), No (Esc), `avoid: none` |
| `loading` | none | none |
| `rotate-hint` (portrait, over `menu`, `confirm`, `tour_info`, `dialog`) | as the context | a "Turn sideways to read this" label (takes no touches): these screens stay in a 16:9 box in portrait |

\* **Map tap.** A tap on the map only moves the pointer (`"tap": {"mouse_move": "point"}`, on
Quiver master and installed since 2026-11-25). A left click there would set a marker on the
tour icon, and the marker then hides the icon's card.

The person's map flow:

1. Pinch to zoom.
2. Tap a tour icon. The card opens while the pointer rests on it.
3. Tap **Go to tour**.
4. Tap **Yes**.

This works through the mod and was checked in the lab: hover → card, right click → Travel,
Space → travel and load.

## Verification

- **Schema.** The JSON validates with Quiver master's `quiver touch validate` (built from
  `~/code/ubisoft-linux`, 2026-11-25, with `mouse_move`). Revision 9 has 12 layers and 25 widgets
  (the installed `quiver touch validate`, 2026-11-25).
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
| Z | auto-move |
| E | interact, Start Tour, Learn More, Play Audio, next menu tab |
| Q | close a card or Learn More, previous menu tab |
| Space | skip a line, Yes, hide Learn More text |
| Esc | back / pause / No |
| Tab | tour menu (on the map: tours only / all icons) |
| M | map |
| F | transcript |
| F3 | photo mode |
| R | Reset Progress in the tour menu: never bound |
