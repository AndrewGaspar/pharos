#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

// Finds camera data in a constant block by its shape, so that only those values are ever logged:
//   proj      a perspective projection (either storage order; jitter and an off-centre frustum allowed)
//   view      a rigid transform, in a block that also has a projection
//   viewproj  a camera's view times its projection, whatever the camera
//   inverse   the inverse of one of the view-projections found in the frame
//   eye       the position of one of those cameras; planes: four or more in a row through one
// The last three need the whole frame's cameras, so blocks are read in two rounds: collect(), then describe().
namespace anvil12::shapes {
using Vec = std::array<double, 3>;
inline double dot(const Vec& a, const Vec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline Vec cross(const Vec& a, const Vec& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
inline Vec less(const Vec& a, const Vec& b, double k) { return {a[0] - k * b[0], a[1] - k * b[1], a[2] - k * b[2]}; }
// Row vectors: clip = p * m. `transposed` is the other storage order.
struct Matrix {
  const float* m;
  bool transposed;
  double operator()(int r, int c) const { return transposed ? m[c * 4 + r] : m[r * 4 + c]; }
  Vec column(int c) const { return {(*this)(0, c), (*this)(1, c), (*this)(2, c)}; }
};
inline bool finite(const float* m, int n) {
  for (int i = 0; i < n; ++i)
    if (!std::isfinite(m[i])) return false;
  return true;
}
inline bool perspective(const float* v, bool transposed) {
  if (!finite(v, 16)) return false;
  const Matrix at{v, transposed};
  auto zero = [](double x) { return std::abs(x) < 1e-6; };
  auto scale = [](double x) { return std::abs(x) > .05 && std::abs(x) < 100; };
  return scale(at(0, 0)) && scale(at(1, 1)) && std::abs(std::abs(at(2, 3)) - 1) < 1e-4 && zero(at(3, 3)) &&
         zero(at(0, 1)) && zero(at(0, 2)) && zero(at(0, 3)) && zero(at(1, 0)) && zero(at(1, 2)) && zero(at(1, 3)) &&
         zero(at(3, 0)) && zero(at(3, 1)) && std::abs(at(2, 0)) < 1 && std::abs(at(2, 1)) < 1 && !zero(at(3, 2));
}
inline bool rigid(const float* v, bool transposed) {
  if (!finite(v, 16)) return false;
  const Matrix at{v, transposed};
  if (std::abs(at(0, 3)) > 1e-6 || std::abs(at(1, 3)) > 1e-6 || std::abs(at(2, 3)) > 1e-6 || std::abs(at(3, 3) - 1) > 1e-6)
    return false;
  bool identity = true;
  for (int a = 0; a < 3; ++a)
    for (int b = 0; b < 3; ++b) {
      double sum = 0;
      for (int k = 0; k < 3; ++k) sum += at(a, k) * at(b, k);
      if (std::abs(sum - (a == b)) > 1e-3) return false;
      if (std::abs(at(a, b) - (a == b)) > 1e-5) identity = false;
    }
  return !identity;
}
struct Camera {
  std::array<float, 16> m;
  bool transposed;
  Vec eye;
  double point[3][4], clip[3][4];  // three points in front of it, and where it projects them
};
// w is the camera's forward axis; z runs along it; x and y, without their share of it (jitter), are at
// right angles and have a lens's scales. The eye is where x, y and w are all 0.
inline bool viewproj(const float* v, bool transposed, Vec& eye) {
  if (!finite(v, 16)) return false;
  const Matrix at{v, transposed};
  const Vec x = at.column(0), y = at.column(1), z = at.column(2), w = at.column(3);
  if (std::abs(dot(w, w) - 1) > 2e-3) return false;
  const Vec side = less(x, w, dot(x, w)), up = less(y, w, dot(y, w)), off = less(z, w, dot(z, w));
  const double px = std::sqrt(dot(side, side)), py = std::sqrt(dot(up, up));
  if (px < .05 || px > 100 || py < .05 || py > 100 || std::abs(dot(x, w)) > 1 || std::abs(dot(y, w)) > 1) return false;
  if (std::abs(dot(side, up)) > 2e-3 * px * py || dot(off, off) > 1e-6) return false;
  if (std::abs(at(3, 2)) < 1e-6 && std::abs(at(3, 3)) < 1e-6 && std::abs(at(3, 0)) < 1e-6) return false;  // a rotation's rows
  const Vec yw = cross(y, w), wx = cross(w, x), xy = cross(x, y);
  const double det = dot(x, yw);
  if (std::abs(det) < 1e-4) return false;
  for (int i = 0; i < 3; ++i) eye[i] = -(at(3, 0) * yw[i] + at(3, 1) * wx[i] + at(3, 3) * xy[i]) / det;
  return true;
}
inline double slack(const Vec& eye) {
  return 2e-3 + 4e-6 * (std::abs(eye[0]) + std::abs(eye[1]) + std::abs(eye[2]));
}
inline void prepare(Camera& c) {
  const Matrix vp{c.m.data(), c.transposed};
  const Vec forward = vp.column(3), side = vp.column(0), up = vp.column(1);
  for (int n = 0; n < 3; ++n) {
    for (int i = 0; i < 3; ++i) c.point[n][i] = c.eye[i] + 4 * forward[i] + (n == 1 ? side[i] : 0) + (n == 2 ? up[i] : 0);
    c.point[n][3] = 1;
    for (int j = 0; j < 4; ++j) {
      c.clip[n][j] = 0;
      for (int i = 0; i < 4; ++i) c.clip[n][j] += c.point[n][i] * vp(i, j);
    }
  }
}
inline bool inverse(const float* v, bool transposed, const Camera& c) {
  const Matrix back{v, transposed};
  const double close = 10 * slack(c.eye);
  auto out = [&](int n, int j) {
    return c.clip[n][0] * back(0, j) + c.clip[n][1] * back(1, j) + c.clip[n][2] * back(2, j) + c.clip[n][3] * back(3, j);
  };
  for (int n = 0; n < 3; ++n) {
    const double w = out(n, 3);
    if (std::abs(w) < 1e-6) return false;
    for (int j = 0; j < 3; ++j)
      if (!(std::abs(out(n, j) - w * c.point[n][j]) < close * std::abs(w))) return false;
  }
  return true;
}
inline bool through(const float* p, const Vec& eye) {
  const Vec n{p[0], p[1], p[2]};
  return finite(p, 4) && std::abs(dot(n, n) - 1) < 1e-3 && std::abs(dot(n, eye) + p[3]) < 5 * slack(eye);
}
inline bool four_planes(const float* p, const Vec& eye) {
  for (int a = 0; a < 4; ++a) {
    if (!through(p + a * 4, eye)) return false;
    for (int b = 0; b < a; ++b) {  // four different directions, not all at right angles: no axes of a transform
      const double d = p[a * 4] * p[b * 4] + p[a * 4 + 1] * p[b * 4 + 1] + p[a * 4 + 2] * p[b * 4 + 2];
      if (d > .9999) return false;
    }
  }
  return true;
}
inline void collect(const std::vector<float>& v, std::vector<Camera>& cameras) {
  for (size_t i = 0; i + 16 <= v.size() && cameras.size() < 512; i += 4)
    for (bool transposed : {false, true}) {
      Camera c{};
      if (perspective(&v[i], transposed) || !viewproj(&v[i], transposed, c.eye)) continue;
      std::copy_n(&v[i], 16, c.m.begin()), c.transposed = transposed, prepare(c);
      if (std::none_of(cameras.begin(), cameras.end(), [&](const Camera& o) { return o.m == c.m; })) cameras.push_back(c);
      break;
    }
}
template <class Format>
std::string describe(const std::vector<float>& v, const std::vector<Camera>& cameras, Format&& format) {
  std::string text;
  std::vector<bool> taken(v.size());
  bool projection{};
  auto report = [&](const char* what, size_t at, bool transposed, int n) {
    text += format(" %s@%zu%s=", what, at * 4, transposed ? "t" : "");
    for (int i = 0; i < n; ++i) text += format("%s%.7g", i ? "," : "", double(v[at + i]));
    for (int i = 0; i < n; ++i) taken[at + i] = true;
  };
  auto each = [&](const char* what, auto&& test) {
    unsigned found = 0;
    for (size_t i = 0; i + 16 <= v.size() && found < 16; i += 4)
      for (bool transposed : {false, true})
        if (!taken[i] && test(&v[i], transposed)) {
          report(what, i, transposed, 16);
          ++found;
          break;
        }
    return found != 0;
  };
  projection = each("proj", perspective);
  if (projection) each("view", rigid);
  each("viewproj", [](const float* m, bool t) {
    Vec eye;
    return viewproj(m, t, eye);
  });
  each("inverse", [&](const float* m, bool t) {
    return finite(m, 16) && std::any_of(m, m + 16, [](float x) { return x != 0; }) &&
           std::any_of(cameras.begin(), cameras.end(), [&](const Camera& c) { return inverse(m, t, c); });
  });
  std::vector<Vec> eyes;
  for (const auto& c : cameras) {
    if (std::none_of(eyes.begin(), eyes.end(), [&](const Vec& e) { return e == c.eye; })) eyes.push_back(c.eye);
  }
  unsigned planes = 0;
  for (size_t i = 0; i + 16 <= v.size() && planes < 16; i += 4) {
    if (taken[i]) continue;
    float turned[16];
    for (int a = 0; a < 16; ++a) turned[a] = v[i + a % 4 * 4 + a / 4];
    for (const auto& e : eyes) {
      const bool rows = four_planes(&v[i], e);
      if (!rows && !four_planes(turned, e)) continue;
      report("planes", i, !rows, 16);
      ++planes;
      break;
    }
  }
  unsigned positions = 0;
  for (size_t i = 0; i + 3 <= v.size() && positions < 8; i += 4) {
    if (taken[i] || !finite(&v[i], 3)) continue;
    for (const auto& e : eyes) {
      if (std::abs(e[0]) + std::abs(e[1]) + std::abs(e[2]) < 1e-2) continue;  // a camera at the origin tells nothing
      double off = 0;
      for (int k = 0; k < 3; ++k) off = std::max(off, std::abs(v[i + k] - e[k]));
      if (off > slack(e)) continue;
      report("eye", i, false, 3);
      ++positions;
      break;
    }
  }
  return text;
}
}  // namespace anvil12::shapes
