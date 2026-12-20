#pragma once

// Vert+ for Unity's GPU visibility (docs/LUMIERE.md, "Vert+": "Culling"). Vert+ widens the main
// camera by scaling clip x and y by k in the b2 camera buffer (anvil11_sr.cpp). Unity's GPU culling
// does not read b2's projection: its instance and triangle culling shaders test bounding boxes
// against frustum planes in their own constant buffer (b8, 560 bytes), and the hierarchical-depth
// occlusion test projects the boxes with its own view-projection (b7, 272 bytes) into a depth
// pyramid that was built from the depth drawn with the widened b2 camera. Left as the game wrote
// them, both describe the native (narrower) camera: objects in the widened margins are culled, and
// the occlusion test samples the pyramid at the wrong place. These functions widen the two buffers
// the same way b2 is widened, after checking their contents are the main perspective camera's
// (static: shader disassembly of r116/r119; live: r116, r119 constant buffer captures).
//
// b8 (the culling shaders' cb8, 35 rows): 0 the eye, 1 the camera's back vector (unit), 2..17 up to
// 16 planes (normal outward, unit; a box is culled when it lies wholly on a plane's positive side),
// 18..33 up to 16 "anti" planes, 34 (uint count, uint anti count, float, uint flags). The main
// camera has 6 planes: near, the two x planes, the two y planes, far, and no anti planes.
// b7 (cb7, 17 rows): 1..4 the world -> clip rows x, y, depth, w; 5 the pyramid's size and mips.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace anvil11::vert_cull {

constexpr unsigned kFrustumBytes = 560, kHzbBytes = 272;
// Frustum::flags: 16 tests the planes, 4 the occlusion (the shaders' `and cb8[34].w`).
constexpr uint32_t kFlagPlanes = 16, kFlagOcclusion = 4;

using Row = std::array<float, 4>;
struct Frustum {
  Row eye, back;
  std::array<Row, 16> planes, anti;
  uint32_t count, anti_count;
  float min_area;
  uint32_t flags;
};
static_assert(sizeof(Frustum) == kFrustumBytes);
struct Hzb {
  std::array<Row, 17> rows;
};
static_assert(sizeof(Hzb) == kHzbBytes);

enum class Result { widened, not_camera, unchanged };

namespace detail {
using V3 = std::array<double, 3>;
inline V3 xyz(const Row& r) { return {r[0], r[1], r[2]}; }
inline double dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline double len(const V3& a) { return std::sqrt(dot(a, a)); }
inline bool finite(const Row& r) {
  for (float v : r)
    if (!std::isfinite(v)) return false;
  return true;
}
inline bool unit(const V3& a, double tol = 1e-3) { return std::fabs(len(a) - 1) < tol; }
inline bool near_ratio(double a, double b, double rel) { return a > 0 && b > 0 && std::fabs(a / b - 1) < rel; }

// The x or y planes of a perspective frustum: P ~ W + X and Q ~ W - X, both normalised, where W
// (clip w) has the normal `back` and X is the clip axis. Their components across `back` cancel in
// W, so W ~ P/a + Q/b and X ~ P/a - Q/b with a, b those components' lengths. This holds for
// off-centre (jittered) frusta too. The slope is the projection scale of that axis.
struct Pair {
  double a = 0, b = 0, slope = 0;
  V3 across{};  // P's component across back, unit
};
inline bool pair(const Row& p, const Row& q, const V3& back, Pair& out) {
  const V3 np = xyz(p), nq = xyz(q);
  if (!unit(np) || !unit(nq)) return false;
  const double bp = dot(np, back), bq = dot(nq, back);
  if (!(bp > 0.01 && bp < 0.999 && bq > 0.01 && bq < 0.999)) return false;
  const V3 xp{np[0] - bp * back[0], np[1] - bp * back[1], np[2] - bp * back[2]};
  const V3 xq{nq[0] - bq * back[0], nq[1] - bq * back[1], nq[2] - bq * back[2]};
  out.a = len(xp);
  out.b = len(xq);
  if (!(out.a > 1e-3 && out.b > 1e-3)) return false;
  if (dot(xp, xq) / (out.a * out.b) > -0.9999) return false;  // not the two sides of one axis
  out.slope = 0.5 * (out.a / bp + out.b / bq);
  out.across = {xp[0] / out.a, xp[1] / out.a, xp[2] / out.a};
  return true;
}
// P' ~ W + kX, Q' ~ W - kX, normalised.
inline bool widen_pair(Row& p, Row& q, const Pair& s, double k) {
  std::array<double, 4> wp{}, wq{};
  for (int i = 0; i < 4; ++i) {
    const double up = p[i] / s.a, uq = q[i] / s.b;
    wp[i] = (1 + k) * up + (1 - k) * uq;
    wq[i] = (1 - k) * up + (1 + k) * uq;
  }
  const double lp = std::sqrt(wp[0] * wp[0] + wp[1] * wp[1] + wp[2] * wp[2]);
  const double lq = std::sqrt(wq[0] * wq[0] + wq[1] * wq[1] + wq[2] * wq[2]);
  if (!(lp > 1e-6 && lq > 1e-6)) return false;
  Row rp, rq;
  for (int i = 0; i < 4; ++i) {
    rp[i] = float(wp[i] / lp);
    rq[i] = float(wq[i] / lq);
  }
  if (!finite(rp) || !finite(rq)) return false;
  p = rp;
  q = rq;
  return true;
}
}  // namespace detail

