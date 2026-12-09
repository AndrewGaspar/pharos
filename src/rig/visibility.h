#pragma once
#include <array>
#include <cstring>
#include "rig/pose.h"

namespace aco::rig {

// Each volume uses the engine convention n·point + w <= 0 for the interior.
// Keep the stock frustum as one member of the union, even when no lens sees it.
struct VisibilityVolume {
  float planes[6][4]{};
  bool intersects(Vec lo, Vec hi) const {
    for (const auto& p : planes) {
      float xz = p[0] * (p[0] < 0 ? hi.x : lo.x) + p[2] * (p[2] < 0 ? hi.z : lo.z);
      float minimum = xz + (p[1] * (p[1] < 0 ? hi.y : lo.y) + p[3]);
      if (minimum > 0.f) return false;
    }
    return true;
  }
};

struct VisibilityPlan {
  enum class Hit { Outside, Gameplay, Optical };
  float bounds[6][4]{};
  VisibilityVolume gameplay;
  std::array<VisibilityVolume, 32> optical;
  unsigned count{};

  Hit classify(Vec lo, Vec hi) const {
    if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z) || gameplay.intersects(lo, hi))
      return Hit::Gameplay;
    for (unsigned i = 0; i < count; ++i)
      if (optical[i].intersects(lo, hi)) return Hit::Optical;
    return Hit::Outside;
  }

  bool add(const Pose& lens, float sx, float sy, float near_z, float far_z) {
    if (count >= optical.size() || !lens.q.unit() || !std::isfinite(lens.p.dot(lens.p)) ||
        !(sx > 0 && sy > 0 && near_z > 0 && far_z > near_z && std::isfinite(far_z))) return false;
    Vec right = lens.q.rotate({1,0,0}), down = lens.q.rotate({0,1,0}), front = lens.q.rotate({0,0,1});
    const Vec normals[] = {right * sx - front, right * -sx - front, down * sy - front,
                           down * -sy - front, front * -1.f, front};
    constexpr float margin = .25f;
    for (unsigned i = 0; i < 6; ++i) {
      const Vec n = normals[i];
      const float offset = i == 4 ? near_z : (i == 5 ? -far_z : 0.f);
      const float w = offset - n.dot(lens.p) - margin * std::sqrt(n.dot(n));
      if (!std::isfinite(w)) return false;
      auto& p = optical[count].planes[i];
      p[0] = n.x; p[1] = n.y; p[2] = n.z; p[3] = w;
    }
    // Native coarse traversal accepts one six-plane envelope. Project all eight
    // lens corners onto its original normals. The leaf filter uses the union.
    for (auto& p : bounds) {
      Vec n{p[0], p[1], p[2]};
      float length = std::sqrt(n.dot(n));
      if (!(length > 0 && std::isfinite(length) && std::isfinite(p[3]))) return false;
      float slope = n.dot(front) + std::fabs(n.dot(right)) / sx + std::fabs(n.dot(down)) / sy;
      float maximum = n.dot(lens.p) + (slope >= 0 ? far_z : near_z) * slope;
      if (!std::isfinite(maximum)) return false;
      p[3] = std::min(p[3], -maximum - margin * length);
    }
    ++count;
    return true;
  }
};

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
