#pragma once
#include "rig/pose.h"

namespace aco::rig {
// DeferredLightingTileClassification stores four inner/outer shadow cascades
// and 21 inner/outer local cubemaps, with six gameplay-view-space planes each.
inline constexpr unsigned lighting_plane_count = (4 + 4 + 21 + 21) * 6;
inline constexpr unsigned lighting_ray_register = lighting_plane_count + 1;  // after tileCountAndSize
inline constexpr unsigned indoor_plane_count = 256;
enum class LightingField { DeferredTiles, IndoorPlanes, TileRays, NormalToWorld };

inline unsigned lighting_registers(LightingField field) {
  switch (field) {
    case LightingField::DeferredTiles: return lighting_ray_register + 1;
    case LightingField::IndoorPlanes: return indoor_plane_count;
    case LightingField::TileRays: return 1;
    case LightingField::NormalToWorld: return 3;
  }
  return 0;
}
struct LightingCamera {
  Vec axis[3];  // world-space right, up, back
  Vec position;
  float sx, sy;
};

inline void project_lighting_tiles(void* data, const LightingCamera& game, const Pose& pose, float sx, float sy,
                                   LightingField field = LightingField::DeferredTiles) {
  auto c = static_cast<float (*)[4]>(data);
  // Both classifiers construct view-space tile corners as depth times
  // (offset.xy + (id.xy + 0.5) * step.zw). Keep the game's tile grid.
  if (field == LightingField::TileRays || field == LightingField::DeferredTiles) {
    auto& ray = c[field == LightingField::TileRays ? 0 : lighting_ray_register];
    ray[0] *= game.sx / sx;
    ray[1] *= game.sy / sy;
    ray[2] *= game.sx / sx;
    ray[3] *= game.sy / sy;
    if (field == LightingField::TileRays) return;
  }
  const Vec axis[] = {pose.q.rotate({1, 0, 0}), pose.q.rotate({0, -1, 0}), pose.q.rotate({0, 0, -1})};
  if (field == LightingField::NormalToWorld) {
    // GIIntersectVolumes.ps writes the world-space bent normal as the linear
    // combination nx*row0.xyz + ny*row1.xyz + nz*row2.xyz.
    for (int i = 0; i < 3; ++i) {
      c[i][0] = axis[i].x;
      c[i][1] = axis[i].y;
      c[i][2] = axis[i].z;
    }
    return;
  }
  auto game_vector = [&](Vec v) { return Vec{game.axis[0].dot(v), game.axis[1].dot(v), game.axis[2].dot(v)}; };
  const Vec basis[] = {game_vector(axis[0]), game_vector(axis[1]), game_vector(axis[2])};
  const Vec origin = game_vector(pose.p - game.position);
  // A plane is a row vector. Compose it with the map from this optical
  // view to the gameplay view, so testing a world point keeps its sign.
  const unsigned count = field == LightingField::IndoorPlanes ? indoor_plane_count : lighting_plane_count;
  for (unsigned i = 0; i < count; ++i) {
    const Vec n{c[i][0], c[i][1], c[i][2]};
    for (int j = 0; j < 3; ++j) c[i][j] = n.dot(basis[j]);
    c[i][3] += n.dot(origin);
  }
}
}  // namespace aco::rig
