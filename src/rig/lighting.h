#pragma once
#include "rig/pose.h"

namespace aco::rig {
// DeferredLightingTileClassification stores four inner/outer shadow cascades
// and 21 inner/outer local cubemaps, with six gameplay-view-space planes each.
inline constexpr unsigned lighting_plane_count = (4 + 4 + 21 + 21) * 6;
inline constexpr unsigned lighting_ray_register = lighting_plane_count + 1;  // after tileCountAndSize
inline constexpr unsigned indoor_plane_count = 256;
enum class LightingField { DeferredTiles, IndoorPlanes, TileRays, NormalToWorld, FogFlare };

inline unsigned lighting_registers(LightingField field) {
  switch (field) {
    case LightingField::DeferredTiles: return lighting_ray_register + 1;
    case LightingField::IndoorPlanes: return indoor_plane_count;
    case LightingField::TileRays: return 1;
    case LightingField::NormalToWorld: return 3;
    case LightingField::FogFlare: return 7;
  }
  return 0;
}
struct LightingCamera {
  Vec axis[3];  // world-space right, up, back
  Vec position;
  float sx, sy;
};
// Start each lighting capture with an empty gameplay-camera observation.
void observe_lighting_camera(bool enabled);

// Origins' fog pack projects a screen pixel into the sun's occlusion texture.
// Recover the two solar tangent axes and the forward axis from the native
// projection, then express each in the optical lens (including its roll).
inline void project_fog_flare(float (*c)[4], const LightingCamera& game, const Pose& pose, float sx, float sy) {
  const float w = c[0][0], h = c[0][1];
  if (!(w >= 1 && w <= 16384 && h >= 1 && h <= 16384 && w == c[0][2] && h == c[0][3]) ||
      !(sx > .01f && sx < 100 && sy > .01f && sy < 100 && game.sx > .01f && game.sx < 100 &&
        game.sy > .01f && game.sy < 100) || !pose.q.unit()) return;

  constexpr int rows[] = {2, 3, 5};  // dot(float3(pixel.xy, 1), Proj2FlareUV[row].xyw)
  Vec world[3];
  float lengths[3];
  for (int i = 0; i < 3; ++i) {
    const float* row = c[rows[i]];
    const float x = .5f * w * row[0], y = .5f * h * row[1];
    world[i] = game.axis[0] * (x * game.sx) - game.axis[1] * (y * game.sy) - game.axis[2] * (x + y + row[3]);
    lengths[i] = std::sqrt(world[i].dot(world[i]));
    if (!(lengths[i] > .001f && lengths[i] < 100.f)) return;
    for (int j = 0; j < i; ++j)
      if (!(std::fabs(world[i].dot(world[j])) < .035f * lengths[i] * lengths[j])) return;
  }
  // The captured layout uses equal tangent scales and a unit sun direction.
  if (std::fabs(lengths[0] / lengths[1] - 1) > .035f || std::fabs(lengths[2] - 1) > .035f) return;

  const Vec right = pose.q.rotate({1, 0, 0}), up = pose.q.rotate({0, -1, 0}), forward = pose.q.rotate({0, 0, 1});
  for (int i = 0; i < 3; ++i) {
    float* row = c[rows[i]];
    const float horizontal = world[i].dot(right) / sx, vertical = world[i].dot(up) / sy;
    row[0] = 2 * horizontal / w;
    row[1] = -2 * vertical / h;
    row[3] = world[i].dot(forward) - horizontal + vertical;
  }
}

// The engine builds the tile rays for a symmetric frustum and the planes for one camera. For an eye beside
// that camera with an off-centre frustum (the head window): `x`, `y` = the frustum's centre as tangents,
// right and up; `eye` = the eye's offset in the camera's right, up and back. Returns false, with nothing changed,
// when the field doesn't depend on them or they aren't finite.
inline bool shift_lighting_tiles(void* data, LightingField field, float x, float y, const Vec& eye) {
  if (!std::isfinite(x + y + eye.dot(eye))) return false;  // the game's own values instead
  auto c = static_cast<float (*)[4]>(data);
  unsigned planes = 0;
  if (field == LightingField::DeferredTiles) planes = lighting_plane_count;
  else if (field == LightingField::IndoorPlanes) planes = indoor_plane_count;
  else if (field != LightingField::TileRays) return false;
  for (unsigned i = 0; i < planes; ++i) c[i][3] += Vec{c[i][0], c[i][1], c[i][2]}.dot(eye);
  if (field == LightingField::IndoorPlanes) return true;
  auto& ray = c[field == LightingField::TileRays ? 0 : lighting_ray_register];
  ray[0] += x;
  ray[1] -= y;  // the tiles count down the screen
  return true;
}

inline void project_lighting_tiles(void* data, const LightingCamera& game, const Pose& pose, float sx, float sy,
                                   LightingField field = LightingField::DeferredTiles) {
  auto c = static_cast<float (*)[4]>(data);
  if (field == LightingField::FogFlare) {
    project_fog_flare(c, game, pose, sx, sy);
    return;
  }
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
