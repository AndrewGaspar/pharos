// g++ -std=c++20 -Isrc tools/interop-test/head_window_test.cpp -o build/head_window_test && build/head_window_test
#include "head/window.h"
#include "rig/lighting.h"

#include <cstdio>
#include <cstring>
#include <limits>
using namespace aco::head;

static int bad = 0;
static void near(const char* what, float a, float b, float tol = 2e-5f) {
  if (std::fabs(a - b) <= tol) return;
  std::printf("FAIL %s: %.7f, expected %.7f\n", what, a, b);
  ++bad;
}
static Eyes at(float x, float y, float z, float ipd = .063f) { return {{x - ipd / 2, y, z}, {x + ipd / 2, y, z}, true}; }

// Where a game point lands on the display (metres from its centre), through the camera and one eye's shift.
static Vec3 lands(const Setup& s, const Window& w, Vec3 p, int eye) {
  const float cx = w.offset.x + (eye ? eye * w.separation : 0), z = p.z + w.offset.z;  // p.z: metres ahead of the camera
  const float tx = (p.x - cx) / z + eye * w.separation / w.convergence, ty = (p.y - w.offset.y) / z;
  return {((tx - w.left) / (w.right - w.left) - .5f) * s.width, ((ty - w.bottom) / (w.top - w.bottom) - .5f) * s.height, 0};
}

