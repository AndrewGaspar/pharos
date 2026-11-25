#pragma once
#include <cstdint>

namespace aco::odyssey_navigation {

enum class State { unavailable, pending, moving, approaching, finished, cancelled };

// Present posts the picked point; the Discovery Mode update owns the game's
// locomotion request. Sequence numbers keep a late cancel or reply from
// changing a newer walk.
bool start(unsigned seq, const float target[3], uintptr_t player);
State state(unsigned seq);
void cancel(unsigned seq);
void camera(float yaw_degrees, bool can_steer);
void register_lab();

}  // namespace aco::odyssey_navigation
