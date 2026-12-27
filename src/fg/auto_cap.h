#pragma once
#include <algorithm>
#include <cstdint>

namespace aco {

// One window (about a second) of frame generation, as the automatic cap sees it. Times in microseconds.
struct AutoCapWindow {
  int64_t now = 0;
  double fps = 0, interval = 0;  // rendered frames
  double slack = 0;              // slept by the limiter / Reflex per frame
  double lag = 0, lag_gpu = 0;   // game's Present -> DLSS-G done (as configured; on the GPU)
  uint32_t waits = 0;            // times the game waited for the present thread
  double blocked = 0;            // how long one Present call took on the present thread, on average
  float cap = 0;                 // the cap in force (0: none yet)
  float refresh_cap = 0;         // target rate / multiplier
  float lag_target = 0.7f;       // [fg] auto_cap_lag, frames
};

// The headroom cap ([fg] auto_cap): the rendered rate at which DLSS-G is done well within a frame.
struct HeadroomCap {
  float head = 0;
  float knee = 0;  // the cap that last proved too high; quick rises stay below it for a while
  int64_t knee_until = 0;
  float top = 0;  // the highest cap held without trouble since the last knee
  int hitches = 0;
  bool lowered = false;  // the last window cut the cap: the next one still works off the backlog
  bool rising = false;   // the last window raised it quickly: there is room at this multiplier
  int stalls = 0;  // windows in a row in which the game waited though the GPU was done early
  float display_bound = 0;  // the refresh cap at which the display itself held the Presents back
  int64_t display_until = 0, display_hold = 30000000;  // tried again then; each time it holds twice as long

  // Presents at exactly the refresh rate can block on the display and make the game wait: stay 2.5 % below then.
  float limit(float refresh_cap) const { return refresh_cap * (display_bound == refresh_cap ? 0.975f : 1.0f); }

  // A window far below the cap: loading, or a hidden window whose Presents the compositor holds back.
  static bool hitch(const AutoCapWindow& w) { return w.cap > 0 && w.fps < 0.6 * w.cap; }

  void update(const AutoCapWindow& w) {
    const double ratio = w.interval > 0 ? w.lag / w.interval : 0;
    const bool overloaded = ratio > w.lag_target || w.waits > w.fps * 0.02;
    hitches = hitch(w) ? hitches + 1 : 0;
    const bool was_lowered = lowered, was_rising = rising;
    lowered = rising = false;
    // Without a GPU time (FSR) a late generated frame counts as the GPU's.
    const bool gpu = w.lag_gpu > 0 ? w.lag_gpu > (w.lag_target - 0.15) * w.interval : ratio > w.lag_target;
    const bool stalled = overloaded && !gpu && !hitches;
    stalls = stalled ? stalls + 1 : 0;
    if (display_bound && w.now >= display_until) display_bound = 0;
    if (head <= 0) {
      head = static_cast<float>((w.cap > 0 ? std::min<double>(w.cap, w.fps) : w.fps) * 0.9);
      lowered = true;
    } else if (hitches && hitches <= 2) {
      // A short hitch says nothing about the steady state: keep the cap.
    } else if (stalled && stalls < 3) {
      // The GPU is done early: one long frame of the game's puts the present thread behind like this.
    } else if (stalled && display_bound != w.refresh_cap && w.fps >= 0.97 * w.cap && w.cap >= 0.97f * w.refresh_cap &&
               w.blocked > 500) {
      // It goes on at the full rate, and Present blocks: the display holds the Presents back.
      display_bound = w.refresh_cap;
      display_until = w.now + display_hold;
      display_hold = std::min<int64_t>(display_hold * 2, 480000000);
      head = limit(w.refresh_cap);
      stalls = 0;
    } else if (overloaded) {
      // Too high, unless the cap is already well on its way down with an idle GPU: that is a slump.
      stalls = 0;
      if (!hitches && was_rising) {  // the quick rise went too far
        knee = top = static_cast<float>(std::min<double>(head, w.fps));
        knee_until = w.now + 30000000;
      } else if (!hitches && !was_lowered && w.fps >= 0.85 * w.cap && (gpu || head >= 0.9f * top)) {
        knee = top = head;
        knee_until = w.now + 30000000;
      }
      lowered = true;
      head = static_cast<float>(std::min<double>(w.cap > 0 ? w.cap : head, w.fps) * 0.96);
    } else if (head <= limit(w.refresh_cap) * 1.001f && w.waits == 0) {  // only while the headroom cap binds
      const double room = w.lag_target - 0.15;
      if (ratio < w.lag_target - 0.35) head *= 1.04f;
      else if (ratio < room) head *= 1.01f;
      // The limiter sleeps and DLSS-G is early: go towards the rate at which the frame's own work and that
      // lag would just fit. Needed after a hidden window or loading, which pull the cap far down.
      if (w.slack > 0.1 * w.interval && ratio < room && room > 0) {
        double fits = 1e6 / std::max({(w.interval - w.slack) / 0.9, w.lag / room, 1000.0});
        if (w.now < knee_until) fits = std::min<double>(fits, knee * 0.96);
        const float next = static_cast<float>(std::min<double>(fits, w.fps * 1.35));
        rising = next > head * 1.02f;
        head = std::max(head, next);
      }
      top = std::max(top, std::min(head, w.refresh_cap));
    }
  }
};

}  // namespace aco
