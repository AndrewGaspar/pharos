#include "ports/bifrost_trace.h"

#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"

namespace bifrost {
int64_t now_us() {
  static const LARGE_INTEGER frequency = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f;
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart / frequency.QuadPart * 1000000 + c.QuadPart % frequency.QuadPart * 1000000 / frequency.QuadPart;
}
void wait_until(int64_t t_us) {
  for (;;) {
    const int64_t left = t_us - now_us();
    if (left <= 0) return;
    if (left > 2000)
      Sleep(DWORD((left - 1500) / 1000));
    else
      YieldProcessor();
  }
}
namespace trace {
namespace {
constexpr size_t capacity = 1200;
struct Event {
  char kind;
  UINT64 frame;
  int64_t arrive, call, ret, step, interval;
  int gi, gn;
};
std::mutex lock;
std::vector<Event> events;
bool recording{}, full{};
}  // namespace
void poll(const std::function<void()>& drain, const std::function<int64_t(int)>& gpu) {
  static const auto trigger = aco::out_dir() + L"\\fgtrace-start";
  static ULONGLONG next_check{};
  bool write = false;
  {
    std::lock_guard guard(lock);
    if (recording) {
      write = full;
    } else {
      const auto now = GetTickCount64();
      if (now < next_check) return;
      next_check = now + 500;
      if (!DeleteFileW(trigger.c_str())) return;
      events.clear();
      events.reserve(capacity);
      recording = true;
      full = false;
      ACO_LOG("Bifrost: present trace started (%zu presents)", capacity);
      return;
    }
  }
  if (!write) return;
  drain();
  std::lock_guard guard(lock);
  const auto dir = aco::out_dir() + L"\\fgtrace";
  CreateDirectoryW(dir.c_str(), nullptr);
  if (FILE* f = _wfopen((dir + L"\\presents.csv").c_str(), L"w")) {
    fprintf(f, "kind,frame,arrive_us,call_us,ret_us,half_us,interval_us,shot,gi,gn,gpu_us\n");
    for (size_t i = 0; i < events.size(); ++i) {
      const auto& e = events[i];
      fprintf(f, "%c,%llu,%lld,%lld,%lld,%lld,%lld,-1,%d,%d,%lld\n", e.kind, (unsigned long long)e.frame,
              (long long)e.arrive, (long long)e.call, (long long)e.ret, (long long)e.step, (long long)e.interval, e.gi,
              e.gn, (long long)(gpu ? gpu(int(i)) : 0));
    }
    fclose(f);
  }
  ACO_LOG("Bifrost: present trace written (%zu presents)", events.size());
  recording = full = false;
}
int begin(char kind, UINT64 frame, int64_t arrive, int gi, int gn, int64_t step, int64_t interval) {
  std::lock_guard guard(lock);
  if (!recording || full) return -1;
  events.push_back({kind, frame, arrive, 0, 0, step, interval, gi, gn});
  if (events.size() >= capacity) full = true;
  return int(events.size() - 1);
}
void end(int event, int64_t call, int64_t ret) {
  if (event < 0) return;
  std::lock_guard guard(lock);
  if (size_t(event) < events.size()) events[event].call = call, events[event].ret = ret;
}
bool active() {
  std::lock_guard guard(lock);
  return recording && !full;
}
}  // namespace trace
}  // namespace bifrost
