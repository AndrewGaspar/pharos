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
  unsigned links = 0;  // parkour: steep segments (climbs, vaults, drops) kept in the route
};

// A route segment's kind. The pedestrian navmesh's routes include links a walk cannot take
// (r53: 1.65 m up over 0.73 m at the parapet): rise or fall beyond 0.5 m and steeper than 45°.
enum class Link { walk, up, down };
Link link(Point from, Point to);

// Odyssey 1.5.6, simulation thread only. Copies the native navmesh route in travel order.
// The caller owns the corners. Every unsuccessful call clears them.
// `parkour` keeps the native route's steep links unless a walking detour is no longer than
// 1.2 times the direct route plus 1 m; off, a route with a steep link needs a walking detour.
Status plan(Point start, Point target, std::vector<Point>& corners, PlanInfo* info = nullptr,
            bool parkour = false);

}  // namespace aco::odyssey_path
