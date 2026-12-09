#pragma once

#include <cstdint>

namespace anvil11 {

struct MovieViewport {
  float x, y, width, height;
};

// Fit an authored movie inside a display without scaling its two axes differently.
constexpr MovieViewport fit_movie(unsigned width, unsigned height, unsigned source_width, unsigned source_height) {
  if (!width || !height || !source_width || !source_height) return {};
  const auto relative_width = uint64_t(width) * source_height;
  const auto relative_height = uint64_t(height) * source_width;
  if (relative_width > relative_height) {
    const double fit = double(relative_height) / source_height;
    return {float((width - fit) / 2), 0, float(fit), float(height)};
  }
  const double fit = double(relative_width) / source_width;
  return {0, float((height - fit) / 2), float(width), float(fit)};
}

}  // namespace anvil11
