#pragma once
#include <windows.h>

#include <cmath>
#include <vector>

// A camera and the constant block that Resynced's engine derives from it, for the test programs: the truth that a moved
// block is compared with.
namespace {
constexpr UINT scene_size = 5376;  // bytes
struct M {  // clip = m * point: a row per vec4, as in the game's own blocks
  double m[4][4]{};
  M operator*(const M& o) const {
    M r;
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j)
        for (int k = 0; k < 4; ++k) r.m[i][j] += m[i][k] * o.m[k][j];
    return r;
  }
  M turned() const {
    M r;
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j) r.m[i][j] = m[j][i];
    return r;
  }
};
struct Camera {
  double yaw, pitch, eye[3];
  Camera beside(double s) const {
    auto c = *this;
    const M r = rotation();
    for (int i = 0; i < 3; ++i) c.eye[i] += s * r.m[i][0];
    return c;
  }
  M rotation() const {  // right, up and back axes in the columns
    const double c = std::cos(yaw), s = std::sin(yaw), a = std::cos(pitch), b = std::sin(pitch);
    return {{{c, s * b, -s * a, 0}, {s, -c * b, c * a, 0}, {0, a, b, 0}, {0, 0, 0, 1}}};
  }
  M to_world() const {
    M r = rotation();
    for (int i = 0; i < 3; ++i) r.m[i][3] = eye[i];
    return r;
  }
  M to_view() const {
    M r = rotation().turned();
    for (int i = 0; i < 3; ++i) r.m[i][3] = -(r.m[i][0] * eye[0] + r.m[i][1] * eye[1] + r.m[i][2] * eye[2]);
    return r;
  }
};
M lens(double x, double y, double jx, double jy) { return {{{x, 0, jx, 0}, {0, y, jy, 0}, {0, 0, 1.55e-6, .1}, {0, 0, -1, 0}}}; }
M unlens(double x, double y, double jx, double jy) {
  return {{{1 / x, 0, 0, jx / x}, {0, 1 / y, 0, jy / y}, {0, 0, 0, -1}, {0, 0, 10, 1.55e-5}}};
}
struct Out {
  std::vector<float> v;
  explicit Out(UINT bytes) : v(bytes / 4) {}
  void put(size_t at, const M& m) {
    for (int i = 0; i < 16; ++i) v[at / 4 + i] = float(m.m[i / 4][i % 4]);
  }
  void put(size_t at, const double* p, double sign, double w) {
    for (int i = 0; i < 3; ++i) v[at / 4 + i] = float(sign * p[i]);
    v[at / 4 + 3] = float(w);
  }
};
struct Frame {
  Camera now, before;
  double jx, jy;
  bool spot{};
  double zoom = 1, zoom_before = 1;  // a lens so many times longer; the one of the frame before
};
constexpr double fx = 1.357995, fy = 2.414214;
[[maybe_unused]] Out scene(const Frame& f, double s) {
  const Camera c = f.now.beside(s), p = f.before.beside(s);
  const double x = fx * f.zoom, y = fy * f.zoom;
  const M proj = lens(x, y, f.jx, f.jy);
  // What belongs to the frame before has that frame's lens, with this frame's jitter. The jitter is captured (r11: in shadow views' blocks too, where byte 640 is the main
  // camera's, as 128 is); the lens is concluded from it and from what the game showed while its lens glided. No captured frame has a changing lens.
  const double x_before = fx * f.zoom_before, y_before = fy * f.zoom_before;
  const M proj_before = lens(x_before, y_before, f.jx, f.jy);
  Out o(scene_size);
  o.put(64, c.to_world()), o.put(128, p.to_world()), o.put(192, c.rotation());
  o.put(256, c.to_view()), o.put(320, c.rotation().turned()), o.put(384, p.rotation().turned());
  o.put(448, proj), o.put(512, proj * c.to_view()), o.put(576, proj_before * p.to_view()), o.put(640, proj_before);
  o.put(704, c.to_world() * unlens(x, y, f.jx, f.jy)), o.put(768, proj * c.rotation().turned());
  // On the spot nothing tells the previous position from this one, so it moves with this frame's: a known limit.
  o.put(912, c.eye, 1, 7), o.put(928, f.spot ? c.eye : p.eye, 1, 0), o.put(944, c.eye, -1, 1);
  o.put(960, (proj_before * p.to_view()).turned());
  o.put(1024, (p.to_world() * unlens(x_before, y_before, f.jx, f.jy)).turned());
  // Things that must stay: a direction, a snapped grid's origin, sizes.
  const double sun[3] = {.36, .48, .8}, grid[3] = {-6272, 2312, 0}, size[3] = {1920, 1080, 1. / 1920};
  o.put(1200, sun, 1, 0), o.put(1216, grid, 1, 8), o.put(1232, size, 1, 1. / 1080);
  // Leftover memory: the camera's true place in rows that no shader reads as one.
  o.put(4800, f.now.eye, 1, 1), o.put(4864, f.now.to_view());
  return o;
}
}  // namespace
