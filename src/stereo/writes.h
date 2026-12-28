#pragma once
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "stereo/written.h"

// The bookkeeping around written.h, for camera.cpp's contexts and for writes_test.cpp's threads: no D3D in here.
//
// Locks: a context's Shadows are guarded by its owner's mutex (CamCtx::mutex). A shard's mutex is only held inside these
// functions, and nothing in there takes another lock but the caller's log. `created` takes a shard's mutex alone. So a
// buffer may be created with any lock held, a context's own included, and no order between locks can come of it.
namespace aco {
struct Shadows {
  int by = 0;  // which context
  std::unordered_map<const void*, Written> own;  // its last write of each buffer. Never erased: `created` outdates them
  uint64_t list = 1;   // counts its command lists; the immediate context's counts Presents (and so the right eye's replays)
  bool wrote = false;  // a buffer we follow, in this list
  std::vector<std::pair<const void*, Write>> uses;  // writes this list reads that aren't its own
};

class Writes {
 public:
  static constexpr int kContexts = 64;
  std::atomic<int> immediate{-1};  // the immediate context's `by`

  // This context has just written the buffer; `valid`: s.data holds all of it. `replay`: the right eye's replay makes the
  // frame's writes once more: for its own binds, not newer than what other contexts have recorded for the next frame.
  void write(Shadows& c, const void* buffer, Written& s, bool valid, bool replay) {
    const uint64_t before = s.at;
    s.valid = valid, s.list = c.list, s.by = c.by;
    c.wrote = true;
    if (replay && before) return;
    Shard& shard = of(buffer);
    std::lock_guard lock(shard.mutex);
    LastWritten& last = shard.map[buffer];
    if (!valid && before < last.born) s.data.clear();  // an older buffer's
    s.at = tick();
    last.note(s);
  }

  // Written in a way we don't follow.
  void write_unfollowed(Shadows& c, const void* buffer, bool replay) {
    auto it = c.own.find(buffer);
    Written none;
    write(c, buffer, it != c.own.end() ? it->second : none, false, replay);
  }

  // A new buffer, before anyone else has it: what is known of an older one at its address is void.
  void created(const void* buffer, const void* data, size_t size) {
    Written first;
    if (data) {
      first.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
      first.valid = true;
    }
    Shard& shard = of(buffer);
    std::lock_guard lock(shard.mutex);
    auto it = shard.map.find(buffer);
    if (it == shard.map.end()) {
      if (!data) return;  // every write is noted here: no context has one either
      it = shard.map.try_emplace(buffer).first;
    }
    it->second = {};
    it->second.born = tick();
    reused_.store(it->second.born, std::memory_order_relaxed);  // whoever gets the buffer sees this
    if (data) first.at = tick(), it->second.note(first);
  }

  // What this context reads in the buffer from here on, or null: `own`, or a copy of another context's write in `other`.
  // `own` becomes null if it was an older buffer's. The result lives as long as the context's lock is held.
  // `check(write, last)`: the immediate context takes a write that isn't its own list's.
  template <class Check>
  const Written* read(Shadows& c, const void* buffer, const Written*& own, Written* other, bool* stale, bool replay, Check check) {
    const bool imm = c.by == immediate.load(std::memory_order_relaxed);
    *stale = false;
    // Written in this list: that. The immediate context's own write is only sure to be there still in a replay, which runs
    // nothing else. No look at the shard as long as no address was used again since.
    const bool here = (!imm || replay) && own && own->at && own->list == c.list;
    if (here && own->at > reused_.load(std::memory_order_relaxed)) return own->valid ? own : nullptr;
    Shard& shard = of(buffer);
    std::lock_guard lock(shard.mutex);
    auto it = shard.map.find(buffer);
    const LastWritten* any = it != shard.map.end() ? &it->second : nullptr;
    if (own && any && own->at < any->born)
      own = nullptr;
    else if (here)
      return own->valid ? own : nullptr;
    const auto run = [this](const Write& w) { return ran(w); };
    const Written* w = imm ? latest_now(own, any, run, stale) : latest(own, any, c.list, stale);
    if (!w) return nullptr;
    if (imm)
      check(*w, any);
    else
      c.uses.push_back({buffer, *w});
    if (w == own) return own;
    *other = *w;
    return other;
  }

  // The buffer's writes, for a look at one of a list's `uses` when that list runs.
  template <class Check>
  void look(const void* buffer, Check check) {
    Shard& shard = of(buffer);
    std::lock_guard lock(shard.mutex);
    auto it = shard.map.find(buffer);
    check(it != shard.map.end() ? &it->second : nullptr);
  }

  // A context's list runs now, on the immediate context.
  void run(int by, uint64_t list) {
    Ran& r = ran_[by][list % 64];
    r.at.store(tick(), std::memory_order_relaxed);
    r.list.store(list, std::memory_order_release);
  }
  // When a write's list ran; 0: not yet.
  uint64_t ran(const Write& w) const {
    if (w.by < 0 || w.by == immediate.load(std::memory_order_relaxed)) return w.at;
    const Ran& r = ran_[w.by][w.list % 64];
    const uint64_t list = r.list.load(std::memory_order_acquire);
    return list == w.list ? r.at.load(std::memory_order_relaxed) : list > w.list ? 1 : 0;
  }

 private:
  struct Shard {  // several, because every recording thread writes hundreds of buffers a frame
    std::mutex mutex;
    std::unordered_map<const void*, LastWritten> map;
  } shards_[16];
  struct Ran {
    std::atomic<uint64_t> list{0}, at{0};
  } ran_[kContexts][64];  // each context's latest lists that ran, and when
  std::atomic<uint64_t> clock_{0}, reused_{0};

  uint64_t tick() { return ++clock_; }
  Shard& of(const void* buffer) { return shards_[(reinterpret_cast<uintptr_t>(buffer) * 0x9E3779B97F4A7C15ull) >> 60]; }
};
}  // namespace aco
