#pragma once

#include <windows.h>

namespace aco::odyssey_key_queue {
// The game update supplies camera-relative direction along a native navmesh path.
void begin();
bool interrupted();
bool set(float right, float forward);
void stop();

// Dispatch transitions on the same window thread as Odyssey's real keyboard producer.
void attach(HWND window);
}  // namespace aco::odyssey_key_queue
