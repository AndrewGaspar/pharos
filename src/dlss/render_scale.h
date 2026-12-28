#pragma once

namespace aco {

// [upscaler] render_scale: the game's Resolution Scale (PixelDensity), set at startup through the
// game's ini and changed while the game runs the way the game's own Apply does (docs/ENGINE_NOTES.md,
// "Render scale (PixelDensity) while the game runs").
//
// DllMain, before the game reads its ini: writes render_scale (>0, DLSS on) into the ini's
// [Graphics] PixelDensity, and returns the ini's PixelDensity (the scale the game will start at).
float render_scale_preinit();

// Present thread, after config_reload(): applies a changed render_scale to the running game.
// render_scale > 0 sets that scale, halved while [stereo] eye_size=half is in effect (the ini keeps the whole one); 0 restores the Resolution Scale the game's ini had at startup
// (before Pharos wrote its own). The value is also written to the ini, so the next start keeps it.
// Without a verified game build, logs once and leaves the change to the next start.
void render_scale_on_present();

} // namespace aco
