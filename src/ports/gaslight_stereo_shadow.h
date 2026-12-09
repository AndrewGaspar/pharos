#pragma once

#include <array>
#include <cmath>

#include "ports/gaslight_stereo_camera.h"

namespace gaslight_stereo {

using ShadowResolve = std::array<Camera::value_type, 83>;

// Compare the transposed inverse projection and view-to-world rows used by the four-cascade
// resolve with the immediately preceding depth pass's native b2.
inline bool reproject_shadow(ShadowResolve& shadow, const Camera& camera, float eye, float convergence,
                             float jitter_x = 0, float jitter_y = 0) {
  if (shadow[34][0] != 4 || !std::isfinite(eye) || !std::isfinite(convergence) || (convergence != 0 && convergence < .1f))
    return false;
  const float projection_x = camera[10][0], projection_y = camera[11][1];
  if (!std::isfinite(jitter_x) || !std::isfinite(jitter_y) || !std::isfinite(projection_x) ||
      !std::isfinite(projection_y) || projection_x <= 0 || projection_y <= 0)
    return false;
  for (unsigned row = 0; row < 4; ++row) {
    for (unsigned col = 0; col < 4; ++col) {
      const auto projection_error = std::abs(shadow[22 + col][row] - camera[23 + row][col]);
      const auto camera_error = std::abs(shadow[26 + col][row] - camera[2 + row][col]);
      if (!(projection_error <= 3e-5f && camera_error <= (col == 3 ? 1e-3f : 3e-5f)))
        return false;
    }
  }

  // The shader uses cb0's native inverse projection to reconstruct the view-space point.
  // The shifted depth camera changes eye-space X by (eye/convergence + jitter_x/Pxx)*Z,
  // and Y by (jitter_y/Pyy)*Z. Translating by eye returns the point to the atlas's centre view.
  // Compose that transform with the existing transposed atlas matrices.
  const float shear_x = (convergence == 0 ? 0 : eye / convergence) + jitter_x / projection_x;
  const float shear_y = jitter_y / projection_y;
  auto adjusted = shadow;
  for (unsigned row : {30u, 35u, 39u, 43u, 47u}) {
    for (unsigned channel = 0; channel < 4; ++channel) {
      const float x = shadow[row][channel];
      auto& z = adjusted[row + 2][channel];
      auto& translation = adjusted[row + 3][channel];
      z += shear_x * x + shear_y * shadow[row + 1][channel];
      translation += eye * x;
      if (!std::isfinite(z) || !std::isfinite(translation)) return false;
    }
  }
  if (eye != 0 || jitter_x != 0 || jitter_y != 0) shadow = adjusted;
  return true;
}

}  // namespace gaslight_stereo
