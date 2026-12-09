// Supply paired native cb0 shadow-resolve and b2 depth buffers as floats on standard input.
#include "ports/gaslight_stereo_shadow.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>

using gaslight_stereo::Camera;
using gaslight_stereo::ShadowResolve;
using gaslight_stereo::reproject_shadow;

int main() {
  constexpr std::array jitter{std::array{0.f, 0.f}, std::array{0.00057f, -0.00127f},
                              std::array{-0.00032f, 0.00063f}};
  unsigned pairs = 0, witnesses = 0;
  double largest_error = 0;
  ShadowResolve shadow{};
  Camera camera{};
  while (std::cin >> shadow[0][0]) {
    for (unsigned i = 1; i < sizeof(shadow) / sizeof(float); ++i)
      if (!(std::cin >> shadow[i / 4][i % 4])) return 1;
    for (auto& row : camera)
      for (float& value : row)
        if (!(std::cin >> value)) return 1;
    ++pairs;

    auto control = shadow;
    if (!reproject_shadow(control, camera, 0, 4) || control != shadow) return 2;
    auto mismatch = shadow;
    mismatch[29][0] += 0.1f;
    const auto original = mismatch;
    if (reproject_shadow(mismatch, camera, .032f, 4, jitter[1][0], jitter[1][1]) || mismatch != original) return 3;

    for (const auto& [jx, jy] : jitter) {
      for (double eye : {-0.032, 0.0, 0.032}) {
        auto actual = shadow;
        if (!reproject_shadow(actual, camera, float(eye), 4, jx, jy)) return 4;
        for (double x : {-1.8, 0.1, 2.6}) {
          for (double y : {-0.5, 0.7, 1.3}) {
            for (double z : {-1., -4., -50.}) {
              // Project the translated point through the shifted and jittered camera and then
              // reconstruct through the native inverse projection used by shadow resolve.
              const auto& px = camera[10];
              const auto& py = camera[11];
              const double u = (px[0] * (x - eye) + px[2] * z) / -z + px[0] * eye / 4 + jx;
              const double v = (py[1] * y + py[2] * z) / -z + jy;
              const double sx = (u * -z - px[2] * z) / px[0];
              const double sy = (v * -z - py[2] * z) / py[1];
              for (unsigned row : {30u, 35u, 39u, 43u, 47u}) {
                for (unsigned column = 0; column < 4; ++column) {
                  const double expected = x * shadow[row][column] + y * shadow[row + 1][column] +
                                          z * shadow[row + 2][column] + shadow[row + 3][column];
                  const double recovered = sx * actual[row][column] + sy * actual[row + 1][column] +
                                           z * actual[row + 2][column] + actual[row + 3][column];
                  largest_error = std::max(largest_error, std::abs(expected - recovered));
                  ++witnesses;
                }
              }
            }
          }
        }
      }
    }
  }
  std::cout << pairs << " native buffer pairs, " << witnesses << " projected components, maximum error "
            << largest_error << '\n';
  return !pairs || largest_error >= 1e-4;
}
