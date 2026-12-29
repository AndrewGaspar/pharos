#pragma once

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

#include "ports/gaslight_stereo_camera.h"

namespace anvil11::stereo_camera {

// The backend holds either native camera block in the larger Syndicate carrier.
using Camera = gaslight_stereo::Camera;
constexpr unsigned kUnityCameraBytes = 608;

inline float vertical_zoom(float min_aspect, unsigned width, unsigned height) {
  if (min_aspect <= 0 || !width || !height) return 1.0f;
  const float aspect = float(width) / float(height);
  return aspect < min_aspect * 0.999f ? aspect / min_aspect : 1.0f;
}

// Both games upload a full-size synthetic HUD camera into the current b2 without a rebind.
// The zero origin, fixed basis and exposure were observed on Unity r50/r76 and Syndicate r116.
template <typename Rows>
bool flat_hud_camera(const Rows& camera, unsigned bytes) {
  constexpr Camera::value_type zero{};
  constexpr Camera::value_type exposure{1, 1, 0, 0};
  constexpr std::array<Camera::value_type, 8> basis{{
      {1, 0, 0, 0}, {0, 0, -1, 0}, {0, 1, 0, 0}, {0, 0, 0, 1},
      {1, 0, 0, 0}, {0, 0, 1, 0}, {0, -1, 0, 0}, {0, 0, 0, 1},
  }};
  const auto equal = [&](unsigned row, const Camera::value_type& values) {
    return std::equal(values.begin(), values.end(), std::begin(camera[row]));
  };
  if ((bytes != kUnityCameraBytes && bytes != sizeof(Camera)) ||
      !equal(0, zero) || !equal(22, zero) || !equal(35, exposure)) return false;
  for (unsigned i = 0; i < basis.size(); ++i)
    if (!equal(i + 2, basis[i])) return false;
  return true;
}

// The minimap's camera: orthographic, straight down. Unity uploads it into the current b2 without a rebind too (r76, r106;
// r104 shows our world camera still bound in 3D). In 96 captures of both games no other camera is both. The shadow
// cascades are orthographic but tilted, and stay out of this: they are bound anew.
template <typename Rows>
bool map_camera(const Rows& camera, unsigned bytes) {
  constexpr std::array<std::pair<unsigned, Camera::value_type>, 4> rows{{
      {1, {0, 0, -1, 0}}, {13, {0, 0, 0, 1}}, {22, {0, 0, 0, 0}}, {35, {1, 1, 0, 0}}}};
  if (bytes != kUnityCameraBytes && bytes != sizeof(Camera)) return false;
  for (const auto& [row, values] : rows)
    for (unsigned i = 0; i < 4; ++i)
      if (!(std::abs(camera[row][i] - values[i]) < 1e-4f)) return false;
  return true;
}

// Cameras that no eye moves, and that the game may put in the place of the world's without a rebind.
template <typename Rows>
bool flat_camera(const Rows& camera, unsigned bytes) {
  return flat_hud_camera(camera, bytes) || map_camera(camera, bytes);
}

// For column vectors, P' = S P. The inverse changes to P^-1 S^-1.
template <typename Rows, typename Layout>
void scale_clip(Rows& camera, const Layout& layout, float k) {
  for (int m : {layout.proj, layout.vp, layout.rel_vp})
    for (int j = 0; j < 4; ++j) {
      camera[m][j] *= k;
      camera[m + 1][j] *= k;
    }
  for (int i = layout.inv_first; i <= layout.inv_last; ++i) {
    camera[i][0] /= k;
    camera[i][1] /= k;
  }
}

// Jitter follows Vert+ and the eye shift so a sample moves the requested number of render pixels.
template <typename Rows, typename Layout>
void offset_clip(Rows& camera, const Layout& layout, float x, float y) {
  for (int m : {layout.proj, layout.vp, layout.rel_vp})
    for (int k = 0; k < 4; ++k) {
      camera[m][k] += x * camera[m + 3][k];
      camera[m + 1][k] += y * camera[m + 3][k];
    }
  for (int i = layout.inv_first; i <= layout.inv_last; ++i)
    camera[i][3] -= x * camera[i][0] + y * camera[i][1];
}

// A title must verify its full native b2 binding before copying it into the carrier.
// Unity and Syndicate share the rows the transform reads and writes. Keep their distinct
// trailing constants intact and upload only the native block's byte count.
inline bool reproject(Camera& camera, unsigned native_bytes, unsigned width, unsigned height,
                      float eye_offset, float convergence) {
  if (native_bytes != kUnityCameraBytes && native_bytes != sizeof(Camera)) return false;
  return gaslight_stereo::reproject(camera, width, height, eye_offset, convergence);
}

}  // namespace anvil11::stereo_camera
