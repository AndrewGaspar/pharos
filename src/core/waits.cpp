#include "core/waits.h"

#include <windows.h>

#include <algorithm>
#include <iterator>
#include <string>

#include "core/log.h"

namespace aco::waits {
std::atomic<bool> enabled{false};
namespace {
constexpr size_t sites = size_t(Site::count);
constexpr const char* names[]{"Present", "pacing hold", "evaluation wait", "present thread wait", "Reflex/limiter", "right eye",
                              "upscaler", "frame generation work", "game readback", "game query"};
static_assert(std::size(names) == sites);
struct Sum {
  std::atomic<int64_t> us{0};
  std::atomic<uint32_t> calls{0};
};
Sum g_game[sites], g_other[sites];  // the presenting thread, and every other thread
thread_local bool t_game = false;
thread_local Scope* t_scope = nullptr;

int64_t now_us() {
  static const int64_t frequency = [] {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    return v.QuadPart;
  }();
  LARGE_INTEGER v;
  QueryPerformanceCounter(&v);
  return v.QuadPart / frequency * 1000000 + v.QuadPart % frequency * 1000000 / frequency;
}

void add(Site site, int64_t us) {
  Sum& sum = (t_game ? g_game : g_other)[size_t(site)];
  sum.us.fetch_add(us, std::memory_order_relaxed);
  sum.calls.fetch_add(1, std::memory_order_relaxed);
}

int64_t thread_cpu_us() {
  FILETIME created, ended, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user)) return 0;
  const auto value = [](FILETIME t) { return int64_t((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime); };
  return (value(kernel) + value(user)) / 10;
}
}  // namespace

void Scope::begin() {
  outer = t_scope;
  t_scope = this;
  start = now_us();
}

void Scope::end() {
  const int64_t took = now_us() - start;
  t_scope = outer;
  if (outer) outer->inner += took;
  add(site, took - inner);
}

void polled(const void* query, bool ready) {
  thread_local const void* pending = nullptr;
  thread_local int64_t since = 0;
  const int64_t now = now_us();
  // Asked again soon after "not yet": the thread spends that time waiting for the answer.
  if (pending == query && now - since < 2000) add(Site::query, now - since);
  pending = ready ? nullptr : query;
  since = now;
}

void frame(bool wanted, const char* mode) {
  static int64_t start = 0, cpu = 0;
  static uint32_t frames = 0;
  static DWORD thread = 0;
  if (!wanted && !on()) return;
  const int64_t now = now_us();
  const auto restart = [&] {
    for (auto* group : {g_game, g_other})
      for (size_t i = 0; i < sites; ++i) group[i].us = 0, group[i].calls = 0;
    start = now;
    cpu = thread_cpu_us();
    frames = 0;
  };
  if (wanted != on() || thread != GetCurrentThreadId()) {
    enabled = wanted;
    t_game = wanted;
    thread = GetCurrentThreadId();
    restart();
    return;
  }
  ++frames;
  const int64_t wall = now - start;
  if (wall < 2000000) return;
  const double per = 1.0 / 1000 / frames;
  int64_t timed = 0;
  const auto list = [&](Sum* group, int64_t* total) {
    std::string text;
    for (size_t i = 0; i < sites; ++i) {
      const int64_t us = group[i].us;
      const uint32_t calls = group[i].calls;
      if (!calls) continue;
      if (total) *total += us;
      char part[96];
      snprintf(part, sizeof(part), " | %s %.2f (%.1fx)", names[i], double(us) * per, double(calls) / frames);
      text += part;
    }
    return text;
  };
  const auto game = list(g_game, &timed), other = list(g_other, nullptr);
  ACO_LOG("waits: %.1f fps (%s), %.2f ms per frame, the game's thread ran %.2f ms of it%s | the game itself %.2f",
          frames * 1e6 / double(wall), mode, double(wall) * per, double(thread_cpu_us() - cpu) * per, game.c_str(),
          double(std::max<int64_t>(wall - timed, 0)) * per);
  if (!other.empty()) ACO_LOG("waits:   other threads, ms per frame%s", other.c_str());
  restart();
}
}  // namespace aco::waits
