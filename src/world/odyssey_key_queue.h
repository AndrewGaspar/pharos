#pragma once

#include <windows.h>

namespace aco::odyssey_key_queue {
// The game update supplies camera-relative direction along a native navmesh path.
void begin();
bool interrupted();
// False when the game's keyboard queue or window is unavailable (nothing is pressed then).
// `jump` also holds Space (Odyssey's jump / climb on foot).
bool set(float right, float forward, bool jump = false);
void stop();

// Dispatch transitions on the same window thread as Odyssey's real keyboard producer.
void attach(HWND window);
}  // namespace aco::odyssey_key_queue
