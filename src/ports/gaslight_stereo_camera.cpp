#include "ports/gaslight_stereo_camera.h"

#include <algorithm>
#include <cmath>

namespace gaslight_stereo {
namespace {

using Row = Camera::value_type;
using Matrix = std::array<Row, 4>;

constexpr unsigned kEye = 0;
constexpr unsigned kViewToWorld = 2;
constexpr unsigned kWorldToView = 6;
constexpr unsigned kProjection = 10;
constexpr unsigned kViewProjection = 14;
constexpr unsigned kRelativeViewProjection = 18;
constexpr unsigned kRelativeEye = 22;
constexpr unsigned kInverseProjection = 23;
constexpr unsigned kInverseViewProjection = 27;
constexpr unsigned kInverseSize = 32;
constexpr unsigned kClipToUv = 33;
constexpr Matrix kIdentity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};

Matrix load(const Camera& camera, unsigned row) {
  Matrix result;
  std::copy_n(camera.begin() + row, result.size(), result.begin());
  return result;
}

void store(Camera& camera, unsigned row, const Matrix& value) {
  std::copy(value.begin(), value.end(), camera.begin() + row);
}

bool near(float actual, double expected, double tolerance) {
  return std::isfinite(actual) && std::isfinite(expected) && std::abs(actual - expected) <= tolerance;
}

bool near_row(const Row& actual, const Row& expected, double tolerance) {
  for (unsigned i = 0; i < actual.size(); ++i)
    if (!near(actual[i], expected[i], tolerance)) return false;
  return true;
}

Matrix without_translation(Matrix world_to_view) {
  for (unsigned i = 0; i < 3; ++i) world_to_view[i][3] = 0;
  return world_to_view;
}

// Accumulate in double so a world-space translation and its inverse can be compared without the
// test depending on compiler FMA contraction. Tolerate the rounding in the game's float matrices.
bool product_matches(const Matrix& a, const Matrix& b, const Matrix& expected) {
  for (unsigned i = 0; i < 4; ++i) {
    for (unsigned j = 0; j < 4; ++j) {
      double sum = 0, bound = 0;
      for (unsigned k = 0; k < 4; ++k) {
        const double term = double(a[i][k]) * b[k][j];
        sum += term;
        bound += std::abs(term);
      }
      if (!near(expected[i][j], sum, 5e-4 + 4e-6 * bound)) return false;
    }
  }
  return true;
}

bool rigid(const Matrix& m) {
  if (!near_row(m[3], kIdentity[3], 1e-5)) return false;
  const Row cross{m[0][1] * m[1][2] - m[0][2] * m[1][1], m[0][2] * m[1][0] - m[0][0] * m[1][2],
                  m[0][0] * m[1][1] - m[0][1] * m[1][0], 0};
  if (!near_row(cross, {m[2][0], m[2][1], m[2][2], 0}, 1e-4)) return false;
  for (unsigned i = 0; i < 3; ++i) {
    for (unsigned j = i; j < 3; ++j) {
      double dot = 0;
      for (unsigned k = 0; k < 3; ++k) dot += double(m[i][k]) * m[j][k];
      if (!near(float(dot), i == j ? 1.0 : 0.0, 1e-4)) return false;
    }
  }
  return true;
}

}  // namespace

