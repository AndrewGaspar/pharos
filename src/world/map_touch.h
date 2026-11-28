#pragma once

namespace aco {

// The phone on Odyssey's world map ([touch] map; docs/TOUCH.md, "The map"). Layout revision 11
// binds the map's one- and two-finger drag to `map.gesture`: a stream of Press, Value and Release
// with the fingers' centroid (x, y) and value = log2(span / span at Press) / 8 (TOUCH-SDK §5,
// "Gesture streams"). Aegis turns it into the map camera directly: the map point under the fingers
// stays under them while they pan and pinch, with momentum after a fling and a rubber band at the
// zoom and pan limits. It writes the camera's target (an Entity the map camera sits above) and the
// map's height limits (WorldMapManager +0x88/+0x8c, set equal), so the game's own wheel steps and
// smoothing don't apply. The phone can zoom out to [touch] map_zoom_out.
//  - `map.hold` (long press): on a tour icon (its card comes up under the pointer) Go to Tour,
//    elsewhere a left click: sets a marker, or removes the one under the finger.
//  - `map.clear_marker`: removes the custom marker (clicks it; pans to it first if it's off screen).
// Lab verbs: `map` (status), `map_gesture <press|value|release> <value> <x> <y>`, `map_stream
// <x0> <y0> <x1> <y1> <scale> <ms>` (a gesture at 120 Hz), `map_click <x> <y> [left|right]`,
// `map_clear`, `map_hold <x> <y>`.
void map_touch_init();        // DllMain, after quiver_init
void map_touch_on_present();  // Present, before the upscaler's frame advances
void map_touch_clear_marker();  // as `map.clear_marker` (the tour menu's Map tab, world/menus_map.cpp)
// Portrait: Aegis's bottom sheet for a tour's card is up with its top at `top` (a fraction of the
// frame; 0 = none), for card `card` (any id that changes with the card). When a new card's sheet
// covers the pointer (the icon), the map brings the icon up above the sheet over 0.35 s and moves
// the pointer with it, so the game keeps the card (world/menus.cpp; docs/MENUS.md, "The map in
// portrait").
void map_touch_sheet(float top, unsigned card);

}  // namespace aco
