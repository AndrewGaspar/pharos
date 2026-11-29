#pragma once

#include <windows.h>

namespace aco::odyssey_key_queue {
// The game update supplies camera-relative direction along a native navmesh path.
void begin();
bool interrupted();
// False when the game's keyboard queue or window is unavailable (nothing is pressed then).
// `jump` also holds Space (Odyssey's jump / climb on foot). `modifiers` holds the parkour keys
// below (Odyssey's default keyboard: Shift climbs up / free-runs, C climbs down; to be confirmed
// in Options > Controls, docs/PORTS.md "Parkour for tap to walk").
constexpr unsigned kParkourUp = 1, kParkourDown = 2;
bool set(float right, float forward, bool jump = false, unsigned modifiers = 0);
void stop();

// Dispatch transitions on the same window thread as Odyssey's real keyboard producer.
void attach(HWND window);
}  // namespace aco::odyssey_key_queue
