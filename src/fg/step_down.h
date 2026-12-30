#pragma once
#include <algorithm>
#include <cstdint>

namespace aco {

// When the automatic frame generation multiplier may go down again. A step down that has to be taken back within 6 s was in vain: then the way down is closed
// for 10 s, and twice as long each time, up to 60 s. One that holds for 20 s begins at 10 again. Times in microseconds.
class StepDown {
 public:
  bool open(int64_t now) const { return now >= closed_until; }
  void down(int64_t now) { last = now; }
  void up(int64_t now) {
    if (last && now - last < 6000000) {
      closed_until = now + wait;
      wait = std::min<int64_t>(wait * 2, 60000000);
      last = 0;  // taken back: that this one is long ago says nothing for the next
    }
  }
  // Once a window.
  void window(int64_t now) {
    if (last && now - last > 20000000) wait = 10000000;
  }

 private:
  int64_t last = 0, closed_until = 0, wait = 10000000;
};

}  // namespace aco
