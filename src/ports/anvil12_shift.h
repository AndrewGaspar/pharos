#pragma once

// Moves the game's view sideways by a set distance: one picture, no second eye (docs/ANVIL12_VIEW.md). Built only
// into the anvil12-view target; the probe stays passive.
namespace anvil12::shift {
void attach();  // [shift] enabled=1, else nothing is followed
}
