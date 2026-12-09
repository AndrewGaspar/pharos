#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

namespace aco {

// Bounds in the rendered eye image. All zero lets callers use the entire image.
struct FgSceneRegion {
  uint32_t x = 0, y = 0, width = 0, height = 0;
  bool operator==(const FgSceneRegion&) const = default;

  bool fits(uint32_t w, uint32_t h) const {
    return width && height && x < w && y < h && width <= w - x && height <= h - y;
  }

  FgSceneRegion resolved(uint32_t w, uint32_t h) const {
    return *this == FgSceneRegion{} ? FgSceneRegion{0, 0, w, h} : *this;
  }
};

// D3D rasterises a viewport at pixel centres, with the right and bottom edges excluded.
inline std::optional<FgSceneRegion> raster_scene_region(double x, double y, double width, double height,
                                                       uint32_t full_width, uint32_t full_height) {
  const double left = std::ceil(x - 0.5), top = std::ceil(y - 0.5);
  const double right = std::ceil(x + width - 0.5), bottom = std::ceil(y + height - 0.5);
  if (!(left >= 0 && top >= 0 && right > left && bottom > top && right <= full_width && bottom <= full_height))
    return {};
  return FgSceneRegion{uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
}

inline std::optional<FgSceneRegion> matched_fg_scene_region(FgSceneRegion left, FgSceneRegion right,
                                                           uint32_t full_width, uint32_t full_height) {
  if (left != right) return {};
  const auto region = left.resolved(full_width, full_height);
  if (!region.fits(full_width, full_height)) return {};
  return region;
}

}  // namespace aco
