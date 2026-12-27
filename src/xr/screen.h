#pragma once
// The virtual screen a headset shows the picture on: where it stands in the room, how big it is, and where the
// eyes are in front of it (docs/OPENXR.md). Pure math, checked by tools/interop-test/screen_test.cpp.
#include <algorithm>
#include <cmath>

#include "head/window.h"

namespace aco::xr {
using head::Vec3;

struct Quat {
  float x = 0, y = 0, z = 0, w = 1;
};
struct Pose {
  Quat turn;
  Vec3 at;
};
struct Angles {  // radians, left and down negative
  float left = 0, right = 0, up = 0, down = 0;
};

inline Vec3 operator+(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(const Vec3& a, float k) { return {a.x * k, a.y * k, a.z * k}; }
inline Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline Vec3 rotate(const Quat& q, const Vec3& v) {
  const Vec3 u{q.x, q.y, q.z}, t = cross(u, v) * 2;
  return v + t * q.w + cross(u, t);
}
inline Quat inverse(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

// Where the player sat when the screen was placed: the point between the eyes, and the way they faced.
struct Seat {
  Vec3 head;
  float yaw = 0;  // about +Y; 0 = facing -Z
};
inline Seat seat_of(const Pose& eye, const Vec3& between) {
  Vec3 ahead = rotate(eye.turn, {0, 0, -1});
  // Looking almost straight up or down: the top of the head says which way the body faces.
  if (std::hypot(ahead.x, ahead.z) < .3f) ahead = rotate(eye.turn, {0, 1, 0}) * (ahead.y > 0 ? -1.f : 1.f);
  return {between, std::atan2(-ahead.x, -ahead.z)};
}
// Upright, straight ahead of the seat; `height` moves it up or down.
inline Pose place(const Seat& s, float distance, float height) {
  const Quat turn{0, std::sin(s.yaw / 2), 0, std::cos(s.yaw / 2)};
  return {turn, s.head + rotate(turn, {0, height, -distance})};
}
// From the screen's centre: right, up, toward the player.
inline Vec3 in_front_of(const Pose& screen, const Vec3& p) { return rotate(inverse(screen.turn), p - screen.at); }

// As wide as fits in what both eyes see, with a margin, and no wider than a front seat in a cinema.
inline float comfortable_width(const Angles& left_eye, const Angles& right_eye, float distance, float aspect) {
  constexpr float kMargin = .8f, kMost = .5f;  // 53 degrees
  const float x = std::min({left_eye.right, -right_eye.left, -left_eye.left, right_eye.right});
  const float y = std::min({left_eye.up, -left_eye.down, right_eye.up, -right_eye.down});
  const float half = std::min({kMost, std::tan(std::max(x, .1f) * kMargin), std::tan(std::max(y, .1f) * kMargin) * aspect});
  return 2 * half * distance;
}

// The view of an eye at `eye` (from the screen's centre) through the screen's frame, facing it squarely.
inline Angles through(const Vec3& eye, float width, float height) {
  const float z = std::max(eye.z, .05f);
  return {std::atan((-width / 2 - eye.x) / z), std::atan((width / 2 - eye.x) / z), std::atan((height / 2 - eye.y) / z),
          std::atan((-height / 2 - eye.y) / z)};
}

// A 3D panel says only what each eye sees: a place and four angles. Its glass is where the edges of both views meet.
struct View {
  Pose pose;
  Angles fov;
};
struct Glass {
  Vec3 left, right;  // the eyes from its centre
  float width = 0, height = 0;
};
inline bool glass_of(const View& l, const View& r, Glass& out) {
  // Both eyes face it squarely. In their directions, an edge is at eye + depth * tangent for either eye.
  const Quat back = inverse(l.pose.turn);
  const Vec3 a = rotate(back, l.pose.at), b = rotate(back, r.pose.at);
  const float tl[4] = {std::tan(l.fov.left), std::tan(l.fov.right), std::tan(l.fov.up), std::tan(l.fov.down)};
  const float tr[4] = {std::tan(r.fov.left), std::tan(r.fov.right), std::tan(r.fov.up), std::tan(r.fov.down)};
  float top = 0, under = 0;
  for (int i = 0; i < 4; ++i) {
    const float d = tl[i] - tr[i];
    top += d * ((i < 2 ? a.x - b.x : a.y - b.y) + a.z * tl[i] - b.z * tr[i]);
    under += d * d;
  }
  if (under < 1e-6f) return false;  // parallel views, or one eye twice
  const float z = top / under, da = a.z - z, db = b.z - z;
  if (!(da > 0) || !(db > 0)) return false;
  const auto edge = [&](int i) { return ((i < 2 ? a.x : a.y) + da * tl[i] + (i < 2 ? b.x : b.y) + db * tr[i]) / 2; };
  out.width = edge(1) - edge(0), out.height = edge(2) - edge(3);
  const Vec3 centre{(edge(0) + edge(1)) / 2, (edge(2) + edge(3)) / 2, z};
  out.left = a - centre, out.right = b - centre;
  return out.width > 0 && out.height > 0;
}
}  // namespace aco::xr
