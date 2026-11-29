#pragma once

namespace aco {

// Climbing (docs/TOUCH.md, "Climbing").
//
// On a wall Odyssey's keyboard has Climb Up (Left Shift) and Climb Down (C) (Options > Controls >
// Customize Controls, Navigation), and the phone had neither. While the player is climbing or hanging,
// Aegis adds `climb` to an explore context, and the layout's climb layers put Climb up and Climb down
// beside Interact.
//
// The reading: the player's Human (BhvAssassin +0x30; its +0x8 and +0x2b0 are the player's Entity) keeps
// a locomotion mode at +0x2b8: 1 on the ground, 2 on a wall, 0 in between (a leap between holds, a perch on
// a pole, a mantle, a fall, a seated idle) (live, aegis-touch2 r54-r55). `climb` starts at 2 and lasts
// through 0 until 1 (she is on the ground), or 15 s of 0. Aegis reads it at Present; it calls nothing in
// the game and writes nothing. Every address is checked against ACOdyssey.exe 1.5.6 once (the code that
// sets +0x2b0 and clears +0x2b8, and Human's vtable slot), and the objects' vtables and back pointers at
// every read; on a mismatch there is no `climb`.
void climb_init();        // DllMain, after station_init and before hud_init (its word goes before hud_game)
void climb_on_present();  // Present
bool climbing();          // this Present's reading (held through 0 as above)
// The raw mode at the last Present: 1 on the ground, 2 on a wall, 0 in between, -1 unknown (no
// player, a menu, a load, or the checks failed). The parkour walk (world/walk_to.cpp) uses it.
int climb_mode();

}  // namespace aco
