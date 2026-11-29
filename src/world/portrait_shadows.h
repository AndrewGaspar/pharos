#pragma once

namespace aco {

// Odyssey's sun shadow cascades in a portrait frame ([touch] portrait_shadows; docs/ENGINE_NOTES.md,
// "Odyssey: sun shadow distance follows the frame's aspect").
//
// Odyssey scales its sun shadow distance (the four cascade splits, 4/16/48/128 m at 16:9) by
// (16/9) / aspect, so a portrait window's cascades reach 3.9 times as far (493 m at 9:19.5) and
// cover twice the area each at half the texel density: interiors lose the roof's shadow and fill
// with sunlight and lit haze. The aspect it reads is a per-view copy the engine makes every frame
// (view info +0x28, from the camera's +0x2fc). Aegis patches that copy, in the engine code that
// writes it, to 16/9 whenever the frame is narrower than square, so a portrait frame gets the
// shadows of a 16:9 one. The camera, its projection and the frame are unchanged, and the only other
// reader of the copy clamps any aspect up to 16:9 to the same value. Costs a few instructions per
// view per frame. Landscape and square frames are never touched.
void portrait_shadows_init();  // at DLL attach: checks the code's bytes, installs the patch
void portrait_shadows_on_present();  // follows [touch] portrait_shadows live

} // namespace aco
