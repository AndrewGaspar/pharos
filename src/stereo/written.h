#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

// What a constant buffer holds, for the cameras (camera.cpp). The engine hands its pooled buffers to other shaders'
// constants and other threads' contexts from frame to frame (Origins' main menu: the light tiles and the ambient occlusion's
// capsules swap theirs), so what a context wrote into a buffer some frames ago may be another shader's block by now.
//
// `latest` answers when a buffer is bound, which is while its command list is being recorded. It takes the order in which
// the writes were recorded for the order in which the GPU gets them. That holds within a list, and between lists that run
// in the order they were recorded in. A list recorded early and run late breaks it, and nobody can know at the bind. `held`
// knows, by the order the lists did run in: the immediate context asks it at the bind, a list is checked when it runs.
namespace aco {
struct Write {
  uint64_t at = 0;    // when it was recorded, counted over all contexts
  uint64_t list = 0;  // the command list of its context that made it
  int by = -1;        // the context; -1: the buffer's creation
};
struct Written : Write {
  std::vector<uint8_t> data;
  bool valid = false;  // false once it was written in a way we don't follow
};
// A buffer's newest write over all contexts, and the ones before it.
struct LastWritten : Written {
  Write recent[4];
  uint64_t born = 0;  // when the buffer was created: writes before that were into another one at its address
  void note(const Written& w) {
    recent[next++ % 4] = w;
    if (at > w.at) return;  // another context's, made since
    if (w.valid) data = w.data;  // the space stays
    valid = w.valid;
    static_cast<Write&>(*this) = w;
  }

 private:
  unsigned next = 0;
};

// Which of the two a shader bound now will read: this context's own last write, or the last one of any context (`any` is
// never older). Null: not known. `stale`: this context's own was there, and is not it.
inline const Written* latest(const Written* own, const Written* any, uint64_t list, bool* stale) {
  *stale = false;
  if (own && !own->at) own = nullptr;
  if (own && own->list == list) return own->valid ? own : nullptr;  // written in this very command list
  if (any && any->at > (own ? own->at : 0)) {
    *stale = own != nullptr;
    return any->valid ? any : nullptr;
  }
  return own && own->valid ? own : nullptr;
}

// The write that the GPU has in the buffer by now (its `at`; 0: not known). `run`: when a write's list ran, on the same
// clock (0: not yet; the immediate context's and the creation's: when they were made).
template <class Run>
uint64_t held(const LastWritten& b, Run run) {
  uint64_t at = 0, when = 0;
  for (const Write& w : b.recent)
    if (const uint64_t r = w.at ? run(w) : 0; r > when || (r && r == when && w.at > at)) when = r, at = w.at;
  return at;
}

// `latest` for the immediate context, which reads now: its own write is there until a newer one's list has run.
template <class Run>
const Written* latest_now(const Written* own, const LastWritten* any, Run run, bool* stale) {
  const Written* w = latest(own, any, 0, stale);
  if (!*stale || own->at != held(*any, run)) return w;
  *stale = false;
  return own->valid ? own : nullptr;
}

// The number of things a light shader loops over, at byte `at`: false if this can't be its block. A number from another
// block can be a float's bits, a loop of a thousand million turns.
inline bool loop_count_fits(const uint8_t* block, size_t bytes, size_t at, int most, int* count) {
  if (at + sizeof(int) > bytes) return false;
  std::memcpy(count, block + at, sizeof(int));
  return *count >= 0 && *count <= most;
}
}  // namespace aco
