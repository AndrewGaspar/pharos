#pragma once
// Lab only: where a frame's time goes. [debug] timing=1 times each cause, 2 only the frame, the CPU and the GPU
// (to see what the timers themselves cost), 0 nothing. Read again every second.
#include <d3d12.h>

#include <atomic>
#include <mutex>

namespace bifrost::timing {
enum class Site : unsigned {
  // Whole hooks, with the right eye's half and everything below in them.
  tables, draws, copies, views, dispatches, barriers,
  // Causes inside them.
  state, dispatch_state, twins, constants,
  // Once or a few times per frame.
  execute, prepare, submit, dlss_left, dlss_right, present, pack, pack_wait, flip,
  count
};
enum class Lock : unsigned { descriptors, addresses, uploads, count };

extern std::atomic<int> level;
inline bool on() { return level.load(std::memory_order_relaxed) == 1; }
inline UINT64 ticks() { return __builtin_ia32_rdtsc(); }
void add(Site site, UINT64 took);
void waited(Lock lock, UINT64 took);
void held(Lock lock, UINT64 took);
bool enter(Site site);  // false inside a scope of the same site on this thread
void leave(Site site);

class Scope {
 public:
  explicit Scope(Site s) : site(s) {
    if (on() && enter(s)) start = ticks();
  }
  ~Scope() {
    if (!start) return;
    add(site, ticks() - start);
    leave(site);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  const Site site;
  UINT64 start{};
};

// A std::mutex that notes how long threads wait for it and how long it is held.
class Mutex {
 public:
  explicit Mutex(Lock l) : id(l) {}
  void lock() {
    if (!on()) {
      mutex.lock();
      since = 0;
      return;
    }
    const auto start = ticks();
    if (mutex.try_lock()) {
      since = start;
      return;
    }
    mutex.lock();
    since = ticks();
    waited(id, since - start);
  }
  void unlock() {
    const auto start = since;
    const auto now = start ? ticks() : 0;
    mutex.unlock();
    if (start) held(id, now - start);
  }

 private:
  std::mutex mutex;
  UINT64 since{};  // written and read by the holder only
  const Lock id;
};

// Marks a submission on the game's queue, to time the GPU between the two marks.
void gpu_begin(ID3D12CommandQueue* queue);
void gpu_end(ID3D12CommandQueue* queue);
void frame();  // once per present
}  // namespace bifrost::timing
