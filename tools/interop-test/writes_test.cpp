// g++ -std=c++20 -O1 -g -fsanitize=thread -Isrc tools/interop-test/writes_test.cpp -o build/writes_test && build/writes_test
// stereo/writes.h under threads, locked the way camera.cpp does: eight contexts record lists (write, bind, finish) while the
// immediate context runs them, writes, binds and replays, another thread writes on the immediate context too, and two threads
// create buffers at released ones' addresses. Buffers are also created with another lock held that is taken elsewhere under a
// context's lock, and under the creator's own context's lock. ThreadSanitizer reports races and locks taken in two orders.
//   -DOLD_WAY  e9eaca1's creation, which took every context's lock: must be reported (and would stop for good sooner or later)
#include "stereo/writes.h"

#include <chrono>
#include <cstdio>
#include <deque>
#include <random>
#include <thread>
using namespace aco;

static constexpr int kWorkers = 8, kImm = kWorkers, kBuffers = 48, kWords = 128;
struct Ctx {
  std::mutex mutex;
  Shadows w;
} ctx[kWorkers + 1];
static Writes writes;
static std::mutex outside;  // as record.cpp's or temporal.cpp's
static char memory[kBuffers + kWorkers][64];

// What a game knows of its buffers: who uses one, and which buffer at that address it is. -1: released.
struct Buffer {
  std::atomic<int> users{0};
  std::atomic<uint32_t> which{0};
} buffer[kBuffers];
static bool take(int b) {
  int n = buffer[b].users.load();
  while (n >= 0)
    if (buffer[b].users.compare_exchange_weak(n, n + 1)) return true;
  return false;
}
static std::atomic<uint64_t> bad_age{0}, bad_mix{0}, reads{0}, elsewhere{0}, unknown{0}, made{0}, ran{0}, checked{0};

static std::vector<uint32_t> content(uint32_t which) { return std::vector<uint32_t>(kWords, which); }
static void write(Ctx& c, int b, bool followed, bool replay) {
  std::lock_guard lock(c.mutex);
  if (!followed) return writes.write_unfollowed(c.w, memory[b], replay);
  Written& s = c.w.own[memory[b]];
  const auto data = content(buffer[b].which.load());
  s.data.assign(reinterpret_cast<const uint8_t*>(data.data()), reinterpret_cast<const uint8_t*>(data.data() + kWords));
  writes.write(c.w, memory[b], s, true, replay);
}
static void bind(Ctx& c, int b, bool replay) {
  std::lock_guard lock(c.mutex);
  auto it = c.w.own.find(memory[b]);
  const Written* own = it != c.w.own.end() ? &it->second : nullptr;
  thread_local Written other;
  bool stale;
  const Written* now = writes.read(c.w, memory[b], own, &other, &stale, replay, [](const Write&, const LastWritten*) { ++checked; });
  if (!now && own && !stale) now = own;  // cam_filter: its own, though not followed
  ++reads;
  if (!now || now->data.empty()) return void(++unknown);
  if (now != own) ++elsewhere;
  uint32_t v[kWords];
  std::memcpy(v, now->data.data(), sizeof(v));
  if (v[0] != buffer[b].which.load()) ++bad_age;  // an older buffer's
  for (uint32_t x : v)
    if (x != v[0]) return void(++bad_mix);
}
static void create(const void* at, const void* data) {
#ifdef OLD_WAY
  for (Ctx& c : ctx) {
    std::lock_guard lock(c.mutex);
    c.w.own.erase(at);
  }
#endif
  writes.created(at, data, data ? kWords * 4 : 0);
  ++made;
}

struct List {
  int by;
  uint64_t list;
  std::vector<std::pair<const void*, Write>> uses;
  std::vector<int> refs;
};
static std::mutex queue_mutex;
static std::deque<List> queue;
static std::atomic<bool> stop{false};
static std::atomic<int> recording{kWorkers};

