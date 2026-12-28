#pragma once
#include <algorithm>
#include <cstdint>

namespace aco {

// [fg] drain_queue: when to leave out one generated frame because presents queue up.
//
// At exactly the display's rate the queue of finished presents keeps its length: a pause that leaves one
// more waiting leaves it there for minutes, and every Present then blocks until the display takes the
// oldest one. One present less takes it out again. A display that is a little slower than its reported
// rate fills the queue anew each time: the waits between attempts double, until Presents stayed free for
// a while. Times in microseconds.
struct QueueDrain {
  static constexpr int64_t kBlocked = 500;     // a Present that takes this long is held back
  static constexpr int64_t kSteady = 1000000;  // every present, for this long
  static constexpr int64_t kFirstHold = 2000000, kLongestHold = 480000000;
  static constexpr int64_t kFree = 30000000;   // free this long: start over

  int64_t blocked_since = 0, free_since = 0, until = 0, hold = kFirstHold;

  // After each frame's presents; `shortest`: the shortest of its Present calls. True: leave out the next
  // frame's generated images.
  bool update(int64_t now, int64_t shortest) {
    if (shortest < kBlocked) {
      blocked_since = 0;
      if (!free_since) free_since = now;
      if (now - free_since >= kFree) hold = kFirstHold;
      return false;
    }
    free_since = 0;
    if (!blocked_since) blocked_since = now;
    if (now - blocked_since < kSteady || now < until) return false;
    until = now + hold;
    hold = std::min(hold * 2, kLongestHold);
    blocked_since = 0;
    return true;
  }
};

}  // namespace aco
