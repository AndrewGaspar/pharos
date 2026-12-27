#pragma once
#include <cstddef>
#include <cstdint>

// The parts of NVIDIA's Streamline interface that the probe reads, written from the public headers
// (github.com/NVIDIA-RTX/Streamline, include/sl_struct.h, sl_consts.h, sl_core_types.h, sl_core_api.h).
// The layout is the same in v2.7.30, v2.8.0 and v2.11.1. Read a structure only after checking its type
// (`is`): newer versions add members at the end, so a higher version still has these.
namespace anvil12::sl {
struct Type {
  uint32_t a;
  uint16_t b, c;
  uint8_t d[8];
  bool operator==(const Type&) const = default;
};
struct Base {
  const Base* next;
  Type type;
  size_t version;
};
struct Extent {
  uint32_t top, left, width, height;
};
struct Constants : Base {
  static constexpr Type id{0xdcd35ad7, 0x4e4a, 0x4bad, {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe}};
  float view_to_clip[16], clip_to_view[16], clip_to_lens[16], clip_to_previous[16], previous_to_clip[16];
  float jitter[2], motion_scale[2], pinhole[2];
  float position[3], up[3], right[3], forward[3];
  float near_plane, far_plane, fov, aspect, invalid_motion;
  char depth_inverted, camera_motion, motion_3d, reset, orthographic, dilated, jittered;
};
struct Resource : Base {
  static constexpr Type id{0x3a9d70cf, 0x2418, 0x4b72, {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61}};
  char kind;  // 0 texture, 1 buffer
  void *native, *memory, *view;
  uint32_t state, width, height, format, mips, layers;
  uint64_t va;
  uint32_t flags, usage, reserved;
};
struct Tag : Base {
  static constexpr Type id{0x4c6a5aad, 0xb445, 0x496c, {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53}};
  const Resource* resource;
  uint32_t buffer;
  int32_t lifetime;  // 0 only now, 1 until present, 2 until evaluate
  Extent extent;
};
struct Viewport : Base {
  static constexpr Type id{0x171b6435, 0x9b3c, 0x4fc8, {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4}};
  uint32_t value;
};
struct Token;  // NVIDIA's own object: only passed on
static_assert(sizeof(Base) == 32 && sizeof(Constants) == 456 && sizeof(Resource) == 112 && sizeof(Tag) == 64 &&
              sizeof(Viewport) == 40);

template <class T>
const T* is(const Base* s) {
  return s && s->type == T::id && s->version >= 1 ? static_cast<const T*>(s) : nullptr;
}
// References in NVIDIA's header are pointers here; the result is an enum, 0 for success.
using SetConstants = int(const Constants*, const Token*, const Viewport*);
using SetTag = int(const Viewport*, const Tag*, uint32_t, void* list);
using SetTagForFrame = int(const Token*, const Viewport*, const Tag*, uint32_t, void* list);
using Evaluate = int(uint32_t feature, const Token*, const Base* const* inputs, uint32_t, void* list);
}  // namespace anvil12::sl
