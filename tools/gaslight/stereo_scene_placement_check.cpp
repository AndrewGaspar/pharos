// Build with g++ -std=c++20 -Isrc tools/gaslight/stereo_scene_placement_check.cpp.
#include "ports/anvil11_scene_placement.h"

#include <cassert>
#include <cstdio>
#include <limits>

using anvil11::fitted_scene_rect;
using anvil11::same_scene_rect;
using anvil11::SceneExtent;
using anvil11::SceneRect;

int main() {
  // Unity r35 measured a 1704x959 scene in a 1704x1065 render buffer on a 2560x1600 display.
  const SceneExtent scene{1704, 959}, render{1704, 1065}, display{2560, 1600};
  const SceneRect native_letterbox{0, 53, 1704, 959};
  const auto letterbox = fitted_scene_rect(scene, render, display, native_letterbox);
  assert(letterbox && same_scene_rect(*letterbox, {0, 79.6244f, 2560, 1440.7512f}, 0.01f));
  const auto stretched = fitted_scene_rect(scene, render, display, {0, 0, 1704, 1065});
  assert(stretched && same_scene_rect(*stretched, {0, 0, 2560, 1600}, 0.01f));
  assert(!same_scene_rect(*letterbox, *stretched, 0.01f));

  // Reject a stale left-eye viewport even if its size remains valid, and reject cropped sources.
  assert(!fitted_scene_rect(scene, render, display, {0, 13, 1704, 959}));
  assert(!fitted_scene_rect(scene, render, display, {0, 53, 1600, 959}));
  assert(!fitted_scene_rect({1696, 959}, render, display, native_letterbox));
  assert(!fitted_scene_rect({1704, 500}, render, display, {0, 282, 1704, 500}));
  assert(!fitted_scene_rect(scene, render, display, {0, std::numeric_limits<float>::quiet_NaN(), 1704, 959}));

  // Unity's borderless last pass: r16 and r94 (1920x1080), r105 (1280x720), and a width not divisible by 3.
  using anvil11::centred_third;
  assert(centred_third({640, 0, 640, 1080}, {1920, 1080}));
  assert(centred_third({426, 0, 426, 720}, {1280, 720}));
  assert(centred_third({569, 0, 569, 960}, {1707, 960}));
  assert(!centred_third({0, 0, 1920, 1080}, {1920, 1080}));
  assert(!centred_third({0, 0, 640, 1080}, {1920, 1080}));
  assert(!centred_third({640, 0, 640, 540}, {1920, 1080}));
  assert(!centred_third({0, 0, 0, 0}, {0, 0}));

  // Phone r53 and ultrawide r56 used full-scene rectangles at the actual game render sizes.
  const auto phone = fitted_scene_rect({1912, 880}, {1912, 880}, {2868, 1320}, {0, 0, 1912, 880});
  const auto ultrawide = fitted_scene_rect({2293, 960}, {2293, 960}, {3440, 1440}, {0, 0, 2293, 960});
  assert(phone && same_scene_rect(*phone, {0, 0, 2868, 1320}, 0.01f));
  assert(ultrawide && same_scene_rect(*ultrawide, {0, 0, 3440, 1440}, 0.01f));

  // Synthetic phone `view=game`: viewport offset is scaled against the full back buffer,
  // while reconstruction and motion/depth dimensions stay at the smaller scene extent.
  const auto pillarbox = fitted_scene_rect({1564, 880}, {1912, 880}, {2868, 1320}, {174, 0, 1564, 880});
  assert(pillarbox && same_scene_rect(*pillarbox, {261, 0, 2346, 1320}, 0.01f));
  std::puts("Fitted scene placement passed the archived 16:10, phone and 21:9 controls and mismatch fixtures.");
}
