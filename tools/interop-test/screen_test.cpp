// src/xr/screen.h: g++ -std=c++20 -Isrc tools/interop-test/screen_test.cpp -o /tmp/t && /tmp/t
#include "xr/screen.h"

#include <cstdio>

using namespace aco::xr;
static int failed = 0;
static void check(const char* what, bool ok) {
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  failed += !ok;
}
static bool near(const Vec3& a, const Vec3& b, float by = 1e-5f) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z) < by; }
static Quat turn(float yaw, float pitch, float roll = 0) {  // roll first, then pitch, then yaw
  const auto mul = [](Quat a, Quat b) {
    return Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
  };
  return mul(mul({0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, {std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)}),
             {0, 0, std::sin(roll / 2), std::cos(roll / 2)});
}

int main() {
  const Vec3 head{1, 1.6f, -.5f};
  Pose s = place(seat_of({turn(0, 0), head}, head), 2, 0);
  check("straight ahead", near(s.at, {1, 1.6f, -2.5f}));
  check("the player is in front of the middle", near(in_front_of(s, head), {0, 0, 2}));
  s = place(seat_of({turn(1.2f, -.7f, .3f), head}, head), 2, .25f);
  check("tilted head: the screen stays upright and level", near(rotate(s.turn, {0, 1, 0}), {0, 1, 0}) && std::fabs(s.at.y - 1.85f) < 1e-5f);
  check("turned head: still in front", near(in_front_of(s, head), {0, -.25f, 2}));
  const Vec3 right = head + rotate(turn(1.2f, 0), {.1f, 0, 0});
  check("a step to the right is to the right", near(in_front_of(s, right), {.1f, -.25f, 2}));
  const Vec3 closer = head + rotate(turn(1.2f, 0), {0, 0, -.3f});
  check("leaning in is closer", near(in_front_of(s, closer), {0, -.25f, 1.7f}));
  check("looking at the floor", std::fabs(seat_of({turn(.8f, -1.5f), head}, head).yaw - .8f) < 1e-3f);
  check("looking at the ceiling", std::fabs(seat_of({turn(.8f, 1.5f), head}, head).yaw - .8f) < 1e-3f);

  const float d = 3.14159265f / 180;
  const Angles quest_left{-54 * d, 40 * d, 44 * d, -55 * d}, quest_right{-40 * d, 54 * d, 44 * d, -55 * d};
  const Angles glasses{-21 * d, 21 * d, 12 * d, -12 * d};
  const float wide = comfortable_width(quest_left, quest_right, 2, 16 / 9.f), small = comfortable_width(glasses, glasses, 2, 16 / 9.f);
  printf("      at 2 m: %.2f m on a Quest-like view, %.2f m on 42-degree glasses\n", wide, small);
  check("a wide headset: 53 degrees", std::fabs(wide - 2) < 1e-4f);
  check("glasses: inside the view, both ways", std::atan(small / 4) < 21 * d && std::atan(small / 4 * 9 / 16) < 12 * d);

  const Angles a = through({.1f, -.05f, 1.5f}, 2, 1.125f);
  check("through the frame", std::fabs(std::tan(a.right) * 1.5f - .9f) < 1e-5f && std::fabs(std::tan(a.left) * 1.5f + 1.1f) < 1e-5f &&
                                 std::fabs(std::tan(a.up) * 1.5f - .6125f) < 1e-5f && std::fabs(std::tan(a.down) * 1.5f + .5125f) < 1e-5f);
  // A panel's views, as a runtime would give them for eyes in front of it, wherever its space is.
  const Pose stand{turn(.4f, .1f), {3, 1, -2}};
  const Vec3 l{.02f, .1f, .62f}, r{.081f, .11f, .6f};
  const auto view = [&](const Vec3& e) { return View{{stand.turn, stand.at + rotate(stand.turn, e)}, through(e, .597f, .336f)}; };
  Glass g;
  check("a panel's glass from two views", glass_of(view(l), view(r), g) && near(g.left, l, 1e-4f) && near(g.right, r, 1e-4f) &&
                                              std::fabs(g.width - .597f) < 1e-4f && std::fabs(g.height - .336f) < 1e-4f);
  // The runtime may present a larger window further away. Against the usual formula, for eyes at one distance.
  const Vec3 fl{-.05f, .2f, 0}, fr{.014f, .2f, 0};
  const Vec3 centre{.1f, -.1f, -2};
  const Angles al = through(fl - centre, 2.311f, 1.3f), ar = through(fr - centre, 2.311f, 1.3f);
  const float D = (fr.x - fl.x) / (std::tan(al.right) - std::tan(ar.right));
  check("a large glass away from the origin", glass_of({{{}, fl}, al}, {{{}, fr}, ar}, g) && near(g.left, fl - centre, 2e-3f) &&
                                                   std::fabs(g.width - 2.311f) < 2e-3f && std::fabs(D - g.left.z) < 2e-3f);
  check("eyes 2 mm apart", glass_of(view({0, 0, .6f}), view({.002f, 0, .6f}), g) && std::fabs(g.width - .597f) < 2e-3f);
  check("one eye twice has no glass", !glass_of(view(l), view(l), g));
  check("a headset has none", !glass_of({{{}, l}, glasses}, {{{}, r}, glasses}, g));
  printf(failed ? "%d failed\n" : "all passed\n", failed);
  return failed != 0;
}
