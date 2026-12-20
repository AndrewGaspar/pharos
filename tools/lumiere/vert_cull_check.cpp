// Offline check of src/ports/anvil11_vert_cull.h on captured Unity culling dispatches
// (docs/LUMIERE.md, "Vert+", "Culling"). Input on stdin, from tools/lumiere/vert_cull_check.py:
// records of int32 flags (1: b7 present, 2: b8 present, 4: the capture already has the correction,
// 8: the capture's b2 is native and is widened here by zoom for the comparison),
// float32 zoom (the k the run applied to b2, 1 when Vert+ was off), then b2 (608 bytes), b7 (272)
// and b8 (560) as captured.
//
// For each main-camera dispatch it widens b7 and b8 (unless the capture already did) and compares
// them with the co-bound b2, which Lumière widened: the planes' screen edges in render pixels
// (0: the culling frustum ends at the display's edge) and b7's clip rows against b2's
// view-projection rows. Without the correction the native b8 x planes end k-dependent pixels inside
// (64 px at 1280x800, k = 0.9).
//
//   g++ -std=c++20 -O2 -Isrc tools/lumiere/vert_cull_check.cpp -o build/vert_cull_check
#include "ports/anvil11_vert_cull.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace anvil11::vert_cull;
using V3 = std::array<double, 3>;

namespace {
struct B2 {
  std::array<Row, 38> r;
};
static_assert(sizeof(B2) == 608);

double dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3 xyz(const Row& r) { return {r[0], r[1], r[2]}; }

// Where a plane through the eye crosses the screen's middle line, in render pixels outside the
// edge (negative: inside). axis 0: x (rows 6 and 14), 1: y (rows 7 and 15).
double edge_px(const B2& cam, const Row& plane, int axis, double size) {
  const V3 n = xyz(plane), side = xyz(cam.r[6 + axis]), back = xyz(cam.r[8]);
  const double ns = dot(n, side);
  if (std::fabs(ns) < 1e-9) return NAN;
  const double t = dot(n, back) / ns;  // v = -back + t side lies in the plane
  V3 v;
  for (int i = 0; i < 3; ++i) v[i] = -back[i] + t * side[i];
  const double clip = dot(xyz(cam.r[14 + axis]), v), w = dot(xyz(cam.r[17]), v);
  if (!(w > 0)) return NAN;
  return (std::fabs(clip / w) - 1) * size / 2;
}

struct Stats {
  int n = 0;
  double worst = 0;
  void add(double v) {
    ++n;
    if (!std::isfinite(v) || std::fabs(v) > std::fabs(worst)) worst = std::isfinite(v) ? v : INFINITY;
  }
};
}  // namespace

// The co-bound b2 is a perspective world camera (not the synthetic HUD camera at the origin).
bool perspective_world(const B2& cam) {
  return cam.r[13] == Row{0, 0, -1, 0} && !(cam.r[0][0] == 0 && cam.r[0][1] == 0 && cam.r[0][2] == 0);
}

