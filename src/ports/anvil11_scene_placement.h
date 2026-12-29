#pragma once

#include <cmath>
#include <optional>

namespace anvil11 {

struct SceneExtent {
  unsigned width, height;
};

struct SceneRect {
  float x, y, width, height;
};

inline bool same_scene_rect(SceneRect a, SceneRect b, float tolerance) {
  return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance &&
         std::abs(a.width - b.width) <= tolerance && std::abs(a.height - b.height) <= tolerance;
}

inline bool fitted_scene_extent(SceneExtent scene, SceneExtent render) {
  return render.width && render.height && scene.width <= render.width && scene.height <= render.height &&
         (scene.width == render.width || scene.height == render.height) &&
         scene.width > render.width / 2 && scene.height > render.height / 2;
}

// Unity draws its last pass into the middle third of its back buffer in borderless mode, for the
// startup videos and the world alike (docs/LUMIERE.md, "The middle third"). Integer thirds, full height.
inline bool centred_third(SceneRect viewport, SceneExtent target) {
  const float third = float(target.width / 3);
  return third > 0 && target.height && same_scene_rect(viewport, {third, 0, third, float(target.height)}, 1.0f);
}

// Unity places its fitted scene either across the whole back buffer (Stretching=1), or in
// a centred, scene-sized viewport (Stretching=0). Leave other placements to the game's copy.
inline std::optional<SceneRect> fitted_scene_rect(SceneExtent scene, SceneExtent render,
                                                  SceneExtent display, SceneRect viewport) {
  if (!fitted_scene_extent(scene, render) || !display.width || !display.height) return {};
  const SceneRect stretched{0, 0, float(render.width), float(render.height)};
  const SceneRect letterbox{float(render.width - scene.width) * 0.5f, float(render.height - scene.height) * 0.5f,
                            float(scene.width), float(scene.height)};
  if (!same_scene_rect(viewport, stretched, 0.5f) && !same_scene_rect(viewport, letterbox, 0.5f)) return {};
  const float sx = float(display.width) / float(render.width);
  const float sy = float(display.height) / float(render.height);
  return SceneRect{viewport.x * sx, viewport.y * sy, viewport.width * sx, viewport.height * sy};
}

}  // namespace anvil11
