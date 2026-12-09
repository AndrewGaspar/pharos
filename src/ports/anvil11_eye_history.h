#pragma once

#include <cstdint>
#include <limits>

namespace anvil11::sr {

inline constexpr uint64_t kNoFrame = std::numeric_limits<uint64_t>::max();

// The shared scratch can contain only the last composited eye in the current simulation frame.
struct EyeStamp {
  uint64_t frame = kNoFrame;
  unsigned eye = 0;

  bool matches(uint64_t serial, unsigned view) const {
    return frame != kNoFrame && frame == serial && eye == view;
  }
};

// One per temporal feature. Timestamps and cameras belong to successful evaluations only.
template <typename Camera>
struct EyeHistory {
  Camera previous{};
  uint64_t evaluated = kNoFrame;
  uint64_t attempted = kNoFrame;
  int64_t evaluation_time = 0;

  bool consecutive(uint64_t frame) const {
    return evaluated != kNoFrame && evaluated + 1 == frame;
  }

  bool recent(uint64_t frame) const {
    return evaluated != kNoFrame && frame >= evaluated && frame - evaluated < 8;
  }

  void accept(uint64_t frame, int64_t time, const Camera& camera) {
    previous = camera;
    evaluated = frame;
    evaluation_time = time;
  }

  void reset() {
    evaluated = attempted = kNoFrame;
    evaluation_time = 0;
  }
};

}  // namespace anvil11::sr
