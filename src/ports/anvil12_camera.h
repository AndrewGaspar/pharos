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
  size_t least = 704, now = 64, before = 128, own = 448, main = 640;  // main: the main view's, in every view's block, as `before` is
};
inline constexpr Layout layout;

struct Main {
  Vec eye{}, right{};                // this frame
  Vec eye_before{}, right_before{};  // the previous one
  bool known{};
  // Of the projection the picture is drawn with: clip x = across * view x; clip z = deep * view z + near_by, with clip w = -view z.
  double across{}, deep{}, near_by{};
  double tall{};           // clip y = tall * view y
  bool other_depth{};      // read() has refused it for its depth alone: it has the picture's shape
  double across_before{};  // the lens that the block names for the frame before: another one while the game zooms, and while its map is open over a world that stands still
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
  clip,             // the first row of a matrix to clip space, whatever it comes from: an object, or the world. Not found by value
  relative,         // one row of a matrix that takes a place relative to the camera, which stays where the matrix was made for. Not found by value
  places,           // places relative to the camera in xyz, one per vec4, whose w stays: a light and its reach. Not found by value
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
// A matrix to clip space, a row per vec4, starts at this float. It may carry an object, whose place the camera's can't be told from:
// only the caller knows that it is one. no: not all numbers, or no perspective (then a step moves it by something else).
// other_depth: moved all the same, but its depth isn't the main projection's, so its width may not be either.
enum class Clip { no, other_depth, yes };
Clip clip_at(const float* matrix, const Main& camera);
// Whether a row can be one of such a matrix: four ordinary numbers. A place in the block that isn't used can hold anything.
bool relative_at(const float* row);
// Whether a row can hold a place and something beside it: three ordinary numbers and a fourth that isn't 0, as in a list's unused rows.
bool place_at(const float* row);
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