bool reproject(Camera& camera, unsigned width, unsigned height, float eye_offset, float convergence) {
  if (!width || !height || !std::isfinite(eye_offset) || std::abs(eye_offset) > 1 ||
      !std::isfinite(convergence) || (convergence != 0 && convergence < 0.1f) ||
      !near(camera[kInverseSize][0], 1.0 / width, 1e-3 / width) ||
      !near(camera[kInverseSize][1], 1.0 / height, 1e-3 / height) ||
      !near_row(camera[kClipToUv], {0.5f, -0.5f, 0.5f, 0.5f}, 1e-5))
    return false;

  auto view_to_world = load(camera, kViewToWorld);
  auto world_to_view = load(camera, kWorldToView);
  auto projection = load(camera, kProjection);
  auto inverse_projection = load(camera, kInverseProjection);
  auto view_projection = load(camera, kViewProjection);
  auto relative_view_projection = load(camera, kRelativeViewProjection);
  auto inverse_view_projection = load(camera, kInverseViewProjection);
  // The closed-form offset assumes a perspective camera that looks down -Z, without skew.
  // Native projection jitter in the third column is allowed and left in the matrix.
  if (!rigid(view_to_world) || !rigid(world_to_view) ||
      !near_row(projection[3], {0, 0, -1, 0}, 1e-6) ||
      !near_row({projection[0][1], projection[0][3], projection[1][0], projection[1][3]}, {}, 1e-6) ||
      !near(projection[2][0], 0, 1e-6) || !near(projection[2][1], 0, 1e-6) ||
      !(projection[0][0] > 0 && projection[0][0] < 100 && projection[1][1] > 0 && projection[1][1] < 100) ||
      !product_matches(view_to_world, world_to_view, kIdentity) ||
      !product_matches(projection, inverse_projection, kIdentity) ||
      !product_matches(projection, world_to_view, view_projection) ||
      !product_matches(projection, without_translation(world_to_view), relative_view_projection) ||
      !product_matches(view_to_world, inverse_projection, inverse_view_projection))
    return false;

  for (unsigned i = 0; i < 3; ++i) {
    const float origin = view_to_world[i][3];
    if (!near(camera[kEye][i], origin, 1e-3) || !near(camera[kRelativeEye][i], origin, 1e-3))
      return false;
  }
  if (eye_offset == 0) return true;  // The zero-separation control must leave every byte intact.

  const float clip_offset = projection[0][0] * eye_offset;
  const float clip_shift = convergence == 0 ? 0 : clip_offset / convergence;
  for (unsigned i = 0; i < 4; ++i) {
    // V' = T(-eye_offset) * V; V'^-1 = V^-1 * T(eye_offset).
    world_to_view[0][i] -= eye_offset * world_to_view[3][i];
    view_to_world[i][3] += eye_offset * view_to_world[i][0];
    // P' = J * P, with x_clip' = x_clip + clip_shift * w_clip.
    projection[0][i] += clip_shift * projection[3][i];
    // Apply the deltas to the stored matrices to keep the game's exact Y and depth transforms.
    view_projection[0][i] += clip_shift * view_projection[3][i] - clip_offset * world_to_view[3][i];
    relative_view_projection[0][i] += clip_shift * relative_view_projection[3][i];
    for (unsigned j = 0; j < 4; ++j)
      inverse_view_projection[i][j] += eye_offset * view_to_world[i][0] * inverse_projection[3][j];
    inverse_view_projection[i][3] -= clip_shift * inverse_view_projection[i][0];
  }
  for (unsigned i = 0; i < 4; ++i) inverse_projection[i][3] -= clip_shift * inverse_projection[i][0];

  if (!product_matches(view_to_world, world_to_view, kIdentity) ||
      !product_matches(projection, inverse_projection, kIdentity) ||
      !product_matches(projection, world_to_view, view_projection) ||
      !product_matches(projection, without_translation(world_to_view), relative_view_projection) ||
      !product_matches(view_to_world, inverse_projection, inverse_view_projection))
    return false;

  for (unsigned i = 0; i < 3; ++i)
    camera[kEye][i] = camera[kRelativeEye][i] = view_to_world[i][3];
  store(camera, kViewToWorld, view_to_world);
  store(camera, kWorldToView, world_to_view);
  store(camera, kProjection, projection);
  store(camera, kViewProjection, view_projection);
  store(camera, kRelativeViewProjection, relative_view_projection);
  store(camera, kInverseProjection, inverse_projection);
  store(camera, kInverseViewProjection, inverse_view_projection);
  return true;
}

}  // namespace gaslight_stereo
