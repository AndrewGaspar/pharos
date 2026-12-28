#include "ports/bifrost_timing.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <deque>
#include <utility>

#include "core/kept.h"
#include "core/log.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_trace.h"

namespace bifrost::timing {
std::atomic<int> level{0};
namespace {
constexpr size_t sites = size_t(Site::count), locks = size_t(Lock::count), shards = 128;
constexpr const char* site_names[]{"hook tables", "hook draws", "hook descriptor copies", "hook views",
                                   "hook dispatches", "hook barriers", "list state", "dispatch state", "twin lookups",
                                   "constant reads", "execute", "camera prepare", "submit", "DLSS left", "DLSS right",
                                   "present", "pack eyes", "pack wait", "flip"};
constexpr const char* lock_names[]{"descriptors", "addresses", "uploads"};
static_assert(std::size(site_names) == sites && std::size(lock_names) == locks);
struct Sum {
  std::atomic<UINT64> time{}, calls{};
  void add(UINT64 t) {
    time.fetch_add(t, std::memory_order_relaxed);
    calls.fetch_add(1, std::memory_order_relaxed);
  }
};
// Threads write to their own cache lines, so that the timers don't cause the contention they look for.
struct alignas(64) Shard {
  Sum site[sites], wait[locks], hold[locks];
};
std::array<Shard, shards> data;
Shard& mine() {
  static std::atomic<unsigned> next{};
  thread_local const unsigned index = next.fetch_add(1) % shards;
  return data[index];
}
thread_local bool inside[sites];

struct Mark {
  Microsoft::WRL::ComPtr<ID3D12Fence> fence;
  UINT64 value;
};
std::mutex marks_lock;
auto& marks = aco::kept<std::deque<Mark>>();  // begin and end in turn
HANDLE marks_ready{};
std::atomic<int64_t> gpu_busy{}, gpu_submits{};
DWORD WINAPI watch(void*) {
  const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  int64_t begin{};
  for (bool first = true;; first = !first) {
    Mark mark;
    for (;;) {
      {
        std::lock_guard guard(marks_lock);
        if (!marks.empty()) {
          mark = marks.front();
          marks.pop_front();
          break;
        }
      }
      WaitForSingleObject(marks_ready, INFINITE);
    }
    if (mark.fence->GetCompletedValue() < mark.value && SUCCEEDED(mark.fence->SetEventOnCompletion(mark.value, done)))
      WaitForSingleObject(done, INFINITE);
    const auto now = now_us();
    if (first) {
      begin = now;
    } else {
      gpu_busy += now - begin;
      ++gpu_submits;
    }
  }
}
// Submissions are serialized by the caller, so begin and end keep their order.
void mark(ID3D12CommandQueue* queue) {
  static auto& fence = aco::kept<Microsoft::WRL::ComPtr<ID3D12Fence>>();
  static UINT64 value{};
  if (!fence) {
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
      return;
    marks_ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, watch, nullptr, 0, nullptr));
  }
  if (FAILED(queue->Signal(fence.Get(), ++value))) return;
  {
    std::lock_guard guard(marks_lock);
    marks.push_back({fence, value});
  }
  SetEvent(marks_ready);
}
thread_local bool marked{};
UINT64 cpu_time() {
  FILETIME created, ended, kernel, user;
  if (!GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) return 0;
  const auto value = [](FILETIME t) { return (UINT64(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return (value(kernel) + value(user)) / 10;
}
}  // namespace

void add(Site s, UINT64 t) { mine().site[size_t(s)].add(t); }
void waited(Lock l, UINT64 t) { mine().wait[size_t(l)].add(t); }
void held(Lock l, UINT64 t) { mine().hold[size_t(l)].add(t); }
bool enter(Site s) { return !std::exchange(inside[size_t(s)], true); }
void leave(Site s) { inside[size_t(s)] = false; }
void gpu_begin(ID3D12CommandQueue* queue) {
  marked = level.load(std::memory_order_relaxed) != 0;
  if (marked) mark(queue);
}
void gpu_end(ID3D12CommandQueue* queue) {
  if (marked) mark(queue);
}
void frame() {
  static const bool lab = GetEnvironmentVariableW(L"QUIVER_LAB", nullptr, 0) != 0;
  if (!lab) return;
  static int64_t start{}, last{}, worst{}, read_at{};
  static UINT64 start_ticks{}, start_cpu{};
  static unsigned frames{};
  const auto now = now_us();
  const auto clear = [&] {
    start = now, start_ticks = ticks(), start_cpu = cpu_time(), frames = 0, worst = 0, gpu_busy = 0, gpu_submits = 0;
    for (auto& shard : data)
      for (auto* group : {shard.site, shard.wait, shard.hold})
        for (size_t i = 0, n = group == shard.site ? sites : locks; i < n; ++i) group[i].time = 0, group[i].calls = 0;
  };
  if (now >= read_at) {
    read_at = now + 1000000;
    const int wanted = int(option(L"debug", L"timing", 0));
    if (wanted != level.load()) {
      level = wanted;
      clear();
      last = now;
      return;
    }
  }
  const int mode = level.load();
  if (!mode) return;
  ++frames;
  worst = std::max(worst, now - last);
  last = now;
  const auto wall = now - start;
  if (wall < 5000000) return;
  const double n = frames, tick_ms = double(wall) / 1000 / double(ticks() - start_ticks);
  const auto submits = gpu_submits.load();
  ACO_LOG("timing: %.1f fps, frame %.2f ms (worst %.1f), CPU %.1f cores, GPU %.2f ms per frame in %.1f submissions%s",
          n * 1e6 / double(wall), double(wall) / 1000 / n, double(worst) / 1000,
          double(cpu_time() - start_cpu) / double(wall), double(gpu_busy.load()) / 1000 / n, double(submits) / n,
          mode == 1 ? "" : ", timers off");
  if (mode == 1) {
    const auto line = [&](const char* name, const char* what, auto pick) {
      UINT64 time{}, calls{}, most{};
      for (auto& shard : data) {
        const Sum& s = pick(shard);
        const auto t = s.time.load();
        time += t, calls += s.calls.load(), most = std::max(most, t);
      }
      if (calls)
        ACO_LOG("timing:   %-22s %s %8.3f ms per frame, busiest thread %7.3f, %8.1f times", name, what,
                double(time) * tick_ms / n, double(most) * tick_ms / n, double(calls) / n);
    };
    for (size_t i = 0; i < sites; ++i)
      line(site_names[i], "    ", [i](Shard& s) -> const Sum& { return s.site[i]; });
    for (size_t i = 0; i < locks; ++i) {
      line(lock_names[i], "wait", [i](Shard& s) -> const Sum& { return s.wait[i]; });
      line(lock_names[i], "held", [i](Shard& s) -> const Sum& { return s.hold[i]; });
    }
  }
  clear();
}
}  // namespace bifrost::timing
