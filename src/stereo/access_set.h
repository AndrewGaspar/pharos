#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace aco {

// What a stretch of the frame did with each resource: whether its first access was a write, and whether
// anything wrote it. Enough for the learner (stereo/temporal.cpp), whatever the number of accesses: the
// world has millions a frame (every draw reports all bound views), but far fewer resources.
class AccessSet {
 public:
  struct Entry {
    const void* res = nullptr;
    bool first_write = false, written = false;
  };

  void add(const void* res, bool write) { put({res, write, write}); }

  // `later` ran after everything in here.
  void append(const AccessSet& later) {
    for (const Entry& e : later.slots_)
      if (e.res) put(e);
  }

  template <typename F>
  void each(F f) const {
    for (const Entry& e : slots_)
      if (e.res) f(e);
  }

  size_t size() const { return used_; }

 private:
  static size_t index(const std::vector<Entry>& s, const void* res) {
    size_t i = size_t((uint64_t(reinterpret_cast<uintptr_t>(res)) * 0x9E3779B97F4A7C15ull) >> 32) & (s.size() - 1);
    while (s[i].res && s[i].res != res) i = (i + 1) & (s.size() - 1);
    return i;
  }

  void put(const Entry& e) {
    if (!e.res) return;
    if ((used_ + 1) * 2 > slots_.size()) grow();
    Entry& have = slots_[index(slots_, e.res)];
    if (have.res) {
      have.written |= e.written;
      return;
    }
    have = e;
    ++used_;
  }

  void grow() {
    std::vector<Entry> bigger(slots_.empty() ? 256 : slots_.size() * 2);
    for (const Entry& e : slots_)
      if (e.res) bigger[index(bigger, e.res)] = e;
    slots_ = std::move(bigger);
  }

  std::vector<Entry> slots_;  // open addressing, a power of two, at most half full
  size_t used_ = 0;
};

}  // namespace aco
