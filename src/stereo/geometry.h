#pragma once
#include <atomic>
#include <bit>
#include <cstdint>

#include "core/config.h"

namespace aco {
// Each eye's offset from the camera (game metres) and the distance of zero disparity (0 = parallel).
struct StereoGeometry {
  float separation, convergence;
};
inline std::atomic<uint64_t> g_head_geometry{0};  // the head window's, while it runs (head/camera.cpp)

inline void stereo_set_head_geometry(const StereoGeometry* g) {
  g_head_geometry.store(g ? uint64_t(std::bit_cast<uint32_t>(g->convergence)) << 32 |
                                std::bit_cast<uint32_t>(g->separation) : 0, std::memory_order_release);
}
inline StereoGeometry stereo_geometry() {
  if (const uint64_t v = g_head_geometry.load(std::memory_order_acquire))
    return {std::bit_cast<float>(uint32_t(v)), std::bit_cast<float>(uint32_t(v >> 32))};
  const Config& c = config();
  return {c.stereo_separation * 0.001f, c.stereo_convergence};
}
}  // namespace aco
