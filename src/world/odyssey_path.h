#pragma once

#include <vector>

namespace aco::odyssey_path {

struct Point { float x, y, z; };
enum class Status { unavailable, no_route, ready };
struct PlanInfo {
  unsigned queries = 0;
  double milliseconds = 0;
  bool detour = false;
  Point via{};
};

// Odyssey 1.5.6, simulation thread only. Copies the native navmesh route in travel order.
// The caller owns the corners. Every unsuccessful call clears them.
Status plan(Point start, Point target, std::vector<Point>& corners, PlanInfo* info = nullptr);

}  // namespace aco::odyssey_path
