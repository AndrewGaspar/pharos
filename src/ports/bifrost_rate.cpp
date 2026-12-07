#include "ports/bifrost_rate.h"
#include <algorithm>
#include "core/log.h"

namespace bifrost {
void FrameRate::configure(unsigned low, unsigned high) {
  minimum = low;
  maximum = high;
  multiplier = std::clamp(multiplier, low, high);
  cancel();
}
void FrameRate::cancel() {
  start = previous = {};
  frames = up = down = 0;
  waited = {};
}
// Pharos's count=auto rule (docs/FRAME_GENERATION.md, "Multi Frame Generation"), with the frame's own
// work instead of a headroom cap: one step up when the game cannot hold target / multiplier (more than
// 10 % short, two 1 s windows); one step down when its work leaves 15 % headroom for target /
// (multiplier - 1) (three windows). A step down undone within 6 s blocks further steps down for 10 s,
// doubling up to 60 s.
void FrameRate::frame(double target_hz, Duration own_wait) {
  const auto now = Clock::now();
  if (previous == Clock::time_point{} || now - previous > std::chrono::milliseconds(250)) {
    cancel();
    start = previous = now;
    return;
  }
  previous = now;
  ++frames;
  waited += own_wait;
  const auto elapsed = now - start;
  if (elapsed < std::chrono::seconds(1)) return;
  const double seconds = std::chrono::duration<double>(elapsed).count();
  const double work = std::chrono::duration<double>(elapsed - std::min(waited, elapsed)).count() / frames;
  const double possible = work > 0 ? 1 / work : 0;
  const auto old = multiplier;
  if (minimum < maximum && target_hz > 0 && possible > 0) {
    const double rate = target_hz / multiplier;
    up = multiplier < maximum && possible < .9 * rate ? up + 1 : 0;
    down = multiplier > minimum && now >= hold_down && .85 * possible >= target_hz / (multiplier - 1) ? down + 1 : 0;
    if (up >= 2) {
      ++multiplier;
      if (now - last_drop < std::chrono::seconds(6)) {
        hold_down = now + std::chrono::seconds(backoff);
        backoff = std::min(60u, backoff * 2);
      }
    } else if (down >= 3) {
      --multiplier;
      last_drop = now;
    }
    if (now - last_drop > std::chrono::seconds(20)) backoff = 10;
  }
  if (old != multiplier) {
    up = down = 0;
    ACO_LOG("Bifrost: automatic FG %ux -> %ux, real %.1f fps, game %.1f ms per frame (%.1f fps possible), target %.1f Hz",
            old, multiplier, frames / seconds, 1000 * work, possible, target_hz);
  }
  frames = 0;
  waited = {};
  start = now;
}
}  // namespace bifrost
