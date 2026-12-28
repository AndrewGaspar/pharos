#pragma once
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ports/anvil12_shapes.h"

// The main camera of the newer Anvil games, and everything in a constant block that is tied to where it stands.
// Plain arithmetic on copied values: no Direct3D, so it can be tested anywhere (docs/ANVIL12_VIEW.md).
namespace anvil12::camera {
using shapes::Vec;

// Where b0/space1 holds the camera, in bytes. The same in Shadows and Black Flag Resynced: their shaders read
// the same rows there up to byte 1472; only the block's length differs.
struct Layout {
  unsigned base = 0, space = 1;
  size_t least = 704, now = 64, before = 128, own = 448, main = 640;
};
inline constexpr Layout layout;

struct Main {
  Vec eye{}, right{};                // this frame
  Vec eye_before{}, right_before{};  // the previous one
  bool known{};
};
// How far apart two positions, or two axes, can be and still count as the same: what 32 bits leave.
double slack(const Vec& eye);
inline constexpr double same_axis = 1e-5;
double apart(const Vec& a, const Vec& b);  // the largest difference in x, y or z
// A b0/space1 block belongs to the main view, or to another one (a shadow map's).
enum class View { none, main, other };
View read(const float* block, size_t count, Main& out);

// Something that has to follow the camera when it moves sideways. `at` counts floats from the block's start.
enum class Kind : uint8_t {
  rows,             // world to anything centred on the camera, a row per vec4: view, view-projection, planes
  columns,          // the same in the other storage order
  place,            // to world: the camera's position in the last column (w, w, w)
  point, opposite,  // the position itself or its negative in xyz; also "place" in the other storage order
  split,            // the position in two vec4s, a coarse part and the rest: the coarse part moves
  unproject,        // clip to world, a row per vec4
  unproject_columns,
};
struct Field {
  uint32_t at;
  Kind kind;
  uint8_t vectors;  // how many vec4s it covers
  bool before;      // the previous frame's camera
};
// Rotations and projections don't depend on the position, so they aren't listed; neither is camera-relative data.
std::vector<Field> find(const float* block, size_t count, const Main& camera);
// The same, only for what starts at one of these vec4s, in rising order. Much quicker for a block with a few listed rows.
std::vector<Field> find(const float* block, size_t count, const Main& camera, const std::vector<uint32_t>& starts);
// Moves each field as if the camera stood `distance` further along its right axis.
void move(float* block, const std::vector<Field>& fields, const Main& camera, double distance);
// Whether a move of `distance` metres can make this of that. Not if either is no ordinary number: a small whole number such as
// a loop's count reads as a float next to 0, and a coordinate next to 0 doesn't come from a game. Nor by any distance: a
// matrix in pixels multiplies it by a few thousand.
inline bool plausible(float before, float after, double distance) {
  const auto ordinary = [](float x) {
    const uint32_t bits = std::bit_cast<uint32_t>(x) & 0x7fffffff;
    return !bits || (bits >= 0x00800000 && bits < 0x7f800000);
  };
  return ordinary(before) && ordinary(after) && std::abs(double(after) - before) <= 1e5 * std::abs(distance);
}
std::string describe(const std::vector<Field>& fields);  // rows@256 point@912...; ' marks the previous camera
}  // namespace anvil12::camera
