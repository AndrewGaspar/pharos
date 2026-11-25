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
| `confirm` | Yes/No dialogs: Travel, Apply changed settings | key-glyph composite, over the map or a menu |
| `map` / `map,map_card` | the world map; `map_card` while a tour's hover card is up | map terrain or icon shader; card photo |
| `menu` | tour menu tabs (Tours, Characters, Timeline, Controls), title, pause, options | tab bar, or the title/pause background |
| `tour_info` | a station's Learn More panel | full-screen 1920×1080 photograph |
| `explore` / `explore,tour_card` | walking the world; `tour_card` while the guide's tour card is up | HUD compass; card art |
| `dialog` | conversations, their choices, station narration | conversation camera's depth-of-field pass, no compass |
| `loading` | loading screens, and anything else with no 3D world | the loading hint's key glyphs alone, or nothing |

No 3D artifact viewer turned up in the Discovery Tour, so there is no `artifact` context.

## Signatures

Hashes are the first 8 bytes of the DXBC checksum. Texture slots are pixel-shader t69/t70.
Formats are DXGI numbers: 77 BC3, 91 B8G8R8A8_SRGB, 98 BC7.

- **Map:** PS `30702a002fff28a4` (terrain) or `dc97f51365db9f1b` (icons).
- **Title/pause/options background:** PS `ab63cf5b0fe8f038` (VS `40bba184360650d6`).
- **Conversation camera:** PS `b4a44393f70c4a98`. It also runs in some explore scenes, which is
  why `dialog` requires the compass to be absent.
- **The other screens** are drawn with the UI sprite pair (VS `76b57ce1598793e5`, PS
  `97091288f72ad57c`):
  - Tab bar: t69 4×4/91, t70 128×128/98 with 8 mips.
  - Learn More photograph: t69 4×4/91, t70 1920×1080/98 immutable, 1 mip. The tour menu's
    backdrop is the same, so tabs take priority.
  - Map tour card photo: t69 4×4/91, t70 512×512/98.
  - Guide's tour card: t69 128×128/77 with 8 mips, t70 256×256/98.
- **Compass:** PS `4a6d099e4d40262b`, t69 512×16/77.
- **Confirm:** the UI composite (VS `fb7fdd4f6320831f`, PS `5317c567aa422b99`) still has the last
  UI sprite's textures bound, i.e. the topmost element's. In a Yes/No dialog that is a key glyph
  (t69 4×4/91, t70 64×64/77 with 7 mips). The loading screen's Q/E hint leaves the same state.
  So the signal counts as `confirm` only with a map, menu or photo signal. The world's key
  prompts can leave it too, so a dialog in the world would read as `explore`; none was seen
  there. Alone it means `loading`.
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

Limits: the signatures are tied to Odyssey 1.5.6's shaders and UI textures. A new screen that
none of them match falls back to `explore` while the 3D world renders and to `loading` when it
doesn't.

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
| Learn More legends | not clickable | F transcript, E audio, Space hide text, Q close |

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
- **Select item N without the pointer.**
  - Dialogue: the number keys (live).
  - Lists: Up/Down move the highlight in dialogue choices.
  - Tabs: Q/E.
  - Dialogs: Space/Esc.
  - Map: right click on the icon.
