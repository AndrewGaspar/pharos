#pragma once
// The picture as a window: where the game's camera and frustum go so that a viewer in front of the
// display looks through it (docs/HEAD_WINDOW.md). Pure math, checked by tools/interop-test/head_window_test.cpp.
#include <algorithm>
#include <cmath>

namespace aco::head {

// Metres. The display's space: origin at its centre, +X right, +Y up, +Z toward the viewer.
struct Vec3 {
  float x = 0, y = 0, z = 0;
};
struct Eyes {
  Vec3 left, right;
  bool tracking = false;
};
struct Setup {
  float width = .597f, height = .336f;  // the picture's size on the display
  float distance = .6f;                 // the nominal viewer, who sees the game's own framing
  bool life_size = false;               // one metre of the game is one metre in front of the glass
  float zoom = 1;                       // life-size: how much narrower than usual the game's own lens is
  float glass = 4;                      // miniature: how far from the camera the glass is, game metres
  float depth = 1;                      // share of the real distance between the eyes that is used
  float motion = 1;                     // share of the head's movement that is used
  float reach = .2f;                    // head movement past this many metres has no further effect
  float aside = 1;                      // share of the movement sideways and up that is left while the player aims
};
// The game's symmetric frustum, as tangents of its half angles.
struct Lens {
  float x = 1, y = 1;
};
struct Window {
  Vec3 offset;                       // camera movement, game metres: right, up, back
  float left, right, bottom, top;    // the off-centre frustum, tangents
  float separation;                  // each eye from the camera, game metres
  float convergence;                 // the glass's distance from the camera, game metres
};

// How much of the movement is left while the player aims, eased over kHold seconds each way. Without any, the middle of the
// picture is the game's own line of sight again, at every depth: the reticle and what lies under it are where the game has them.
class AimHold {
 public:
  static constexpr double kHold = .3;
  float step(bool aiming, double now) {
    const double past = now - then_;
    then_ = now;
    held_ = past >= 0 && past < 1 ? std::clamp(held_ + (aiming ? past : -past) / kHold, 0., 1.) : aiming ? 1 : 0;
    return float(1 - held_ * held_ * (3 - 2 * held_));
  }

 private:
  double then_ = -1e9, held_ = 0;
};

// Exact up to half the limit, then eases into it instead of stopping at it.
inline float ease(float v, float limit) {
  const float half = limit / 2, past = std::fabs(v) - half;
  return !(limit > 0) ? 0 : past <= 0 ? v : std::copysign(half + half * std::tanh(past / half), v);
}

inline Window look_through(const Setup& s, const Lens& lens, const Eyes& eyes) {
  // The glass in the game: how far from the unmoved camera, its half size, and game metres per metre.
  // Miniature keeps the game's framing: the glass is the whole view at its distance. Life-size keeps the
  // display's true size, so the picture is as wide as the display looks from the nominal place; when the
  // game zooms in, it looks through a proportionally smaller window (and moves and separates less).
  const float glass = s.life_size ? s.distance : s.glass;
  const float half_x = s.life_size ? s.zoom * s.width / 2 : glass * lens.x;
  const float half_y = s.life_size ? s.zoom * s.height / 2 : glass * lens.y;
  const float across = half_x / (s.width / 2), deep = glass / s.distance;
  const Vec3 head{(eyes.left.x + eyes.right.x) / 2, (eyes.left.y + eyes.right.y) / 2,
                  (eyes.left.z + eyes.right.z) / 2};
  const float ex = eyes.right.x - eyes.left.x, ey = eyes.right.y - eyes.left.y, ez = eyes.right.z - eyes.left.z;
  Window w;
  w.offset = {s.aside * across * ease(s.motion * head.x, s.reach), s.aside * across * ease(s.motion * head.y, s.reach),
              deep * ease(s.motion * (head.z - s.distance), std::min(s.reach, s.distance * .8f))};
  w.convergence = glass + w.offset.z;
  w.left = (-half_x - w.offset.x) / w.convergence;
  w.right = (half_x - w.offset.x) / w.convergence;
  w.bottom = (-half_y - w.offset.y) / w.convergence;
  w.top = (half_y - w.offset.y) / w.convergence;
  w.separation = across * s.depth * std::sqrt(ex * ex + ey * ey + ez * ez) / 2;
  return w;
}

// The window as a part of the symmetric frustum: x, y (from the top), width, height, all 1 for the whole.
struct Part {
  float x = 0, y = 0, w = 1, h = 1;
};
inline Part part_of(const Window& w, const Lens& lens) {
  return {(w.left / lens.x + 1) / 2, (1 - w.top / lens.y) / 2, (w.right - w.left) / (2 * lens.x),
          (w.top - w.bottom) / (2 * lens.y)};
}

}  // namespace aco::head
