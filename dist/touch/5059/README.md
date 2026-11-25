# Odyssey Discovery Tour: touch layout

`discovery-tour.json` is a Quiver touch layout (design/TOUCH-SDK.md in the Quiver repo, schema 1)
for Assassin's Creed Odyssey's Discovery Tour (`ubisoft:5059`) streamed to a phone. It uses only
the game's own keyboard and mouse bindings, so it works on vanilla Odyssey with no mod. Its
controls sit off the picture, in portrait, landscape with both hands, and landscape with one hand
on either side.

The layout is a candidate for Quiver's default file `mods/5059/touch/`. It has not been delivered.

## Bindings

The bindings come from a lab instance of Odyssey 1.5.6 (vanilla, 1280×720, 30 fps cap) on
2026-11-25. **Live** means the input was sent in the Discovery Tour and a screenshot showed the
result. **Menu** means the binding was read from Options > Controls > Customize Controls; that
screen and each prompt legend were also screenshotted. Odyssey writes no ControlMappings.xml to
the prefix or install, so there was no file to cross-check. The bindings are the game's defaults.

| What | Input | How it was verified |
|---|---|---|
| Move | W A S D | Live: W walked into a tour marker. D and A panned the map. Menu. |
| Walk (slow) | Ctrl held | Live: Ctrl+W covered 4 m in 2.5 s (1.6 m/s). Menu ("Walk Action: Hold"). |
| Auto movement | Z (toggle) | Live: Z ran forward without other input, and a second Z stopped it. Menu. |
| Camera | Mouse motion | Live: 400 counts turned the camera about 50°. |
| Camera (keys) | Arrow keys | Live: Left, Up and Right turned the camera. Menu (Camera: Up, Down, Left, Right). |
| Interact, Start Tour, Learn More, Play Audio | E | Live: started a tour from its card, opened Learn More at a station, and confirmed the highlighted dialogue line. Prompt legends. |
| Skip line / Yes / Hide text | Space | Live: skipped a dialogue line, confirmed Travel (Yes), and hid or showed the Learn More text. Prompt legends. |
| Close (tour card, Learn More) | Q | Live: closed the tour card and the Learn More panel. Prompt legends. |
| Show transcript / more info | F | Live: switched the Learn More panel between Learn More and Transcript. Prompt legend. |
| Tour menu | Tab | Live: opened the menu (tabs Map, Tours, Characters, Timeline, Controls). HUD prompt. |
| Menu tabs | Q (previous) / E (next) | Live: E went from Map to Tours and from Tours to Characters, and Q went back. Legend. |
| Map | M | Live: opened the map. Menu ("Map M"). |
| Map: select / set marker | Left click | Live: a click on a tour icon set a marker there. Legend: "Set marker". |
| Map: Go to Tour | Right click on a tour icon | Live: opened the Travel dialog. Space travelled to the Laurion Silver Mines. Card legend. |
| Map: zoom | Wheel (up = in) | Live: the map zoomed out and in. Legend: "Zoom". |
| Map: pan | Left drag, or W A S D | Live: a 240×120 px left drag panned the map about 225×113 px (it follows the pointer), and D/A panned it. |
| Tour list: Go to Tour / Details | Left click / right click | Live: a click on a tour opened Travel ("Your character will be moved"), and Esc answered No. Card legend. |
| Lists: scroll | Wheel | Live: the Daily Life list scrolled. |
| Dialogue choice | Left click on the line | Live: a click on "I would like to begin the tour" began the tour. |
| Back / pause | Esc | Live: Esc left the map and the tour menu and answered No in the Travel dialog. On the world or a tour card, Esc opens the pause menu: it does **not** close the card (Q does). |
| Photo mode | F3 | Live: F3 opened photo mode (W A S D, mouse rotate, wheel zoom, Space photo, Esc back). On the map, F3 toggles All/My Photos instead. Menu. |

Some things were found not to work, or are not bound:

- **Clicking Yes in a dialog does nothing.** A click on the Travel dialog's YES didn't change
  the screen, so the layout has an **OK** (Space) button.
- **Learn More photos have no zoom or pan.** Five wheel notches over the photograph changed
  nothing (RMSE 3e-5). The panel only toggles transcript (F), text (Space) and audio (E), and Q
  closes it. Pinch and two-finger drag do nothing there.
