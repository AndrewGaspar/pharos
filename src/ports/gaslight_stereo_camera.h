#pragma once

#include <array>
#include <cstdint>

namespace gaslight_stereo {

// The 656-byte Syndicate main-camera block at b2. Other cameras may have the same size.
using Camera = std::array<std::array<float, 4>, 41>;
static_assert(sizeof(Camera) == 656);

constexpr float kProbeHalfSeparation = 0.032f;
constexpr float kProbeConvergence = 4;

// The three single-sample motion variants and the first MSAA variant observed in the native traces.
constexpr bool observed_motion_shader(uint64_t hash) {
  return hash == 0x059d6806949c811cULL || hash == 0x4dea28cc11b4b6a9ULL ||
         hash == 0xa052ac84d5e58a49ULL || hash == 0x217208ec8865c6a7ULL;
}

// In-place updates only after the native transform and inverse checks pass. Positive offset moves
// the eye to the viewer's right. Distances are in the same world units as the camera origin.
bool reproject(Camera& camera, unsigned render_width, unsigned render_height,
               float eye_offset, float convergence);

}  // namespace gaslight_stereo
