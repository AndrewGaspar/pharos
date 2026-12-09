// Offline check of captured Gaslight b2 blocks supplied as packed little-endian float32 on stdin.
// The pipe in docs/GASLIGHT.md selects those blocks by the tracked draw's shader and binding.
#include "ports/gaslight_stereo_camera.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

using gaslight_stereo::Camera;
using gaslight_stereo::reproject;

namespace {
using gaslight_stereo::kProbeHalfSeparation;
using gaslight_stereo::kProbeConvergence;
using Vec4 = std::array<double, 4>;

Vec4 apply(const Camera& camera, unsigned row, const Vec4& p) {
  Vec4 result{};
  for (unsigned i = 0; i < 4; ++i)
    for (unsigned j = 0; j < 4; ++j)
      result[i] += double(camera[i + row][j]) * p[j];
  return result;
}

unsigned dimension(float reciprocal) {
  if (!std::isfinite(reciprocal) || reciprocal < 1.f / 32768 || reciprocal > 1) return 0;
  return static_cast<unsigned>(std::lround(1.0 / reciprocal));
}

bool check(const Camera& original, unsigned width, unsigned height, double& worst, double& extra_roundtrip) {
  auto left = original, right = original, control = original;
  if (!reproject(control, width, height, 0, kProbeConvergence) || std::memcmp(&control, &original, sizeof control) ||
      !reproject(left, width, height, -kProbeHalfSeparation, kProbeConvergence) ||
      !reproject(right, width, height, kProbeHalfSeparation, kProbeConvergence))
    return false;

  auto parallel = original;
  if (!reproject(parallel, width, height, kProbeHalfSeparation, 0) ||
      std::memcmp(&parallel[10], &original[10], 4 * sizeof(original[10])) != 0)
    return false;

  // Independently project a point placed at signed depth by the original camera. Converging
  // cameras should meet at the designated plane, and disparity must flip across that plane.
  for (double depth : {1., double(kProbeConvergence), 20.}) {
    const Vec4 world = apply(original, 2, {0.1, -0.15, -depth, 1});
    const Vec4 mono_clip = apply(original, 14, world);
    const Vec4 mono_inverse = apply(original, 27, mono_clip);
    const double expected = original[10][0] * kProbeHalfSeparation * (1.0 / kProbeConvergence - 1.0 / depth);
    for (const Camera* camera : {&left, &right}) {
      const Vec4 clip = apply(*camera, 14, world);
      const double actual = clip[0] / clip[3] - mono_clip[0] / mono_clip[3];
      const double wanted = camera == &right ? expected : -expected;
      worst = std::max(worst, std::abs(actual - wanted) * (0.5 * width));
      if (!std::isfinite(actual) || std::abs(clip[1] - mono_clip[1]) > 1e-5 ||
          std::abs(clip[2] - mono_clip[2]) > 1e-5 || std::abs(clip[3] - mono_clip[3]) > 1e-5)
        return false;

      const Vec4 inverse = apply(*camera, 27, clip);
      for (unsigned i = 0; i < 3; ++i) {
        const double error = std::abs(inverse[i] / inverse[3] - mono_inverse[i] / mono_inverse[3]);
        if (!std::isfinite(error)) return false;
        extra_roundtrip = std::max(extra_roundtrip, error);
      }
    }
  }
  for (unsigned i = 0; i < 3; ++i) {
    auto bad = original;
    if (i == 0) bad[13][2] = 1;  // wrong projection convention
    if (i == 1) bad[23][0] = std::numeric_limits<float>::quiet_NaN();
    if (i == 2) bad[22][0] += 0.25f;  // incompatible position
    const auto before = bad;
    if (reproject(bad, width, height, kProbeHalfSeparation, kProbeConvergence) ||
        std::memcmp(&bad, &before, sizeof bad) != 0)
      return false;
  }
  return true;
}
}  // namespace

int main() {
  Camera camera;
  unsigned passed = 0, failed = 0;
  double worst = 0, extra_roundtrip = 0;
  for (;;) {
    const size_t got = std::fread(&camera, 1, sizeof camera, stdin);
    if (!got && std::feof(stdin)) break;
    if (got != sizeof camera) {
      std::fputs("Incomplete camera block\n", stderr);
      return 1;
    }
    if (check(camera, dimension(camera[32][0]), dimension(camera[32][1]), worst, extra_roundtrip)) ++passed;
    else ++failed;
  }
  std::printf("%u passed, %u failed, maximum projection error %.6f px, round-trip change %.6f world units\n",
              passed, failed, worst, extra_roundtrip);
  return !passed || failed || worst > 0.25 || extra_roundtrip > 0.001;
}
