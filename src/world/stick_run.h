#pragma once

namespace aco {

// Push the stick hard to run and climb ([touch] stick_run, on; docs/TOUCH.md, "Push the stick hard
// to run and climb").
//
// The explore layers' move stick is a chord (layout revision 30): its W/A/S/D drive her as before,
// and `dt.move` tells Aegis how far it is pushed (TOUCH-SDK §5: a Press as the thumb lands, a Value
// on each move with value = the deflection 0..1 and x, y the stick as 0..1, 0.5 the centre, and a
// Release as it lifts). From 0.9 Aegis holds Left Shift through the walk's keyboard queue
// (world/odyssey_key_queue.h): Odyssey's Climb Up, which free-runs on the ground and starts a climb
// at a wall's foot with W. Below 0.8 it lets go, and also on a Release, when Values have stopped for
// 300 ms and none of W/A/S/D is held (a thumb pinned at the rim sends no Values, but its keys stay
// down), when the context is no longer explore (or is a station's view), on focus loss, and when a
// tap's walk starts. A Value without a point (a phone from before 2026-11-29) never presses it. The queue
// never presses or releases a Shift the player is holding (the climb layer's Climb up).
void stick_run_init();        // DllMain, after walk_init
void stick_run_on_present();  // Present, after walk_on_present

}  // namespace aco