int main() {
  std::map<std::string, int> results;
  Stats before_x, before_y, after_x, after_y, hzb_rel, hzb_before;
  int dispatches = 0;
  for (;;) {
    int32_t flags;
    float zoom;
    B2 cam;
    Hzb hzb;
    Frustum fr;
    if (fread(&flags, 4, 1, stdin) != 1) break;
    if (fread(&zoom, 4, 1, stdin) != 1 || fread(&cam, sizeof cam, 1, stdin) != 1 ||
        fread(&hzb, sizeof hzb, 1, stdin) != 1 || fread(&fr, sizeof fr, 1, stdin) != 1) {
      fprintf(stderr, "short record\n");
      return 2;
    }
    ++dispatches;
    const double w = 1.0 / cam.r[32][0], h = 1.0 / cam.r[32][1];
    const double aspect = w / h;
    const bool done = flags & 4, world = perspective_world(cam);
    // SR's jitter (anvil11_sr.cpp, offset_clip) is in b2 only: take it out of the view-projection rows
    // for the comparison (projection row 10 / 11 .z = -jitter in clip units).
    if (world)
      for (int j = 0; j < 4; ++j) {
        cam.r[14][j] += cam.r[10][2] * cam.r[17][j];
        cam.r[15][j] += cam.r[11][2] * cam.r[17][j];
      }
    // flag 8: the capture's b2 is native (Vert+ was off); compare with it widened as Lumière would.
    if ((flags & 8) && world)
      for (int j = 0; j < 4; ++j) {
        cam.r[14][j] *= zoom;
        cam.r[15][j] *= zoom;
      }
    if (flags & 2) {
      const Frustum native = fr;
      const Result r = done ? Result::unchanged : widen_frustum(fr, aspect, zoom);
      // The main camera: the co-bound b2's eye and back vector.
      bool main = world && fr.count == 6 && !fr.anti_count && std::fabs(dot(xyz(fr.back), xyz(cam.r[8])) - 1) < 1e-4;
      for (int i = 0; i < 3; ++i) main = main && std::fabs(fr.eye[i] - cam.r[0][i]) < 1e-2;
      ++results[std::string("b8 ") + (main ? "main camera: " : "other camera: ") +
                (r == Result::widened ? "widened" : r == Result::not_camera ? "rejected" : "unchanged")];
      if (main) {
        for (int i = 1; i <= 2; ++i) {
          before_x.add(edge_px(cam, native.planes[i], 0, w));
          after_x.add(edge_px(cam, fr.planes[i], 0, w));
        }
        for (int i = 3; i <= 4; ++i) {
          before_y.add(edge_px(cam, native.planes[i], 1, h));
          after_y.add(edge_px(cam, fr.planes[i], 1, h));
        }
      }
    }
    if (flags & 1) {
      const Hzb native = hzb;
      const Result r = done ? Result::unchanged : widen_hzb(hzb, aspect, zoom);
      const double wl = std::sqrt(dot(xyz(cam.r[17]), xyz(cam.r[17])));
      const bool main = world && std::fabs(dot(xyz(hzb.rows[4]), xyz(cam.r[17])) / wl - 1) < 1e-4 &&
                        std::fabs(hzb.rows[4][3] - cam.r[17][3]) < 1e-2f * std::max(1.0f, std::fabs(cam.r[17][3]));
      ++results[std::string("b7 ") + (main ? "main camera: " : "other camera: ") +
                (r == Result::widened ? "widened" : r == Result::not_camera ? "rejected" : "unchanged")];
      if (main) {
        // Relative difference of b7's clip rows from b2's view-projection rows 14 and 15.
        for (int row = 1; row <= 2; ++row) {
          double num = 0, den = 0, num0 = 0;
          for (int j = 0; j < 4; ++j) {
            num += std::pow(hzb.rows[row][j] - cam.r[13 + row][j], 2);
            num0 += std::pow(native.rows[row][j] - cam.r[13 + row][j], 2);
            den += std::pow(cam.r[13 + row][j], 2);
          }
          hzb_rel.add(std::sqrt(num / den));
          hzb_before.add(std::sqrt(num0 / den));
        }
      }
    }
  }
  printf("dispatches %d\n", dispatches);
  for (auto& [k, v] : results) printf("  %s: %d\n", k.c_str(), v);
  printf("main-camera b8 x planes: %d, screen edge before %.3f px, after %.4f px (worst, + outside)\n", before_x.n,
         before_x.worst, after_x.worst);
  printf("main-camera b8 y planes: %d, screen edge before %.3f px, after %.4f px\n", before_y.n, before_y.worst,
         after_y.worst);
  printf("main-camera b7 clip rows: %d, relative difference from b2 before %.3g, after %.3g\n", hzb_rel.n,
         hzb_before.worst, hzb_rel.worst);
  return 0;
}
