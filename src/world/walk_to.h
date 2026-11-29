#pragma once

struct IDXGISwapChain;

namespace aco {

// Touch walk-to for Odyssey's Discovery Tour (Quiver design/TOUCH-SDK.md 9.3; [touch] walk_to).
// The phone's `{"action":"dt.walk_to","at":"point"}` (also `dt.walk_here`) gives a point of the
// video; the engine depth under it and the frame's camera give the ground there; the character is
// follows the engine's pedestrian route when available, else walks straight at it through the
// game's keyboard queue (the XInput stick only while the game polls it). A gold marker stays on
// the picked point.
// Lab verbs: `walk_to <x> <y>` (fractions of the frame), `walk_cancel`, `walk`, `where`, `mem`.
void walk_init();                          // DllMain (after lab_init / quiver_init); also `dt.torch` (holds T 1 s), `dt.meditate` (M 1 s)
void walk_on_present(IDXGISwapChain* sc);  // Present, before the upscaler's frame advances
bool walk_input_interrupts_navigation();   // checked by the game update before issuing movement
bool walk_active();                        // a tap's walk is under way (world/stick_run.h lets go of Shift)
// The phone's `dt.torch` and `dt.meditate` from elsewhere (Aegis's HUD tray, world/hud.h): as a Press of
// that action.
void walk_tool(const char* action);

}  // namespace aco