static void worker(int me) {
  std::mt19937 rng(me);
  Ctx& c = ctx[me];
  while (!stop) {
    List l;
    for (int i = 0; i < 24; ++i) {
      const int b = rng() % kBuffers;
      if (!take(b)) continue;
      l.refs.push_back(b);
      if (const int what = rng() % 8; what < 3)
        write(c, b, true, false);
      else if (what == 3)
        write(c, b, false, false);
      bind(c, b, false);
    }
    if (rng() % 4 == 0) {
#ifndef OLD_WAY  // which stops here for good: the lock is its own
      std::lock_guard lock(c.mutex);
#endif
      create(memory[kBuffers + me], nullptr);
    }
    {
      std::lock_guard lock(c.mutex);
      std::lock_guard under(outside);  // a lock that creators hold, taken after a context's
      l.by = c.w.by, l.list = c.w.list++;
      l.uses = std::move(c.w.uses);
      c.w.uses.clear();
      c.w.wrote = false;
    }
    std::lock_guard lock(queue_mutex);
    queue.push_back(std::move(l));
  }
  --recording;
}
static void immediate() {
  std::mt19937 rng(99);
  Ctx& c = ctx[kImm];
  std::vector<int> mine;
  while (true) {
    std::deque<List> now;
    const bool last = !recording;
    {
      std::lock_guard lock(queue_mutex);
      std::swap(now, queue);
    }
    for (List& l : now) {
      for (const auto& [b, use] : l.uses)
        writes.look(b, [&, &u = use](const LastWritten* w) {
          ++checked;
          if (w) (void)held(*w, [](const Write& x) { return writes.ran(x); });
          (void)writes.ran(u);
        });
      writes.run(l.by, l.list);
      ++ran;
      for (int b : l.refs) --buffer[b].users;
    }
    for (int i = 0; i < 16; ++i) {
      const int b = rng() % kBuffers;
      if (!take(b)) continue;
      mine.push_back(b);
      if (rng() % 2) write(c, b, true, false);
      bind(c, b, false);
    }
    {
      std::lock_guard lock(c.mutex);
      ++c.w.list;
    }
    for (int b : mine) write(c, b, true, true), bind(c, b, true);  // the right eye
    for (int b : mine) --buffer[b].users;
    mine.clear();
    if (last) return;
  }
}
static void uploader() {  // another game thread mapping on the immediate context
  std::mt19937 rng(77);
  while (!stop)
    if (const int b = rng() % kBuffers; take(b)) write(ctx[kImm], b, rng() % 4 != 0, false), --buffer[b].users;
}
static void creator(int me) {
  std::mt19937 rng(200 + me);
  while (!stop) {
    const int b = rng() % kBuffers;
    int none = 0;
    if (!buffer[b].users.compare_exchange_strong(none, -1)) continue;
    const auto first = content(++buffer[b].which);
    {
      std::unique_lock lock(outside, std::defer_lock);
      if (rng() % 2) lock.lock();
      create(memory[b], rng() % 2 ? first.data() : nullptr);
    }
    buffer[b].users.store(0);
  }
}

int main(int argc, char** argv) {
  const int seconds = argc > 1 ? std::atoi(argv[1]) : 10;
  for (int i = 0; i <= kWorkers; ++i) ctx[i].w.by = i;
  writes.immediate = kImm;
  // Released and created again within one list: void as well, first contents count, and a partial write brings nothing back.
  const uint32_t first = 7;
  for (int step = 0; step < 3; ++step) {
    write(ctx[0], 0, true, false);
    writes.created(memory[0], step == 1 ? &first : nullptr, sizeof(first));
    if (step == 2) write(ctx[0], 0, false, false);
    const Written* own = &ctx[0].w.own[memory[0]];
    Written other;
    bool stale;
    const Written* now = writes.read(ctx[0].w, memory[0], own, &other, &stale, false, [](const Write&, const LastWritten*) {});
    const bool ok = step == 1 ? now && now->data.size() == 4 && !stale : !now && !stale && (step ? own && own->data.empty() : !own);
    if (!ok) return std::printf("FAILED: a new buffer in the same list, %d\n", step), 1;
  }
  std::vector<std::thread> t;
  for (int i = 0; i < kWorkers; ++i) t.emplace_back(worker, i);
  t.emplace_back(immediate), t.emplace_back(uploader), t.emplace_back(creator, 0), t.emplace_back(creator, 1);
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  stop = true;
  std::atomic<bool> joined{false};
  std::thread watch([&] {
    for (int i = 0; i < 100 && !joined; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (joined) return;
    std::puts("FAILED: threads wait for each other for good");
    std::fflush(stdout);
    std::_Exit(1);
  });
  for (auto& x : t) x.join();
  joined = true, watch.join();
  std::printf("%llu binds (%llu from another context, %llu not known), %llu lists, %llu buffers created\n", (unsigned long long)reads,
              (unsigned long long)elsewhere, (unsigned long long)unknown, (unsigned long long)ran, (unsigned long long)made);
  std::printf("an older buffer's contents: %llu; half-written: %llu\n", (unsigned long long)bad_age, (unsigned long long)bad_mix);
  const bool ok = !bad_age && !bad_mix && reads && elsewhere && ran && made;
  std::puts(ok ? "PASSED" : "FAILED");
  return !ok;
}
