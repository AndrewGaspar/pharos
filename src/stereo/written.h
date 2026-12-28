#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

// What a constant buffer holds, for the effect cameras (camera.cpp). The engine hands its pooled buffers to other shaders'
// constants and other threads' contexts from frame to frame (Origins' main menu: the light tiles and the ambient occlusion's
// capsules swap theirs), so what a context wrote into a buffer some frames ago may be another shader's block by now.
namespace aco {
struct Written {
  std::vector<uint8_t> data;
  bool valid = false;  // false once it was written in a way we don't follow
  uint64_t at = 0;     // when, counted over all contexts
  uint64_t list = 0;   // the command list of its context that wrote it
};

// Which of the two a shader bound now will read: this context's own last write, or the last one of any context (`any` is
// never older). Null: not known. `stale`: this context's own was there, and is not it.
inline const Written* latest(const Written* own, const Written* any, uint64_t list, bool* stale) {
  *stale = false;
  if (own && !own->at) own = nullptr;
  if (own && own->list == list) return own->valid ? own : nullptr;  // written in this very command list
  if (any && any->at > (own ? own->at : 0)) {
    *stale = own && own->valid;
    return any->valid ? any : nullptr;
  }
  return own && own->valid ? own : nullptr;
}

// The number of things a light shader loops over, at byte `at`: false if this can't be its block. A number from another
// block can be a float's bits, a loop of a thousand million turns.
inline bool loop_count_fits(const uint8_t* block, size_t bytes, size_t at, int most, int* count) {
  if (at + sizeof(int) > bytes) return false;
  std::memcpy(count, block + at, sizeof(int));
  return *count >= 0 && *count <= most;
}
}  // namespace aco
