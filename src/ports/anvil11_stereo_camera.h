#pragma once

#include "ports/gaslight_stereo_camera.h"

namespace anvil11::stereo_camera {

// The backend holds either native camera block in the larger Syndicate carrier.
using Camera = gaslight_stereo::Camera;

// A title must verify its full native b2 binding before copying it into the carrier.
// Unity and Syndicate share the rows the transform reads and writes. Keep their distinct
// trailing constants intact and upload only the native block's byte count.
inline bool reproject(Camera& camera, unsigned native_bytes, unsigned width, unsigned height,
                      float eye_offset, float convergence) {
  constexpr unsigned kUnityBytes = 608;
  if (native_bytes != kUnityBytes && native_bytes != sizeof(Camera)) return false;
  return gaslight_stereo::reproject(camera, width, height, eye_offset, convergence);
}

}  // namespace anvil11::stereo_camera
