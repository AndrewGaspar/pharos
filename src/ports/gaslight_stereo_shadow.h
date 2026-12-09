#pragma once

#include <array>
#include <cmath>

#include "ports/gaslight_stereo_camera.h"

namespace gaslight_stereo {

using ShadowResolve = std::array<Camera::value_type, 83>;

// Compare the transposed inverse projection and view-to-world rows used by the four-cascade
// resolve with the immediately preceding depth pass's native b2.
inline bool reproject_shadow(ShadowResolve& shadow, const Camera& camera, float eye, float convergence) {
  if (shadow[34][0] != 4 || !std::isfinite(eye) || !std::isfinite(convergence) || (convergence != 0 && convergence < .1f))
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
  // Its eye-space X is then X_native + (eye/convergence)*Z. Translating by eye returns the
  // coordinate to the native centre view, which is what the existing atlas expects.
  // The case of Z=0, and the horizontal shift at Z=-convergence, follow from the same
  // coordinate transform. Keep the existing transposed atlas transform; compose the Z
  // and translation columns with this eye transform.
  const float shear = convergence == 0 ? 0 : eye / convergence;
  auto adjusted = shadow;
  for (unsigned row : {30u, 35u, 39u, 43u, 47u}) {
    for (unsigned channel = 0; channel < 4; ++channel) {
      const float x = shadow[row][channel];
      auto& z = adjusted[row + 2][channel];
      auto& translation = adjusted[row + 3][channel];
      z += shear * x;
      translation += eye * x;
      if (!std::isfinite(z) || !std::isfinite(translation)) return false;
    }
  }
  if (eye != 0) shadow = adjusted;
  return true;
}

}  // namespace gaslight_stereo
