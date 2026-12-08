#pragma once

namespace bifrost {
// [upscaler] render_scale: Valhalla's own Resolution Scale (PixelDensity), set from bifrost.ini.
// 0 leaves the game's setting alone; a value > 0 is written to ACValhalla.ini at startup (before the
// game reads it) and, while the game runs, applied the way the game's Screen options apply their
// Resolution Scale slider, so the render size changes within a frame or two (docs/PORTS.md, "Render
// scale").
void scale_preinit();
// Called about once a second from the presenting thread: applies a changed render_scale.
void scale_poll();
// Called every frame: while render_scale > 0, puts it back if the game changed Resolution Scale.
void scale_guard();
}  // namespace bifrost