- **A pad stick and the mouse don't mix on the map.** After the left pad stick moved the map's
  ring cursor, the next click set a marker in the wrong place and recentred the map. W A S D
  keeps the map in mouse mode: after D, a click landed exactly on the tour icon. The stick is
  therefore bound to **four keys** (W A S D), not `pad_axis`. Half-tilt analog walking (verified)
  is given up for this.
- **Not verified, so left out:** X (Whistle / Call Mount) brought no horse at the mine. The
  station prompt "Hide" (a mouse button) didn't clearly respond to middle or right click.
- **Never bound:** R, which is Reset Progress in the tour menu.

## The layout

### Picture gestures (every orientation; context `default`)

| Gesture | Binding | What it does |
|---|---|---|
| Tap | left click at the point | Map: select or set a marker. Lists: Go to Tour. Tiles, tabs and dialogue lines. |
| Double tap, long press | right click at the point | Map: Go to Tour (then **OK**). Lists: Details. |
| Drag | mouse motion ×1.6 (×2.4 in portrait) | Swings the camera. |
| Two-finger drag | wheel | Scrolls lists and text, and zooms the map. |
| Pinch | wheel, 360/120 per doubling | Zooms the map (spread = zoom in). |
| Swipes | none | A fast camera flick would also fire them. |

### Widgets per orientation

Placement was checked with the phone's own placement code (`quiver-mobile` `touch_viewport` +
`deck`, run on the host) for an iPhone 17 Pro (402×874) and an iPhone 15 (393×852). The check
covered the phone's menu button and the camera cut-out (both `reserved`) and the 44 pt minimum.

- **Portrait.** The bottom deck holds two rows: Back, Map, Tour, Info, Photo; then Close, Auto,
  Walk (a Ctrl toggle). The move stick is at the bottom left and a camera d-pad (arrow keys) at
  the bottom right. Interact sits between them with OK above it. A scroll strip (wheel) on the
  right scrolls lists and zooms the map. The top-right corner is left for the phone's menu
  button. Nothing is dropped.
- **Landscape, two hands (about 80 pt bars).** The cut-out is mid-height in one bar, so each
  orientation has its own layer.
  - `landscape_left`: Map, Back, Close, OK and the stick on the left. Interact is at the bottom
    right, under the cut-out. Tour goes in the gap under the menu button if the phone has room.
  - `landscape_right`: Map above the cut-out and the stick below it on the left. Back, Close, OK
    and Interact are on the right.

  Tour (Tab) drops on smaller phones. Map, then Interact (E = next tab), reaches the tour list.
- **Landscape, one hand (about 160 pt bar, `hand` right or left).** The column next to the
  picture holds Map, Back, Close and OK. The stick and Interact share the bottom, with Interact
  in the outer corner. The outer column holds Auto and Tour. Those two drop when the cut-out is
  on the thumb's side: `landscape_left` with the right hand, `landscape_right` with the left.
  Turning the phone the other way brings them back.

### Context layers (need a mod)

With no mod the context stays `default`, so these layers are inert in a vanilla game. A mod
that reports Odyssey's state turns them on:

- `explore`: tap does nothing (see below), double tap is Interact, and long press is the action
  `dt.walk_here` at the point.
- `map`: one-finger drag pans the map (left mouse drag).
- `artifact`: swipe down closes (Q), swipe up hides or shows the text (Space), and a sideways
  swipe switches transcript and notes (F). Drag is off.
- `menu`: a sideways swipe changes tabs (E/Q). Drag is off.

## Known limits

- **A tap on the world jerks the camera.** The tap gesture moves the pointer to the touch and
  then clicks. In the world, Odyssey reads that pointer jump as mouse-look: a lab click at
  (896, 360) swung the camera up to the sky. Taps are meant for the map, menus and dialogue. In
  the world, use drag. The `explore` context layer fixes this once a mod reports it.
- **Map drag is mouse-look by default.** One-finger drag moves the map cursor, not the map. In
  `default`, pan with the move stick or the camera d-pad; with a mod, `map` makes drag pan.
- **Walk is in portrait only.** Ctrl is a toggle that stays held while on, so taps meanwhile are
  Ctrl+clicks. In landscape the stick always jogs.
- **The phone path is untested.** Gestures, haptics and widget drawing were not tested on a
  phone. The lab sent the same keys, clicks, drags and wheel notches with `quiver lab`. The
  layout was validated (`quiver touch validate`) and pushed to the lab instance's touch hub
  (`quiver touch send/viewport/context/action --lab`), which accepted it.
