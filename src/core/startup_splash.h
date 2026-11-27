#pragma once

#include <windef.h>

namespace aco {

// Paint this game's embedded pair into its existing layered startup window while it loads.
// In automatic mode the worker confirms the splash's own display supports stereo first.
// Both log when the game's own artwork window appears and goes, timed from this call (DllMain).
void start_stereo_splash(HINSTANCE module, bool forced, bool swapped);
// Stereo off: log those times only and leave the artwork alone.
void start_splash_watch(HINSTANCE module);

} // namespace aco
