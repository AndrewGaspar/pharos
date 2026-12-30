#pragma once

#include <chrono>

#include "fg/step_down.h"

namespace bifrost {
// Display multiplier for Valhalla's frame generation (count=auto) and the real-frame cap that keeps
// presents at the target rate. Fed once per generated real frame on the game thread. The game's own
// work per frame is its Present-to-Present interval minus the time Bifrost's limiter held it; any
// presentation pacing happens on the present thread and never enters this measure.
class FrameRate {
 public:
  using Clock = std::chrono::steady_clock;
  using Duration = Clock::duration;
  void configure(unsigned low, unsigned high);
  // A frame without generation (toggle, menus, loading): the next window starts fresh.
  void cancel();
  unsigned count() const { return multiplier; }
  unsigned capacity() const { return maximum; }
  // own_wait: how long Bifrost held the game thread (limiter, inline pacing) since the previous call.
  void frame(double target_hz, Duration own_wait);
  // Real frames per second at which presents reach target_hz (0: no target).
  double cap(double target_hz) const { return target_hz > 0 ? target_hz / multiplier : 0; }

 private:
  unsigned minimum = 2, maximum = 2, multiplier = 2;
  unsigned frames{}, up{}, down{};
  Duration waited{};
  Clock::time_point start{}, previous{};
  aco::StepDown way_down;
};
}  // namespace bifrost