// aspect: the scene's width / height (the main camera's projection y scale / x scale); k: the
// Vert+ zoom b2 gets (aspect / min aspect, < 1). Only the main perspective camera's planes change:
// any other camera (shadow cascades: orthographic, with anti planes; cameras of another shape;
// the synthetic HUD camera at the origin, r116) is left as it is.
inline Result widen_frustum(Frustum& f, double aspect, double k) {
  using namespace detail;
  if (!(k > 0.2 && k < 0.9999) || !(aspect > 0.1 && aspect < 10)) return Result::unchanged;
  if (f.count != 6 || f.anti_count != 0) return Result::not_camera;
  if (!finite(f.eye) || !finite(f.back)) return Result::not_camera;
  // The synthetic HUD camera sits at the world origin; Vert+ leaves its b2 alone (flat_hud_camera).
  if (f.eye[0] == 0 && f.eye[1] == 0 && f.eye[2] == 0) return Result::not_camera;
  for (uint32_t i = 0; i < 6; ++i)
    if (!finite(f.planes[i])) return Result::not_camera;
  const V3 back = xyz(f.back);
  if (!unit(back)) return Result::not_camera;
  // Near and far: normals along back and against it.
  if (dot(xyz(f.planes[0]), back) < 0.9999 || dot(xyz(f.planes[5]), back) > -0.9999) return Result::not_camera;
  Pair x, y;
  if (!pair(f.planes[1], f.planes[2], back, x) || !pair(f.planes[3], f.planes[4], back, y))
    return Result::not_camera;
  if (std::fabs(dot(x.across, y.across)) > 1e-3) return Result::not_camera;
  // The x planes are the main camera's: y scale / x scale = the scene's aspect.
  if (!near_ratio(y.slope / x.slope, aspect, 5e-3)) return Result::not_camera;
  Frustum out = f;
  if (!widen_pair(out.planes[1], out.planes[2], x, k) || !widen_pair(out.planes[3], out.planes[4], y, k))
    return Result::not_camera;
  f = out;
  return Result::widened;
}

// The occlusion test's view-projection: rows 1 (x) and 2 (y) scale by k, as b2's do.
inline Result widen_hzb(Hzb& h, double aspect, double k) {
  using namespace detail;
  if (!(k > 0.2 && k < 0.9999) || !(aspect > 0.1 && aspect < 10)) return Result::unchanged;
  for (int i = 1; i <= 5; ++i)
    if (!finite(h.rows[i])) return Result::not_camera;
  const V3 x = xyz(h.rows[1]), y = xyz(h.rows[2]), z = xyz(h.rows[3]), w = xyz(h.rows[4]);
  if (!unit(w)) return Result::not_camera;  // perspective: clip w is the distance along the view axis
  if (h.rows[4][3] == 0) return Result::not_camera;  // an eye at the origin: the synthetic HUD camera
  const double sx = len(x), sy = len(y);
  if (!(sx > 1e-3 && sy > 1e-3) || len(z) < 1e-3) return Result::not_camera;
  // The axes are perpendicular (a jittered projection leans x and y a little toward w).
  if (std::fabs(dot(x, y)) / (sx * sy) > 1e-3 || std::fabs(dot(x, w)) / sx > 1e-2 || std::fabs(dot(y, w)) / sy > 1e-2)
    return Result::not_camera;
  if (dot(z, w) / len(z) < 0.9999) return Result::not_camera;  // the depth row lies along w
  if (!near_ratio(sy / sx, aspect, 5e-3)) return Result::not_camera;
  // The pyramid's size: positive and whole.
  const Row& size = h.rows[5];
  if (!(size[0] >= 1 && size[0] <= 16384 && size[1] >= 1 && size[1] <= 16384) || size[0] != std::floor(size[0]) ||
      size[1] != std::floor(size[1]))
    return Result::not_camera;
  const float kf = float(k);  // as b2's rows are scaled
  for (int j = 0; j < 4; ++j) {
    h.rows[1][j] *= kf;
    h.rows[2][j] *= kf;
  }
  return Result::widened;
}

}  // namespace anvil11::vert_cull
