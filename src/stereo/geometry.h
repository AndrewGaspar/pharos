#pragma once
#include <atomic>
#include <bit>
#include <cstdint>
#include <mutex>

#include "core/config.h"

namespace aco {
// Each eye's offset from the camera (game metres) and the distance of zero disparity (0 = parallel).
struct StereoGeometry {
  float separation, convergence;
};
inline std::atomic<uint64_t> g_head_geometry{0};  // the head window's, while it runs (head/camera.cpp)

// One frame's head window: where the scene was drawn from, and the way back to the game's own view.
// The game lays out its icons and aims from its own camera; the marker shader needs both.
struct HeadView {
  float pos[3];           // the drawn camera, world metres
  float right, up, back;  // its offset from the game's camera, along the camera's axes
  float w, h;             // the drawn frustum's size in units of the game's
};
// When the game last drew something that only shows while the player aims a bow, GetTickCount64's milliseconds
// (stereo/markers.cpp, stereo/camera.cpp). The head window can hold still meanwhile (head/camera.cpp).
inline std::atomic<uint64_t> g_aim_seen{0};

struct HeadViews {
  std::mutex mutex;
  HeadView view[4]{};  // passes are recorded while the engine already builds the next camera
  unsigned next = 0, count = 0;
};
inline HeadViews g_head_views;

inline void stereo_note_head_view(const HeadView& v) {
  std::lock_guard lock(g_head_views.mutex);
  g_head_views.view[g_head_views.next++ % 4] = v;
  if (g_head_views.count < 4) ++g_head_views.count;
}
// The head window of a pass drawn from `pos`; false when the game's own camera drew it.
inline bool stereo_head_view(const float pos[3], HeadView* out) {
  std::lock_guard lock(g_head_views.mutex);
  float best = 0.005f * 0.005f;
  bool found = false;
  for (unsigned i = 1; i <= g_head_views.count; ++i) {  // newest first
    const HeadView& v = g_head_views.view[(g_head_views.next - i) % 4];
    float d = 0;
    for (int a = 0; a < 3; ++a) d += (v.pos[a] - pos[a]) * (v.pos[a] - pos[a]);
    if (d < best) best = d, *out = v, found = true;
  }
  return found;
}
// The last one the engine built, for passes that don't know their camera's place.
inline bool stereo_newest_head_view(HeadView* out) {
  std::lock_guard lock(g_head_views.mutex);
  if (!g_head_views.count) return false;
  *out = g_head_views.view[(g_head_views.next - 1) % 4];
  return true;
}

inline void stereo_set_head_geometry(const StereoGeometry* g) {
  g_head_geometry.store(g ? uint64_t(std::bit_cast<uint32_t>(g->convergence)) << 32 |
                                std::bit_cast<uint32_t>(g->separation) : 0, std::memory_order_release);
  if (!g) {
    std::lock_guard lock(g_head_views.mutex);
    g_head_views.count = 0;
  }
}
inline StereoGeometry stereo_geometry() {
  if (const uint64_t v = g_head_geometry.load(std::memory_order_acquire))
    return {std::bit_cast<float>(uint32_t(v)), std::bit_cast<float>(uint32_t(v >> 32))};
  const Config& c = config();
  return {c.stereo_separation * 0.001f, c.stereo_convergence};
}
}  // namespace aco
