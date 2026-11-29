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

// The move stick pushed hard (world/stick_run.h): Left Shift held on its own, beside whatever the
// walk holds. Refused (false, nothing held) while a walk owns the queue (begin() to stop()), when
// the queue or the window is unavailable, or when the game isn't focused. Dropped by begin(), a
// focus loss and a lost queue, as the walk's keys are. Never pressed while the player physically
// holds Left Shift, and never released for them: only the press the queue made is released.
bool set_run(bool on);
void run_tick();       // Present: hands a Shift the player presses to the player, re-presses after
unsigned run_state();  // bit 0 wanted, bit 1 the queue holds Shift, bit 2 Shift physically down

// Dispatch transitions on the same window thread as Odyssey's real keyboard producer.
void attach(HWND window);
}  // namespace aco::odyssey_key_queue
