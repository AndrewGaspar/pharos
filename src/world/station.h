#pragma once

namespace aco {

// A world station's view (docs/TOUCH.md, "World stations: the station view").
//
// The Discovery Tour's places outside a tour (a purple beam and "E Interact": Perikles's Residence,
// the Greek house's "Gods of the Household"; their Learn More reads "station 0 of 0") don't play a
// narration. E there turns the camera to the place's subject and holds it, with an info card whose
// legends are E LEARN MORE, (mouse) HIDE, (mouse) LOOK and Q CLOSE. Until Q, the player can't move,
// and the map and the tour menu don't open; Esc and E still work. Closing Learn More (Q) returns to
// that view, not to the world. A phone had no Q in explore, so this read as a lock (the person's
// phone, 2026-11-26, twice).
//
// The game keeps the view in DiscoveryModeManager +0x239 (set by its world-station begin handler,
// cleared by its end handler; static, and live in aegis-touch2 r29). Aegis reads it to:
//  - add `station` to an explore context (layout revision 24's station layer: Close = Q);
//  - close the view with the game's own Q when the phone's tap or move stick asks to walk
//    (walk_to.cpp; [touch] walk_to).
// Every address is checked against ACOdyssey.exe 1.5.6; on a mismatch nothing is read or pressed.
void station_init();        // DllMain, after the other context filters (it refines explore)
void station_on_present();  // Present, before walk_on_present
bool station_view();        // the game is in a world station's view (this Present's reading)
// Press the game's Close (Q) once for the view, if it is up and the context is explore. False if
// not (no view, or a Q for it was sent less than 1.5 s ago).
bool station_close(const char* why);

}  // namespace aco
