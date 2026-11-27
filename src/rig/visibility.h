#pragma once
#include <array>
#include "rig/pose.h"

namespace aco::rig {

// Conservative enclosure of the gameplay view and nearby portions of the optical views.
// The native quadtree accepts the negative half-space of each of its six planes.
struct VisibilityCorners {
  std::array<Vec, 32 * 5> points{};
  unsigned count = 0;
  float axial_metres = 24.f;

  void add(const Pose& lens, float sx, float sy) {
    if (count + 5 > points.size()) return;
    const float x = 1.f / sx, y = 1.f / sy;
    const float corner_limit = axial_metres * (8.f / 3.f);
    const float z = std::min(axial_metres, corner_limit / std::hypot(1.f, x, y));
    points[count++] = lens.p;
    for (float v : {-y, y})
      for (float u : {-x, x})
        points[count++] = lens.p + lens.q.rotate({u * z, v * z, z});
  }

  bool expand(float planes[6][4]) const {
    if (!count) return false;
    float offsets[6];
    bool changed = false;
    for (unsigned i = 0; i < 6; ++i) {
      Vec n{planes[i][0], planes[i][1], planes[i][2]};
      float norm = std::sqrt(n.dot(n)), w = planes[i][3];
      if (!(norm > 0.0001f && norm < 100.f) || !std::isfinite(w)) return false;
      float maximum = -INFINITY;
      for (unsigned j = 0; j < count; ++j) {
        float distance = n.dot(points[j]);
        if (!std::isfinite(distance)) return false;
        maximum = std::max(maximum, distance);
      }
      offsets[i] = std::min(w, -maximum - .25f * norm);
      // An optical pose far from the native scene may belong to a previous location.
      if (w - offsets[i] > (32.f + axial_metres * (8.f / 3.f)) * norm) return false;
      changed |= offsets[i] < w;
    }
    if (changed)
      for (unsigned i = 0; i < 6; ++i) planes[i][3] = offsets[i];
    return changed;
  }
};
}  // namespace aco::rig