int main() {
  const Lens lens{.83f, .467f};
  Setup s;
  s.reach = 1e6f;  // no easing: exact geometry
  // Nominal viewer: the game's own camera and frustum.
  Window w = look_through(s, lens, at(0, 0, s.distance));
  Part p = part_of(w, lens);
  near("neutral x", p.x, 0), near("neutral y", p.y, 0), near("neutral w", p.w, 1), near("neutral h", p.h, 1);
  near("neutral offset", std::fabs(w.offset.x) + std::fabs(w.offset.y) + std::fabs(w.offset.z), 0);
  // Life size: each eye's ray through a point of the display meets the same game point (a real window).
  s.life_size = true;
  for (Vec3 head : {Vec3{0, 0, .6f}, Vec3{.12f, .05f, .5f}, Vec3{-.2f, -.08f, .75f}}) {
    w = look_through(s, lens, at(head.x, head.y, head.z));
    near("frustum left", w.left, (-s.width / 2 - head.x) / head.z);  // the runtime's own formula
    near("frustum right", w.right, (s.width / 2 - head.x) / head.z);
    near("frustum top", w.top, (s.height / 2 - head.y) / head.z);
    near("frustum bottom", w.bottom, (-s.height / 2 - head.y) / head.z);
    for (Vec3 q : {Vec3{.3f, .1f, 3}, Vec3{-1, .4f, 12}, Vec3{.05f, 0, .6f}})
      for (int eye : {-1, 1}) {
        const float ex = head.x + eye * .0315f, behind = q.z - s.distance;  // q's depth past the glass
        const float t = head.z / (head.z + behind);
        const Vec3 d = lands(s, w, q, eye);
        near("window x", d.x, ex + (q.x - ex) * t);
        near("window y", d.y, head.y + (q.y - head.y) * t);
      }
  }
  // Zoomed: the same window through a lens `zoom` as wide, on every head position, at the same glass
  // distance and with the same far disparity on the display.
  s.zoom = .4f;
  w = look_through(s, lens, at(0, 0, .6f));
  near("zoom frustum", w.right, .4f * s.width / 2 / .6f), near("zoom glass", w.convergence, .6f);
  near("zoom far disparity", lands(s, w, {0, 0, 1e6f}, 1).x - lands(s, w, {0, 0, 1e6f}, -1).x, .063f, 1e-4f);
  {
    const Vec3 rest = lands(s, w, {.05f, -.02f, .6f}, 0), lean = lands(s, look_through(s, lens, at(.12f, .05f, .5f)), {.05f, -.02f, .6f}, 0);
    near("zoom pinned x", lean.x, rest.x), near("zoom pinned y", lean.y, rest.y);
  }
  s.zoom = 1;
  // Miniature: a point at the glass stays put for every head position and both eyes.
  s.life_size = false;
  s.depth = .38f;
  const Vec3 pinned{.7f, -.3f, s.glass};
  const Vec3 rest = lands(s, look_through(s, lens, at(0, 0, .6f)), pinned, 0);
  for (Vec3 head : {Vec3{.15f, 0, .6f}, Vec3{-.1f, .1f, .45f}, Vec3{0, -.12f, .8f}})
    for (int eye : {-1, 1}) {
      const Vec3 d = lands(s, look_through(s, lens, at(head.x, head.y, head.z)), pinned, eye);
      near("pinned x", d.x, rest.x), near("pinned y", d.y, rest.y);
    }
  // Far disparity on the display = the used share of the distance between the eyes, on any lens.
  w = look_through(s, lens, at(0, 0, .6f));
  near("far disparity", lands(s, w, {0, 0, 1e6f}, 1).x - lands(s, w, {0, 0, 1e6f}, -1).x, .063f * .38f, 1e-4f);
  // The reach: bounded, never through the glass, and close to 1:1 for small movement.
  s.reach = .2f;
  w = look_through(s, lens, at(5, -5, -5));
  if (!(w.convergence > 0 && w.offset.x <= .2f * s.glass * lens.x / (s.width / 2) + 1e-3f)) ++bad, std::puts("FAIL reach");
  near("small movement", ease(.01f, .2f), .01f, 1e-4f);

  // The light tiles' constants: moved with a real eye, left alone with one that isn't a number.
  namespace rig = aco::rig;
  float tiles[rig::lighting_ray_register + 1][4], as_given[rig::lighting_ray_register + 1][4];
  for (auto& row : tiles) row[0] = .6f, row[1] = 0, row[2] = -.8f, row[3] = 2;
  std::memcpy(as_given, tiles, sizeof tiles);
  constexpr float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
  for (const float v : {nan, inf, -inf})
    for (int i = 0; i < 4; ++i)
      if (rig::shift_lighting_tiles(tiles, rig::LightingField::DeferredTiles, i ? 0 : v, 0, {i == 1 ? v : 0, i == 2 ? v : 0, i == 3 ? v : 0}) ||
          std::memcmp(as_given, tiles, sizeof tiles))
        ++bad, std::puts("FAIL light tiles: not a number");
  if (!rig::shift_lighting_tiles(tiles, rig::LightingField::DeferredTiles, .1f, .2f, {1, 0, .5f})) ++bad, std::puts("FAIL light tiles");
  near("light tile plane", tiles[0][3], 2 + .6f - .4f);
  near("light tile ray", tiles[rig::lighting_ray_register][0], .7f);
  // While the player aims: no movement sideways or up is left after 0.3 s, and the middle is the game's own line of sight at
  // every depth, for the middle of the eyes. Leaning back stays.
  {
    aco::head::AimHold hold;
    near("not aiming", hold.step(false, 100), 1);
    float last = 1;
    for (int i = 1; i <= 30; ++i) {
      const float left = hold.step(true, 100 + i * .01);
      if (left > last || last - left > .06f) ++bad, std::puts("FAIL the hold jumps");
      last = left;
    }
    near("held after 0.3 s", last, 0, 1e-4f), near("half back", hold.step(false, 100.45), .5f, 1e-3f), near("back", hold.step(false, 100.7), 1);
    near("aiming after a pause", hold.step(true, 200), 0);
    s.aside = 0;
    w = look_through(s, lens, at(.18f, .05f, .78f));
    for (float far_off : {1.f, 3.f, 40.f, 4000.f}) {
      const Vec3 d = lands(s, w, {0, 0, far_off}, 0);
      near("aim x", d.x, 0), near("aim y", d.y, 0);
    }
    if (!(w.offset.z > .3f)) ++bad, std::puts("FAIL leaning back is lost");
  }
  std::puts(bad ? "FAILED" : "ok");
  return bad != 0;
}
